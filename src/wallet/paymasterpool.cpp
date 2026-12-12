// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.


#include <paymaster/finance.h>

#include <base58.h>
#include <chainparams.h>
#include <coins.h>
#include <common/args.h>
#include <digidollar/validation.h>
#include <hash.h>
#include <index/txindex.h>
#include <interfaces/chain.h>
#include <key.h>
#include <key_io.h>
#include <logging.h>
#include <net.h>
#include <netbase.h>
#include <netmessagemaker.h>
#include <node/context.h>
#include <node/transaction.h>
#include <oracle/bundle_manager.h>
#include <paymaster/client.h>
#include <paymaster/directory.h>
#include <paymaster/manager.h>
#include <paymaster/protocol.h>
#include <paymaster/reservation.h>
#include <paymaster/setup.h>
#include <paymaster/validation.h>
#include <random.h>
#include <streams.h>
#include <util/chaintype.h>
#include <version.h>
#include <wallet/coincontrol.h>
#include <wallet/context.h>
#include <wallet/digidollarwallet.h>
#include <wallet/fees.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymastercheckpoint.h>
#include <wallet/paymasterprovider.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/paymasterstore.h>
#include <wallet/spend.h>

#include <util/overflow.h>
#include <util/moneystr.h>
#include <util/strencodings.h>
#include <util/time.h>
#include <validation.h>

#include <algorithm>
#include <exception>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string_view>

#include <wallet/paymasterpool.h>
#include <paymaster/error.h>
#include <wallet/paymasterapplication_internal.h>

namespace wallet::paymaster_app {
using namespace DigiDollar::Paymaster;

ProviderMaintenanceLedger ReadPreparationLedger(CWallet& wallet)
{
    LOCK(wallet.cs_wallet);
    ProviderMaintenanceLedger ledger;
    ProviderLiquidityPolicy policy;
    WalletBatch batch{wallet.GetDatabase()};
    const auto status = ReadPaymasterMaintenanceState(batch, policy, ledger);
    if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_INVALID_MAINTENANCE_LEDGER");
    }
    return ledger;
}

void WritePreparationLedger(CWallet& wallet, const ProviderMaintenanceLedger& ledger)
{
    LOCK(wallet.cs_wallet);
    if (!WalletBatch{wallet.GetDatabase()}.WritePaymasterMaintenanceLedger(ledger)) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_DATABASE_WRITE");
    }
}

void CommitPreparationCancellation(CWallet& wallet, const ProviderMaintenanceLedger& ledger, int64_t now)
{
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ProviderLiquidityPolicy liquidity;
    const auto liquidity_status = batch.ReadPaymasterLiquidityPolicyWithStatus(liquidity);
    if (liquidity_status != DatabaseReadStatus::FOUND && liquidity_status != DatabaseReadStatus::NOT_FOUND) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_INVALID_LIQUIDITY_POLICY");
    }
    // Cancelling finite setup funding must not leave recurring refill free to
    // create the same capital; CancelPaymasterMaintenance applies this rule too.
    const bool revoke{liquidity_status == DatabaseReadStatus::FOUND && liquidity.automatic_replenishment};
    ProviderIdentityRecord identity;
    if (revoke) {
        if (liquidity.updated_at == std::numeric_limits<int64_t>::max()) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_LIQUIDITY_POLICY_TIME_EXHAUSTED");
        }
        if (batch.ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_PROVIDER_IDENTITY_UNAVAILABLE");
        }
        liquidity.automatic_replenishment = false;
        liquidity.updated_at = std::max(now, liquidity.updated_at + 1);
    }
    std::string error;
    if (!batch.TxnBegin()) throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterMaintenanceLedger(ledger) ||
        (revoke && (!batch.WritePaymasterLiquidityPolicy(liquidity) ||
                    !WritePaymasterProviderBackupReminder(batch, identity, now, error)))) {
        batch.TxnAbort();
        throw ApplicationError(ErrorKind::WALLET, error.empty() ? "PAYMASTER_DATABASE_WRITE" : error);
    }
    if (!batch.TxnCommit()) {
        batch.TxnAbort();
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_DATABASE_COMMIT");
    }
}

void CommitPoolPreparation(CWallet& wallet, const ProviderSetupAuthorization& authorization,
                           const ProviderMaintenanceLedger& ledger)
{
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    if (!batch.TxnBegin()) throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterSetupAuthorization(authorization) || !batch.WritePaymasterMaintenanceLedger(ledger)) {
        batch.TxnAbort();
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_DATABASE_COMMIT");
}

