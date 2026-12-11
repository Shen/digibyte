// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Wallet lifecycle integration and durable equivocation maintenance. */


#include <wallet/paymasterintegration.h>
#include <wallet/paymasterconflicts.h>
#include <wallet/paymastercheckpoint.h>
#include <wallet/paymasterapplication_internal.h>
#include <wallet/paymasterfinance.h>
#include <paymaster/error.h>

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
#include <paymaster/validation.h>
#include <random.h>
#include <scheduler.h>
#include <streams.h>
#include <version.h>
#include <wallet/coincontrol.h>
#include <wallet/context.h>
#include <wallet/digidollarwallet.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterprovider.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/paymasterstore.h>
#include <wallet/spend.h>

#include <univalue.h>
#include <util/overflow.h>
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

namespace wallet {
using namespace DigiDollar::Paymaster;
using namespace paymaster_app;

namespace {
constexpr auto PAYMASTER_MAINTENANCE_INTERVAL{std::chrono::seconds{30}};
constexpr auto PAYMASTER_PROVIDER_SERVICE_INTERVAL{std::chrono::seconds{1}};
} // namespace

void InitializePaymasterWallet(CWallet& wallet)
{
    std::string native_error;
    if (!ResumeProviderMaintenanceTransactions(wallet, native_error)) {
        wallet.WalletLogPrintf("Paymaster native maintenance recovery deferred: %s\n", native_error);
        return;
    }
    // Older Paymaster clients could persist only the wallet-owned DD
    // change row because collaborative sends bypassed the ordinary direct
    // send history path. Rebuild those display rows from successful,
    // durable sessions without changing transaction authority or funds.
    std::string client_history_error;
    if (!ReconcilePaymasterClientHistory(wallet,
                                         client_history_error)) {
        wallet.WalletLogPrintf(
            "Paymaster client-history startup reconciliation failed: %s\n",
            client_history_error);
    }
    // Reconstruct free, wallet-owned successor liquidity before automatic
    // service starts. This is idempotent and creates no transaction; paid
    // replenishment remains gated by the persisted maintenance policy.
    size_t recovered_successors{0};
    std::string successor_error;
    if (!PaymasterStore{wallet}.ReconcileProviderPoolSuccessors(
            recovered_successors, successor_error)) {
        wallet.WalletLogPrintf(
            "Paymaster pool-successor startup reconciliation failed: %s\n",
            successor_error);
    } else if (recovered_successors != 0) {
        wallet.WalletLogPrintf(
            "Recovered %u historical Paymaster pool successor(s) at wallet startup\n",
            static_cast<unsigned int>(recovered_successors));
    }
    size_t recovered_maintenance{0};
    std::string maintenance_error;
    if (!ReconcilePaymasterProviderMaintenance(
            wallet, recovered_maintenance, maintenance_error)) {
        wallet.WalletLogPrintf(
            "Paymaster maintenance startup reconciliation failed: %s\n",
            maintenance_error);
    }
}

bool ReconcilePaymasterSessionsAtTip(CWallet& wallet, int64_t now, std::string& error)
{
    if (!PaymasterStore{wallet}.RestoreExpiredPaymentReservations(now, error)) return false;
    size_t closed_conflicts{0};
    std::string provider_error;
    bool provider_reconciled = ReconcilePaymasterProviderConflicts(wallet, now, closed_conflicts, provider_error);
    // Signed attempts without a durable commit (failed second preflight or a
    // crash before commit) are closed only by the same mature conflict proof.
    size_t closed_signed{0};
    std::string signed_error;
    if (!ReconcilePaymasterProviderSignedConflicts(wallet, now, closed_signed, signed_error) && provider_reconciled) {
        provider_reconciled = false;
        provider_error = signed_error;
    }
    std::vector<uint256> closed_clients;
    const bool reconciled = PaymasterStore{wallet}.ReconcileFinalSessionsAtTip(now, closed_clients, error);
    for (const auto& session : closed_clients) ReleaseClosedClientConnections(wallet, session);
    if (!provider_reconciled) error = provider_error;
    return reconciled && provider_reconciled;
}

void RunPeriodicPaymasterMaintenance(WalletContext& context, int64_t now)
{
    // Reconcile durable observations and continue explicitly authorized finite
    // setup. Elapsed time never authorizes discarding a signature, releasing an
    // ambiguous reservation, or exceeding an approved fee limit.
    bool all_equivocation_scans_succeeded{true};
    for (const std::shared_ptr<CWallet>& wallet : GetWallets(context)) {
        RunPaymasterBackgroundWork(context, *wallet, [&] {
            // A failed checkpointed commit whose external checkpoint never
            // advanced leaves an intent that fences ordinary coin selection.
            // Discard it here instead of waiting for the next wallet load.
            // A database fault stays with this wallet; it must not stop the
            // shared scheduler or the other wallets.
            LOCK(wallet->cs_wallet);
            DiscardUncommittedPaymasterCheckpointJournal(wallet->GetDatabase());
        });
        const bool inbox_ok = RunPaymasterBackgroundWork(context, *wallet, [&] {
            std::string error;
            if (!DrainPaymasterEquivocationInbox(context, *wallet, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
        });
        all_equivocation_scans_succeeded &= inbox_ok;
        RunPaymasterBackgroundWork(context, *wallet, [&] {
            std::string error;
            size_t recovered_maintenance{0};
            const bool maintenance_ok = ReconcileProviderMaintenance(*wallet, recovered_maintenance, error);
            std::string first_error = error;
            const bool sessions_ok = ReconcilePaymasterSessionsAtTip(*wallet, now, error);
            if (first_error.empty() && !sessions_ok) first_error = error;
            if (!maintenance_ok || !sessions_ok) throw ApplicationError(ErrorKind::WALLET, first_error);
            // Finance totals are derived reports. Report a failure, but do not
            // let it stall setup continuation, which has its own guards.
            size_t finance_changes{0};
            std::string finance_error;
            const bool finance_ok = ReconcileProviderFinances(*wallet, finance_changes, finance_error);
            if (inbox_ok) RunPaymasterPoolPreparation(context, *wallet); // No new setup work after a failed evidence scan.
            if (!finance_ok) throw ApplicationError(ErrorKind::WALLET, finance_error);
        });
    }
    // The manager is shared by all wallets. Expired signed artifacts can be
    // discarded only after every loaded wallet had an opportunity to persist
    // evidence; pruning inside the per-wallet loop could lose a conflict that
    // belongs to a later wallet.
    if (context.paymaster) {
        context.paymaster->PruneDirectMessages(now,
            /*retain_equivocation_candidates=*/!all_equivocation_scans_succeeded);
    }
}

void SchedulePeriodicPaymasterMaintenance(WalletContext& context,
                                          CScheduler& scheduler)
{
    scheduler.scheduleEvery(
        [&context] { RunPeriodicPaymasterMaintenance(context, GetTime()); },
        PAYMASTER_MAINTENANCE_INTERVAL);
}

void RunPaymasterProviderServices(WalletContext& context)
{
    // Each wallet owns independent identity, liquidity, and ledgers. Iterating
    // loaded wallets here must not merge provider state merely because several
    // wallets share one node-level Paymaster transport manager.
    const auto wallets = GetWallets(context);
    if (wallets.empty()) return;
    // Each cycle processes at most one request and one submit. Bound the
    // node-wide scheduled work to four messages per tick, rotating wallets.
    const size_t count = std::min(size_t{2}, wallets.size());
    for (size_t i = 0; i < count; ++i) {
        context.paymaster_service_cursor %= wallets.size();
        RunPaymasterProviderServiceCycle(context, *wallets[context.paymaster_service_cursor++]);
    }
}

void SchedulePaymasterProviderServices(WalletContext& context,
                                       CScheduler& scheduler)
{
    scheduler.scheduleEvery(
        [&context] { RunPaymasterProviderServices(context); },
        PAYMASTER_PROVIDER_SERVICE_INTERVAL);
}

bool ReconcilePaymasterProviderMaintenance(CWallet& wallet,
                                           size_t& recovered,
                                           std::string& error)
{
    if (!ReconcileProviderMaintenance(wallet, recovered, error)) return false;
    size_t finance_changes{0};
    return ReconcileProviderFinances(wallet, finance_changes, error);
}

bool ReconcilePaymasterProviderFinances(CWallet& wallet,
                                        size_t& changed_events,
                                        std::string& error)
{
    return ReconcileProviderFinances(wallet, changed_events, error);
}

bool ReconcilePaymasterClientHistory(CWallet& wallet, std::string& error)
{
    using namespace DigiDollar::Paymaster;
    error.clear();
    DigiDollarWallet* const dd_wallet = wallet.GetDDWallet();
    if (!dd_wallet) return true;

    PaymasterStore store{wallet};
    std::vector<PaymentSession> sessions;
    if (!store.ListClientSessions(sessions, error)) return false;

    for (const PaymentSession& session : sessions) {
        if (!store.ReconcileClientPaymentHistory(session.request_id, error)) return false;
    }
    return true;
}

bool DrainPaymasterEquivocationInbox(WalletContext& context,
                                     CWallet& wallet,
                                     std::string& error)
{
    using namespace DigiDollar::Paymaster;
    error.clear();
    PaymasterStore store{wallet};
    if (!store.PromotePendingEquivocations(error)) return false;
    if (!context.paymaster) return true;
    if (!context.paymaster->HasEquivocationCandidates()) {
        return true;
    }

    std::vector<PaymentSession> sessions;
    if (!store.ListClientSessions(sessions, error)) return false;
    std::string first_error;
    const auto remember_error = [&first_error](const std::string& candidate) {
        if (first_error.empty() && !candidate.empty()) {
            first_error = candidate;
        }
    };
    for (const PaymentSession& session : sessions) {
        for (const uint256& attempt_id : session.attempt_ids) {
            ProviderAttempt attempt;
            if (!store.GetAttempt(attempt_id, attempt)) {
                remember_error("PAYMASTER_ATTEMPT_NOT_FOUND");
                continue;
            }
            std::string attempt_error;
            if (!DrainClientAttemptEquivocations(
                    *context.paymaster, store, session, attempt, attempt_error,
                    EquivocationBlockPolicy::OBSERVE_ONLY,
                    /*lease_messages=*/false)) {
                remember_error(attempt_error);
            }
        }
    }

    std::vector<AlternativeRecoveryRecord> recoveries;
    if (!store.ListClientAlternativeRecoveries(recoveries, error)) {
        return false;
    }
    for (const AlternativeRecoveryRecord& recovery : recoveries) {
        std::string recovery_error;
        if (!DrainAlternativeRecoveryCapacityEquivocations(
                *context.paymaster, store, recovery, recovery_error,
                EquivocationBlockPolicy::OBSERVE_ONLY,
                /*lease_messages=*/false)) {
            remember_error(recovery_error);
        }
    }
    if (!first_error.empty()) {
        error = std::move(first_error);
        return false;
    }
    error.clear();
    return true;
}

} // namespace wallet
