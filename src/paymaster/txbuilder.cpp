// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Deterministic construction of the unsigned collaborative DD transfer.
 * The builder accepts already classified inputs and outputs, enforces value
 * conservation and standardness, and never signs or performs wallet lookup.
 */

#include <paymaster/txbuilder.h>

#include <coins.h>
#include <consensus/consensus.h>
#include <digidollar/txbuilder.h>
#include <digidollar/validation.h>
#include <kernel/chainparams.h>
#include <policy/feerate.h>
#include <policy/policy.h>
#include <sync.h>
#include <util/overflow.h>
#include <validation.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <set>

namespace DigiDollar::Paymaster {

std::optional<DGBSatoshis> CalculatePaymasterNetworkFee(size_t estimated_vsize, const CFeeRate& rate,
                                                       DGBSatoshis maximum_fee, std::string& error)
{
    const CAmount fee_rate = rate.GetFeePerK();
    if (fee_rate <= 0 || !MoneyRange(fee_rate)) {
        error = "PAYMASTER_NETWORK_FEE_ESTIMATE_UNAVAILABLE";
        return std::nullopt;
    }
    if (estimated_vsize == 0 || estimated_vsize > MAX_STANDARD_TX_WEIGHT / WITNESS_SCALE_FACTOR ||
        estimated_vsize > static_cast<uint64_t>(std::numeric_limits<CAmount>::max() / fee_rate)) {
        error = "PAYMASTER_NETWORK_FEE_SIZE_INVALID";
        return std::nullopt;
    }
    const CAmount scaled_fee = fee_rate * static_cast<CAmount>(estimated_vsize);
    const CAmount rounded_fee = scaled_fee / 1000 + (scaled_fee % 1000 != 0);
    const CAmount required_fee = std::max(MIN_PAYMASTER_TX_FEE, rounded_fee);
    if (!MoneyRange(maximum_fee.value) || maximum_fee.value < required_fee) {
        error = "PAYMASTER_NETWORK_FEE_CAP_TOO_LOW";
        return std::nullopt;
    }
    error.clear();
    return DGBSatoshis{required_fee};
}

bool IsStandardPaymasterDGBChange(const CTxOut& change)
{
    return MoneyRange(change.nValue) && change.nValue > 0 &&
           change.nValue >= GetDustThreshold(change, CFeeRate{DUST_RELAY_TX_FEE});
}

namespace {

bool IsCanonicalP2TR(const CScript& script)
{
    int witness_version{-1};
    std::vector<unsigned char> witness_program;
    return script.IsWitnessProgram(witness_version, witness_program) &&
           witness_version == 1 && witness_program.size() == WITNESS_V1_TAPROOT_SIZE;
}

std::optional<XOnlyPubKey> GetP2TROutputKey(const CScript& script)
{
    int witness_version{-1};
    std::vector<unsigned char> witness_program;
    if (!script.IsWitnessProgram(witness_version, witness_program) ||
        witness_version != 1 || witness_program.size() != WITNESS_V1_TAPROOT_SIZE) {
        return std::nullopt;
    }
    XOnlyPubKey output_key{witness_program};
    if (!output_key.IsFullyValid()) return std::nullopt;
    return output_key;
}

CollaborativeTransferResult Failure(std::string error)
{
    CollaborativeTransferResult result;
    result.error = std::move(error);
    return result;
}

bool AddAmount(CAmount& total, CAmount amount)
{
    const auto sum = CheckedAdd(total, amount);
    if (!sum) return false;
    total = *sum;
    return true;
}

CScript BuildTransferMetadata(Span<const CAmount> amounts)
{
    CScript metadata;
    metadata << OP_RETURN << std::vector<unsigned char>{'D', 'D'} << CScriptNum(DD_TX_TRANSFER);
    for (const CAmount amount : amounts) metadata << CScriptNum(amount);
    return metadata;
}

bool IsDDRole(InputRole role)
{
    return role == InputRole::USER_DD || role == InputRole::PROVIDER_CARRIER;
}

bool IsKnownInputRole(InputRole role)
{
    switch (role) {
    case InputRole::USER_DD:
    case InputRole::USER_DGB:
    case InputRole::PROVIDER_CARRIER:
    case InputRole::PROVIDER_DGB:
        return true;
    }
    return false;
}

bool IsKnownDDOutputRole(DDOutputRole role)
{
    switch (role) {
    case DDOutputRole::RECIPIENT:
    case DDOutputRole::USER_CHANGE:
    case DDOutputRole::PROVIDER_FEE:
    case DDOutputRole::CARRIER_SUCCESSOR:
        return true;
    }
    return false;
}

struct ResolvedCollaborativeInput {
    CAmount dd_amount{0};
    CAmount dgb_amount{0};
    std::optional<XOnlyPubKey> user_output_key;
};

bool ResolveCollaborativeInput(const CollaborativeInput& input,
                               const CCoinsViewCache& coins,
                               ResolvedCollaborativeInput& resolved,
                               std::string& error)
{
    resolved = {};
    if (!IsKnownInputRole(input.role)) {
        error = "PAYMASTER_INVALID_INPUT_ROLE";
        return false;
    }
    if (input.outpoint.IsNull() || !input.creating_tx ||
        input.creating_tx->GetHash() != input.outpoint.hash ||
        input.outpoint.n >= input.creating_tx->vout.size()) {
        error = "PAYMASTER_INVALID_CREATING_TRANSACTION";
        return false;
    }

    const Coin& coin = coins.AccessCoin(input.outpoint);
    if (coin.IsSpent() || coin.IsCoinBase() || input.creating_tx->IsCoinBase() ||
        coin.out != input.creating_tx->vout[input.outpoint.n]) {
        error = "PAYMASTER_PREVOUT_MISMATCH";
        return false;
    }

    CAmount dd_amount{0};
    const bool is_dd = ExtractDDAmountFromTransaction(*input.creating_tx,
                                                      input.outpoint, dd_amount);
    if (IsDDRole(input.role)) {
        if (!is_dd || dd_amount <= 0) {
            error = "PAYMASTER_INVALID_DD_INPUT";
            return false;
        }
        resolved.dd_amount = dd_amount;
        if (input.role == InputRole::USER_DD) {
            resolved.user_output_key =
                GetP2TROutputKey(coin.out.scriptPubKey);
            if (!resolved.user_output_key) {
                error = "PAYMASTER_INVALID_DD_INPUT";
                return false;
            }
        }
    } else {
        if (is_dd || coin.out.nValue <= 0 || !MoneyRange(coin.out.nValue)) {
            error = "PAYMASTER_INVALID_DGB_INPUT";
            return false;
        }
        resolved.dgb_amount = coin.out.nValue;
    }
    return true;
}

} // namespace

bool ValidateCollaborativeUserDDInputs(
    const std::vector<CollaborativeInput>& inputs,
    const CCoinsViewCache& coins,
    ValidatedUserDDInputs& validated,
    std::string& error)
{
    validated = {};
    if (inputs.empty()) {
        error = "PAYMASTER_NO_INPUTS";
        return false;
    }

    ValidatedUserDDInputs candidate;
    candidate.output_keys.reserve(inputs.size());
    std::set<COutPoint> unique_inputs;
    for (const CollaborativeInput& input : inputs) {
        if (input.role != InputRole::USER_DD) {
            error = "PAYMASTER_INVALID_INPUT_ROLE";
            return false;
        }
        if (!unique_inputs.insert(input.outpoint).second) {
            error = "PAYMASTER_DUPLICATE_INPUT";
            return false;
        }
        ResolvedCollaborativeInput resolved;
        if (!ResolveCollaborativeInput(input, coins, resolved, error)) return false;
        if (!AddAmount(candidate.total_dd_amount, resolved.dd_amount) ||
            !resolved.user_output_key) {
            error = "PAYMASTER_INVALID_DD_INPUT";
            return false;
        }
        candidate.output_keys.push_back(*resolved.user_output_key);
    }

    validated = std::move(candidate);
    error.clear();
    return true;
}

static bool RecipientScriptLess(const PaymentBatchRecipient& left, const PaymentBatchRecipient& right)
{
    return std::lexicographical_compare(left.script_pub_key.begin(), left.script_pub_key.end(),
                                        right.script_pub_key.begin(), right.script_pub_key.end());
}

bool IsCanonicalPaymentBatch(Span<const PaymentBatchRecipient> recipients)
{
    return std::is_sorted(recipients.begin(), recipients.end(), RecipientScriptLess);
}

void CanonicalizePaymentBatch(std::vector<PaymentBatchRecipient>& recipients)
{
    std::sort(recipients.begin(), recipients.end(), RecipientScriptLess);
}

std::optional<DDCents> ValidatePaymentBatch(Span<const PaymentBatchRecipient> recipients,
                                         const CChainParams& chain_params, std::string& error)
{
    return ValidatePaymentBatch(recipients, GetMinimumDDOutput(chain_params.GetDigiDollarParams()), error);
}

std::optional<DDCents> ValidatePaymentBatch(Span<const PaymentBatchRecipient> recipients,
                                         CAmount minimum_dd, std::string& error)
{
    if (recipients.size() < 2 || recipients.size() > MAX_PAYMENT_BATCH_RECIPIENTS) {
        error = "PAYMASTER_BATCH_RECIPIENT_COUNT";
        return std::nullopt;
    }

    CAmount total{0};
    std::set<CScript> scripts;
    std::vector<CAmount> metadata_amounts;
    metadata_amounts.reserve(recipients.size() + 1);
    for (const PaymentBatchRecipient& recipient : recipients) {
        if (!GetP2TROutputKey(recipient.script_pub_key) || recipient.amount.value < minimum_dd ||
            recipient.amount.value > MAX_DD_OUTPUT_CENTS) {
            error = "PAYMASTER_BATCH_INVALID_RECIPIENT";
            return std::nullopt;
        }
        if (!scripts.insert(recipient.script_pub_key).second) {
            error = "PAYMASTER_BATCH_DUPLICATE_RECIPIENT";
            return std::nullopt;
        }
        if (!AddAmount(total, recipient.amount.value) || total > MAX_DD_OUTPUT_CENTS) {
            error = "PAYMASTER_BATCH_TOTAL";
            return std::nullopt;
        }
        metadata_amounts.push_back(recipient.amount.value);
    }
    metadata_amounts.push_back(MAX_DD_OUTPUT_CENTS);
    if (BuildTransferMetadata(metadata_amounts).size() > MAX_OP_RETURN_RELAY) {
        error = "PAYMASTER_METADATA_TOO_LARGE";
        return std::nullopt;
    }
    error.clear();
    return DDCents{total};
}

namespace {
CMutableTransaction BuildTransferSkeleton(const CollaborativeTransferParams& params)
{
    CMutableTransaction tx;
    tx.SetDigiDollarType(::DD_TX_TRANSFER);
    for (const CollaborativeInput& input : params.inputs) {
        tx.vin.emplace_back(input.outpoint);
    }
    std::vector<CAmount> metadata_amounts;
    metadata_amounts.reserve(params.dd_outputs.size());
    for (const CollaborativeDDOutput& output : params.dd_outputs) {
        tx.vout.emplace_back(0, output.script_pub_key);
        metadata_amounts.push_back(output.amount);
    }
    tx.vout.insert(tx.vout.end(), params.dgb_outputs.begin(), params.dgb_outputs.end());
    tx.vout.emplace_back(0, BuildTransferMetadata(metadata_amounts));
    return tx;
}
} // namespace

size_t EstimateCollaborativeTransferVSize(const CollaborativeTransferParams& params)
{
    return EstimateTransactionVSize(BuildTransferSkeleton(params));
}

namespace {
CollaborativeTransferResult BuildTransfer(
    const CollaborativeTransferParams& params,
    const CChainParams& chain_params,
    const CCoinsViewCache& coins,
    std::optional<Span<const PaymentBatchRecipient>> batch,
    FundingModel model = FundingModel::SPONSORED)
{
    if (params.inputs.empty()) return Failure("PAYMASTER_NO_INPUTS");
    if (params.dd_outputs.empty()) return Failure("PAYMASTER_NO_DD_OUTPUTS");
    if (params.fee_rate <= 0) return Failure("PAYMASTER_INVALID_FEE_RATE");
    if (batch) {
        std::string error;
        if (!ValidatePaymentBatch(*batch, chain_params, error)) return Failure(std::move(error));
    }

    size_t recipient_count{0};
    bool has_user_change{false};
    bool has_fee_output{false};
    CAmount total_dd_in{0};
    CAmount total_dgb_in{0};
    std::set<COutPoint> unique_inputs;
    std::vector<CollaborativeInput> user_dd_inputs;

    for (const CollaborativeInput& input : params.inputs) {
        if (!IsKnownInputRole(input.role)) return Failure("PAYMASTER_INVALID_INPUT_ROLE");
        if (batch && input.role != InputRole::USER_DD && input.role != InputRole::PROVIDER_DGB &&
            !(model == FundingModel::USER_PAID && input.role == InputRole::PROVIDER_CARRIER)) {
            return Failure("PAYMASTER_BATCH_SPONSORED_ONLY");
        }
        if (!unique_inputs.insert(input.outpoint).second) return Failure("PAYMASTER_DUPLICATE_INPUT");
        if (input.role == InputRole::USER_DD) user_dd_inputs.push_back(input);
    }

    if (!user_dd_inputs.empty()) {
        ValidatedUserDDInputs validated;
        std::string error;
        if (!ValidateCollaborativeUserDDInputs(user_dd_inputs, coins,
                                               validated, error)) {
            return Failure(std::move(error));
        }
        total_dd_in = validated.total_dd_amount;
    }

    for (const CollaborativeInput& input : params.inputs) {
        if (input.role != InputRole::USER_DD) {
            ResolvedCollaborativeInput resolved;
            std::string error;
            if (!ResolveCollaborativeInput(input, coins, resolved, error)) {
                return Failure(std::move(error));
            }
            if (IsDDRole(input.role)) {
                if (!AddAmount(total_dd_in, resolved.dd_amount)) {
                    return Failure("PAYMASTER_INVALID_DD_INPUT");
                }
            } else if (!AddAmount(total_dgb_in, resolved.dgb_amount)) {
                return Failure("PAYMASTER_INVALID_DGB_INPUT");
            }
        }
    }

    const CAmount minimum_dd = GetMinimumDDOutput(chain_params.GetDigiDollarParams());
    CAmount total_dd_out{0};
    for (const CollaborativeDDOutput& output : params.dd_outputs) {
        if (!IsKnownDDOutputRole(output.role)) return Failure("PAYMASTER_INVALID_DD_OUTPUT_ROLE");
        if (output.role == DDOutputRole::RECIPIENT) {
            if (batch) {
                if (recipient_count >= batch->size()) return Failure("PAYMASTER_BATCH_RECIPIENT_OUTPUT");
                const auto& recipient = (*batch)[recipient_count];
                if (recipient.script_pub_key != output.script_pub_key || recipient.amount.value != output.amount) {
                    return Failure("PAYMASTER_BATCH_RECIPIENT_OUTPUT");
                }
            }
            ++recipient_count;
        } else if (batch) {
            if (recipient_count != batch->size()) return Failure("PAYMASTER_RECIPIENT_COUNT");
            if (has_fee_output) return Failure("PAYMASTER_BATCH_QUOTE_OUTPUT_LAYOUT");
            if (output.role == DDOutputRole::USER_CHANGE && !has_user_change) {
                has_user_change = true;
            } else if (model == FundingModel::USER_PAID &&
                       (output.role == DDOutputRole::CARRIER_SUCCESSOR || output.role == DDOutputRole::PROVIDER_FEE)) {
                has_fee_output = true;
            } else {
                return Failure("PAYMASTER_BATCH_SPONSORED_ONLY");
            }
        }
        if (output.amount < minimum_dd || output.amount > MAX_DD_OUTPUT_CENTS ||
            !IsCanonicalP2TR(output.script_pub_key) || !AddAmount(total_dd_out, output.amount)) {
            return Failure("PAYMASTER_INVALID_DD_OUTPUT");
        }
    }
    if (recipient_count != (batch ? batch->size() : 1)) return Failure("PAYMASTER_RECIPIENT_COUNT");
    if (total_dd_in != total_dd_out) return Failure("PAYMASTER_DD_CONSERVATION");

    CAmount total_dgb_out{0};
    for (const CTxOut& output : params.dgb_outputs) {
        if (!IsStandardPaymasterDGBChange(output) || !AddAmount(total_dgb_out, output.nValue)) {
            return Failure("PAYMASTER_INVALID_DGB_OUTPUT");
        }
    }

    CMutableTransaction tx = BuildTransferSkeleton(params);
    if (tx.vout.back().scriptPubKey.size() > MAX_OP_RETURN_RELAY) return Failure("PAYMASTER_METADATA_TOO_LARGE");

    if (total_dgb_in < total_dgb_out) return Failure("PAYMASTER_DGB_CONSERVATION");
    const CAmount miner_fee = total_dgb_in - total_dgb_out;
    const CAmount required_fee = std::max(CFeeRate{params.fee_rate}.GetFee(EstimateTransactionVSize(tx)), MIN_PAYMASTER_TX_FEE);
    if (miner_fee < required_fee) return Failure("PAYMASTER_INSUFFICIENT_MINER_FEE");

    tx.nVersion = 0x02000770;
    tx.nLockTime = 0;
    if (GetTransactionWeight(CTransaction{tx}) > MAX_STANDARD_TX_WEIGHT) {
        return Failure("PAYMASTER_TRANSACTION_TOO_LARGE");
    }

    CollaborativeTransferResult result;
    result.success = true;
    result.tx = std::move(tx);
    result.miner_fee = miner_fee;
    return result;
}
} // namespace

CollaborativeTransferResult BuildUnsignedCollaborativeTransfer(
    const CollaborativeTransferParams& params,
    const CChainParams& chain_params,
    const CCoinsViewCache& coins)
{
    return BuildTransfer(params, chain_params, coins, std::nullopt);
}

CollaborativeTransferResult BuildUnsignedCollaborativeTransfer(
    const CollaborativeTransferParams& params,
    const CChainParams& chain_params,
    const CCoinsViewCache& coins,
    Span<const PaymentBatchRecipient> recipients, FundingModel model)
{
    return BuildTransfer(params, chain_params, coins, recipients, model);
}

CollaborativeTransferResult BuildUnsignedCollaborativeTransfer(
    const CollaborativeTransferParams& params,
    const CChainParams& chain_params,
    const ChainstateManager& chainman)
{
    LOCK(cs_main);
    return BuildUnsignedCollaborativeTransfer(params, chain_params, chainman.ActiveChainstate().CoinsTip());
}

CollaborativeTransferResult BuildUnsignedCollaborativeTransfer(
    const CollaborativeTransferParams& params,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    Span<const PaymentBatchRecipient> recipients, FundingModel model)
{
    LOCK(cs_main);
    return BuildUnsignedCollaborativeTransfer(params, chain_params, chainman.ActiveChainstate().CoinsTip(), recipients, model);
}

} // namespace DigiDollar::Paymaster