bool PreparationInputsConfirmed(CWallet& wallet, const CTransaction& tx)
{
    AssertLockHeld(wallet.cs_wallet);
    return std::all_of(tx.vin.begin(), tx.vin.end(), [&](const CTxIn& input) {
        const auto parent = wallet.mapWallet.find(input.prevout.hash);
        return parent != wallet.mapWallet.end() && wallet.GetTxDepthInMainChain(parent->second) > 0;
    });
}

std::string PreparationFeeLimit(const char* phase, CAmount fee, CAmount limit)
{
    return strprintf("PAYMASTER_POOL_FEE_LIMIT: %s fee %s DGB exceeds approved setup limit %s DGB",
                     phase, FormatMoney(fee), FormatMoney(limit));
}

std::string ExecutePreparationStep(CWallet& wallet, const ProviderMaintenanceRecord& record)
{
    LOCK(wallet.cs_wallet);
    ProviderSettings settings;
    if (!GetPaymasterProviderSettings(wallet, settings) || !settings.enabled) return "PAYMASTER_PROVIDER_DISABLED";
    if (record.preparation_authorization != PoolPreparationAuthorization(wallet)) return "PAYMASTER_POOL_POLICY_CHANGED";
    std::string broadcast_error;
    if (!CheckPaymasterPoolFundingBroadcast(wallet, broadcast_error)) return broadcast_error;
    if (!record.transaction_id.IsNull()) {
        const auto found = wallet.mapWallet.find(record.transaction_id);
        if (found == wallet.mapWallet.end()) return "PAYMASTER_POOL_TRANSACTION_NOT_IN_WALLET";
        const auto& wtx = found->second;
        if (wtx.isAbandoned() || wtx.isConflicted()) return "PAYMASTER_POOL_TRANSACTION_CONFLICT";
        if (wallet.GetTxDepthInMainChain(wtx) > 0) return {};
        if (wtx.InMempool() || !PreparationInputsConfirmed(wallet, *wtx.tx)) return "PAYMASTER_POOL_WAITING_CONFIRMATION";
        const auto fee = GetProviderFinanceTransactionFee(wallet, wtx.tx);
        if (!fee) return "PAYMASTER_POOL_FEE_INVALID";
        if (fee->value > record.maximum_fee.value) return PreparationFeeLimit("saved", fee->value, record.maximum_fee.value);
        std::string error;
        // Retry only the exact transaction already saved by CommitTransaction.
        if (!wallet.chain().broadcastTransaction(wtx.tx, std::min(record.maximum_fee.value, wallet.m_default_max_tx_fee), true, error)) {
            return "PAYMASTER_POOL_TRANSACTION_REJECTED: " + error;
        }
        return "PAYMASTER_POOL_WAITING_CONFIRMATION";
    }
    const auto authorization = ReadPoolSetupAuthorization(wallet);
    if (authorization.plan_id == record.plan_id && authorization.revoked) return "PAYMASTER_POOL_PLAN_CANCELLED";
    std::string restore_error;
    if (!CheckPaymasterProviderRestoreGuard(wallet, restore_error)) return restore_error;
    if (wallet.IsLocked()) return "PAYMASTER_WALLET_LOCKED";
    ProviderMaintenanceTransfer transfer;
    if (record.kind == ProviderMaintenanceKind::PREPARE_DGB) {
        DGBMaintenanceTransfer dgb;
        dgb.coin_control.m_min_depth = 1;
        for (const auto& output : record.outputs) {
            CTxDestination destination;
            if (!ExtractDestination(output.script_pub_key, destination)) return "PAYMASTER_INVALID_MAINTENANCE_OUTPUT";
            dgb.recipients.push_back({destination, output.dgb_value.value, false});
        }
        transfer = std::move(dgb);
    } else {
        auto* dd_wallet = wallet.GetDDWallet();
        if (!dd_wallet) return "PAYMASTER_DD_WALLET_UNAVAILABLE";
        std::vector<std::pair<CDigiDollarAddress, CAmount>> recipients;
        for (const auto& output : record.outputs) {
            CTxDestination destination;
            if (!ExtractDestination(output.script_pub_key, destination)) return "PAYMASTER_INVALID_MAINTENANCE_OUTPUT";
            recipients.emplace_back(CDigiDollarAddress{EncodeDigiDollarAddress(destination)}, output.carrier_value.value);
        }
        DDTransferPlan plan;
        std::string error;
        if (!dd_wallet->PlanFundedDigiDollarTransfer(recipients, plan, error)) {
            const auto shortage = CarrierFundingShortage(plan.error_code);
            return shortage.value_or("PAYMASTER_CARRIER_TRANSACTION_FAILED") + ": " + error;
        }
        if (plan.estimated_fee <= 0) return "PAYMASTER_POOL_FEE_INVALID";
        if (plan.estimated_fee > record.maximum_fee.value) return PreparationFeeLimit("estimated", plan.estimated_fee, record.maximum_fee.value);
        CMutableTransaction inputs;
        for (const auto& input : plan.dd_utxos) inputs.vin.emplace_back(input);
        for (const auto& input : plan.fee_utxos) inputs.vin.emplace_back(input);
        if (!PreparationInputsConfirmed(wallet, CTransaction{inputs})) return "PAYMASTER_POOL_WAITING_CONFIRMATION";
        transfer = DDMaintenanceTransfer{plan, record.outputs.front().script_pub_key,
            "Paymaster carrier pool", recipients.size() > 1};
    }
    std::string error;
    std::vector<ProviderMaintenanceTransaction> transactions;
    if (!ExecuteProviderMaintenanceTransactions(wallet, FiniteSetupMaintenanceAuthority{record},
            {transfer}, transactions, error)) return error;
    return {};
}

// Caller owns the work guard shared with recurring maintenance. Recover wallet
// bytes before every construction, including a commit that failed to broadcast.
void ContinuePoolPreparation(CWallet& wallet)
{
    // Readiness queries also reconcile this journal. Keep their updates out of
    // the read-modify-write interval even though they do not take the work guard.
    LOCK(wallet.cs_wallet);
    size_t recovered{0};
    std::string error;
    if (!ReconcileProviderMaintenance(wallet, recovered, error)) throw ApplicationError(ErrorKind::WALLET, error);
    const auto snapshot = ReadPreparationLedger(wallet);
    for (const auto& record : snapshot.records) {
        if (!record.IsPreparation() || record.IsClosed()) continue;
        const bool conflict = std::any_of(snapshot.records.begin(), snapshot.records.end(), [&](const auto& other) {
            return other.IsPreparation() && other.plan_id == record.plan_id &&
                (other.state == ProviderMaintenanceState::FAILED || other.state == ProviderMaintenanceState::CONFLICT_SETTLED);
        });
        error = conflict ? "PAYMASTER_POOL_TRANSACTION_CONFLICT" : ExecutePreparationStep(wallet, record);
        size_t reconciled{0};
        std::string reconcile_error;
        if (!ReconcileProviderMaintenance(wallet, reconciled, reconcile_error)) throw ApplicationError(ErrorKind::WALLET, reconcile_error);
        auto ledger = ReadPreparationLedger(wallet);
        for (auto& current : ledger.records) {
            if (current.operation_id == record.operation_id && current.preparation_error != error.substr(0, 256)) {
                current.preparation_error = error.substr(0, 256);
                current.updated_at = std::max(current.updated_at, GetTime());
                WritePreparationLedger(wallet, ledger);
                break;
            }
        }
    }
}

bool HasPendingPoolPreparation(CWallet& wallet)
{
    const auto ledger = ReadPreparationLedger(wallet);
    return std::any_of(ledger.records.begin(), ledger.records.end(), [](const auto& record) {
        return record.IsPreparation() && !record.IsClosed();
    });
}

ProviderFundingSnapshot CaptureProviderFunding(CWallet& wallet)
{
    LOCK(wallet.cs_wallet);
    ProviderFundingSnapshot result;
    PaymasterInputReservations reservations{&wallet};
    std::set<COutPoint> protected_inputs;
    const auto status = reservations.GetProtectedPoolInputs(wallet, protected_inputs);
    if (status == DatabaseReadStatus::FOUND || status == DatabaseReadStatus::NOT_FOUND) {
        CCoinControl control;
        control.m_min_depth = 0;
        CAmount confirmed{0}, available{0};
        bool known{true};
        for (const auto& coin : AvailableCoins(wallet, &control, std::nullopt, {}, reservations).All()) {
            const auto reserved = reservations.GetReservationStatus(coin.outpoint);
            if (reserved != DatabaseReadStatus::FOUND && reserved != DatabaseReadStatus::NOT_FOUND) {
                known = false;
                break;
            }
            if (reserved == DatabaseReadStatus::FOUND) continue;
            if (!MoneyRange(coin.txout.nValue) || coin.txout.nValue > MAX_MONEY - available) {
                known = false;
                break;
            }
            available += coin.txout.nValue;
            if (coin.depth >= 1) confirmed += coin.txout.nValue;
        }
        if (known) {
            result.confirmed_dgb = confirmed;
            result.available_dgb = available;
        }
    }
    if (const auto* dd_wallet = wallet.GetDDWallet()) {
        const auto balance = dd_wallet->GetDDBalanceSummary();
        result.pending_dd = DDCents{balance.pending};
        if (balance.availability_known) result.confirmed_dd = DDCents{balance.spendable};
    }
    return result;
}

// Current funding observations, not a fee quote or a new spending approval.
// Share these between pool and operator RPCs; a saved execution error can be
// older than an incoming payment. No transaction or change key is created here.
PreparationFunding CapturePreparationFunding(CWallet& wallet, const ProviderMaintenanceRecord& record)
{
    PreparationFunding result;
    if (!record.IsPreparation() || !record.transaction_id.IsNull() ||
        record.state == ProviderMaintenanceState::CONFIRMED ||
        record.state == ProviderMaintenanceState::RELEASED ||
        record.state == ProviderMaintenanceState::FAILED) return result;
    LOCK(wallet.cs_wallet);
    CAmount required_dgb{0}, required_dd{0};
    for (const auto& output : record.outputs) {
        const auto dgb = CheckedAdd(required_dgb, record.kind == ProviderMaintenanceKind::PREPARE_DGB ? output.dgb_value.value : int64_t{0});
        const auto dd = CheckedAdd(required_dd, record.kind == ProviderMaintenanceKind::PREPARE_CARRIER ? output.carrier_value.value : int64_t{0});
        if (!dgb || !MoneyRange(*dgb) || !dd || *dd < 0) return result;
        required_dgb = *dgb;
        required_dd = *dd;
    }
    const auto funding = CaptureProviderFunding(wallet);
    result.required_output_satoshis = required_dgb;
    result.confirmed_available_satoshis = funding.confirmed_dgb;
    result.available_including_unconfirmed_satoshis = funding.available_dgb;
    if (funding.confirmed_dgb) result.capital_shortfall_satoshis = std::max<CAmount>(0, required_dgb - *funding.confirmed_dgb);
    const auto maximum_total = CheckedAdd(required_dgb, record.maximum_fee.value);
    if (funding.available_dgb && MoneyRange(record.maximum_fee.value) && maximum_total) {
        result.funding_shortfall_upper_bound_satoshis = std::max<CAmount>(0, *maximum_total - *funding.available_dgb);
    }
    if (record.kind == ProviderMaintenanceKind::PREPARE_CARRIER) {
        result.required_output_cents = DDCents{required_dd};
        result.pending_cents = funding.pending_dd;
        result.confirmed_available_cents = funding.confirmed_dd;
        if (funding.confirmed_dd) result.capital_shortfall_cents = DDCents{std::max<CAmount>(0, required_dd - funding.confirmed_dd->value)};
    }
    return result;
}

std::vector<PreparationSnapshot> CapturePoolPreparation(CWallet& wallet)
{
    std::vector<PreparationSnapshot> result;
    for (const auto& record : ReadPreparationLedger(wallet).records) {
        if (record.IsPreparation()) result.push_back({record, CapturePreparationFunding(wallet, record)});
    }
    return result;
}

} // namespace wallet::paymaster_app

namespace wallet {
using namespace DigiDollar::Paymaster;
using namespace paymaster_app;
void RunPaymasterPoolPreparation(WalletContext& context, CWallet& wallet)
{
    if (!context.paymaster || !context.paymaster->Enabled()) return;
    std::string restore_error;
    if (!CheckPaymasterProviderRestoreGuard(wallet, restore_error)) return;
    ProviderIdentityRecord identity;
    ProviderSettings settings;
    if (!GetPaymasterIdentity(wallet, identity) || !GetPaymasterProviderSettings(wallet, settings) || !settings.enabled || !AutomaticProviderStateIsSynchronized(wallet)) return;
    ProviderWorkGuard guard{*context.paymaster, wallet.GetName(), identity.provider_id, false};
    if (!guard.Acquired()) return;
    // The per-wallet background boundary reports failures and suppresses
    // evidence pruning for this maintenance pass.
    ContinuePoolPreparation(wallet);
}

} // namespace wallet
