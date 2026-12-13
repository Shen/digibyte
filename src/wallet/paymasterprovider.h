// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Durable commit recovery and exact wallet transaction integration. */

#ifndef DIGIBYTE_WALLET_PAYMASTERPROVIDER_H
#define DIGIBYTE_WALLET_PAYMASTERPROVIDER_H

#include <paymaster/directory.h>
#include <paymaster/provider.h>
#include <paymaster/recovery.h>
#include <paymaster/reservation.h>
#include <paymaster/sponsorship.h>
#include <paymaster/wire.h>
#include <paymaster/validation.h>
#include <primitives/transaction.h>

#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace DigiDollar::Paymaster { class Manager; }

namespace wallet {

class CWallet;
class WalletBatch;
enum class DatabaseReadStatus;

/** Only absence of policy and history permits initialization. Existing
 * history is preserved when finite setup precedes recurring-policy enrollment. */
DatabaseReadStatus PaymasterPolicyLedgerStatus(DatabaseReadStatus policy, DatabaseReadStatus ledger,
                                               bool allow_existing_setup_history = false);
DatabaseReadStatus ReadPaymasterMaintenanceState(WalletBatch& batch,
    DigiDollar::Paymaster::ProviderLiquidityPolicy& policy,
    DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger);

/** Result of revalidating and replaying one already durable, fully signed
 * provider commit. Recovery never creates a new signature or starts the
 * provider runtime. */
struct DurablePaymasterCommitRecovery {
    bool broadcast{false};
    bool already_confirmed{false};
    std::string error;
};

/** Aggregate startup-recovery result. Errors contain stable error codes only;
 * transaction, request, session and provider identifiers are deliberately not
 * exposed to ordinary logs. */
struct DurablePaymasterRecoveryReport {
    size_t candidates{0};
    size_t recovered{0};
    size_t already_confirmed{0};
    std::vector<std::string> errors;
};

/** How the exact-final preflight may interact with txindex. Wallet-load and
 * periodic recovery must never block startup, while an explicit RPC may wait
 * for the already-required index to catch up. */
enum class ExactFinalTxIndexMode {
    NONBLOCKING,
    WAIT_FOR_SYNC,
};

/** Recovery may observe exact historical work without submitting it. Startup
 * follows ordinary wallet local-only submission; periodic relay is scheduled by
 * ShouldResend. Every submitting mode still respects walletbroadcast. */
enum class ExactFinalBroadcastMode { OBSERVE_ONLY, SUBMIT_LOCAL, RELAY };

enum class ExactFinalTransactionPresence {
    NONE,
    MEMPOOL,
    STEMPOOL,
    CONFIRMED,
};

/** Failure established by the producing operation, never by diagnostic text.
 * Unreadable or damaged local authority is not a payment conflict. */
enum class PaymasterFinalizationFailure {
    NONE,
    LOCAL_UNAVAILABLE,
    LOCAL_AUTHORITY_INVALID,
    TRANSACTION_REJECTED,
    OBSERVED_CONFLICT,
};

constexpr bool IsLocalPaymasterFinalizationFailure(PaymasterFinalizationFailure failure)
{
    return failure != PaymasterFinalizationFailure::TRANSACTION_REJECTED &&
           failure != PaymasterFinalizationFailure::OBSERVED_CONFLICT;
}

struct ExactFinalTransactionPreflight;

/** Immutable observation issued by the exact-final preflight. Its public
 * snapshot is informational; wallet mutation requires this bound observation
 * and a fresh chain/pool check under the mutation locks. It grants no signing
 * or spending authority. */
class ExactFinalWalletObservation final {
private:
    friend class DigiDollar::Paymaster::ExactFinalPreflight;
    friend bool ApplyExactPaymasterFinalObservation(CWallet&, const CTransactionRef&,
        const ExactFinalTransactionPreflight&, std::string&, PaymasterFinalizationFailure*);
    ExactFinalWalletObservation(const CTransactionRef& transaction,
        const ChainstateManager& chainman, const uint256& tip,
        const ExactFinalTransactionPreflight& snapshot);
    CTransactionRef m_transaction;
    const ChainstateManager* m_chainman;
    uint256 m_tip;
    ExactFinalTransactionPresence m_presence;
    uint256 m_consensus_wtxid;
    uint256 m_confirmed_block;
    int m_confirmed_height;
    int m_confirmed_position;
    int m_confirmation_depth;
};

/** Authoritative result of checking an exact final transaction against all
 * local transaction locations and the mempool policy engine. A copy that the
 * node holds in a pool or an active-chain block counts as present when it
 * carries the same signed template (IsSamePaymasterFinalTemplate). */
struct ExactFinalTransactionPreflight {
    PaymasterFinalizationFailure failure{PaymasterFinalizationFailure::LOCAL_UNAVAILABLE};
    ExactFinalTransactionPresence presence{
        ExactFinalTransactionPresence::NONE};
    //! wtxid of the copy behind `presence`: the final's own wtxid, or that of
    //! a witness variant the node validated. Null while presence is NONE.
    uint256 consensus_wtxid;
    uint256 confirmed_block;
    int confirmed_height{-1};
    int confirmed_position{-1};
    int confirmation_depth{0};
    std::optional<DigiDollar::Paymaster::ExactFinalTransactionProof> final_proof;
    std::optional<ExactFinalWalletObservation> wallet_observation;
};

/** Whether `observed` carries the same signed template as `expected`: equal
 * txid and identical serialization without witness data. Such a copy spends
 * the same inputs to the same outputs. It may stand in for the exact final
 * only when the node itself validated it, in a pool or an active-chain block;
 * a local wallet row or a caller-supplied copy never qualifies on its own. */
bool IsSamePaymasterFinalTemplate(const CTransaction& observed, const CTransaction& expected);

/** Shared final-transaction firewall used by RPC, recovery and background
 * processing. A pool or active-chain copy with the same txid but a different
 * template is a hard conflict; a validated witness variant is the same
 * payment. An otherwise unknown transaction must pass test-accept. */
bool PreflightExactPaymasterFinalTransaction(
    CWallet& wallet,
    const CTransactionRef& transaction,
    ExactFinalTxIndexMode txindex_mode,
    ExactFinalTransactionPreflight& result,
    std::string& error);

/** Recheck and persist only the exact observation issued by the preflight.
 * Does not wait for txindex or grant financial execution authority. */
bool ApplyExactPaymasterFinalObservation(CWallet& wallet,
    const CTransactionRef& transaction, const ExactFinalTransactionPreflight& observation,
    std::string& error,
    PaymasterFinalizationFailure* failure = nullptr);

namespace paymaster_app {
/** Require the index to match the current active tip, including its hash.
 * Nonblocking callers never drain validation callbacks on the scheduler. */
bool ProviderTxIndexIsReady(CWallet& wallet, bool wait_for_sync);

struct ClientFinalExecutionResult {
    CTransactionRef transaction;
    bool already_confirmed{false};
    bool relay_submitted{false};
};
/** Resume an exact durable client final. The txid is only a locator: authoritative
 * bytes, payment/recovery binding and accepted authorization are reloaded before
 * execution. All client entry points use this operation after their atomic commit.
 * Throws ApplicationError on failure, retaining signed authority and reservations.
 * Startup uses NONBLOCKING; neither mode authorizes safety-depth pruning. */
ClientFinalExecutionResult ExecuteDurableClientFinal(
    CWallet& wallet, const uint256& txid, int64_t now,
    DigiDollar::Paymaster::Manager* manager,
    ExactFinalTxIndexMode txindex_mode = ExactFinalTxIndexMode::WAIT_FOR_SYNC,
    ExactFinalBroadcastMode broadcast_mode = ExactFinalBroadcastMode::RELAY);
} // namespace paymaster_app


/** Persist the exact current native wallet record before acknowledging a
 * Paymaster operation. AddToWallet may retain memory after a failed write.
 * The row must hold `transaction` itself, or the validated witness variant
 * named by a current preflight's `consensus_wtxid`.
 * This does not authorize insertion, signing, broadcasting or accounting. */
bool PersistExactPaymasterWalletTransaction(CWallet& wallet,
    const CTransactionRef& transaction, std::string& error,
    const uint256& consensus_wtxid = uint256{});

/** A new provider signature must not reuse inputs retained by unresolved
 * maintenance. Exact durable signature replay does not call this guard. */
bool CheckPaymasterMaintenanceInputsAvailable(
    const CWallet& wallet, const std::vector<COutPoint>& inputs,
    std::string& error);

/** Insert and broadcast one exact, fully-authorized Paymaster transaction.
 * Mempool, stempool and confirmed entries with the same txid must carry the
 * same signed template; a wallet row must hold these bytes or the validated
 * variant. The pool comparison is held through broadcast under cs_main, so the
 * announced entry is the one compared. */
bool InsertAndBroadcastExactPaymasterTransaction(
    CWallet& wallet,
    const CTransactionRef& transaction,
    bool& already_confirmed,
    std::string& error,
    ExactFinalBroadcastMode broadcast_mode = ExactFinalBroadcastMode::RELAY,
    PaymasterFinalizationFailure* failure = nullptr);

/** Also report successful submission to the node's relay path. */
bool InsertAndBroadcastExactPaymasterTransaction(
    CWallet& wallet, const CTransactionRef& transaction, bool& already_confirmed,
    std::string& error, ExactFinalBroadcastMode broadcast_mode,
    PaymasterFinalizationFailure* failure, bool& relay_submitted,
    const DigiDollar::Paymaster::PaymentSession* client_payment = nullptr);

/** Revalidate and insert/broadcast the exact transaction in a durable provider
 * commit. Quote/retry expiry is not an authorization revocation mechanism and
 * therefore never suppresses exact recovery. */
DurablePaymasterCommitRecovery RecoverDurablePaymasterCommit(
    CWallet& wallet,
    const DigiDollar::Paymaster::ProviderCommitRecord& commit,
    int64_t now,
    ExactFinalBroadcastMode broadcast_mode = ExactFinalBroadcastMode::RELAY);

/** Reconcile canonical state, then retire transport for the closed clients. */
bool ReconcilePaymasterSessionsAtTip(CWallet& wallet, int64_t now, std::string& error);

/** Best-effort wallet-load recovery for every durable provider commit and for
 * each exact V14 PROVIDER_SIGNED attempt whose atomic commit was interrupted.
 * Promotion consumes only the already identity-signed private result envelope
 * and never accesses a signing key. This is intentionally independent from
 * startpaymaster and never publishes an announcement or changes the ephemeral
 * provider-running state. */
DurablePaymasterRecoveryReport RecoverDurablePaymasterCommits(
    CWallet& wallet,
    int64_t now);
/** Periodic recovery uses bounded raw pages; startup retains a complete pass. */
DurablePaymasterRecoveryReport RecoverDurablePaymasterCommits(
    CWallet& wallet, int64_t now, bool bounded,
    ExactFinalBroadcastMode broadcast_mode = ExactFinalBroadcastMode::SUBMIT_LOCAL);

bool SetPaymasterProviderPolicy(CWallet& wallet,
                                const DigiDollar::Paymaster::ProviderPolicy& policy,
                                int64_t now,
                                std::string& error);

bool CheckPaymasterProviderPolicyActivation(const DigiDollar::Paymaster::ProviderPolicy& policy, std::string& error);

std::optional<DigiDollar::Paymaster::MerchantVoucher> IssuePaymasterMerchantVoucher(
    CWallet& wallet, const uint256& invoice, const CScript& recipient,
    DigiDollar::Paymaster::DDCents amount, DigiDollar::Paymaster::DGBSatoshis maximum_network_fee,
    DigiDollar::Paymaster::DDCents maximum_service_fee, int64_t lifetime, int64_t now, std::string& error,
    const uint256& batch_commitment = {}, bool canonical_batch = false);

bool SetPaymasterProviderEnabled(CWallet& wallet,
                                 bool enabled,
                                 int64_t now,
                                 std::string& error);

/** Persist provider runtime behavior. Runtime mode changes are policy-neutral:
 * callers are responsible for requiring a stopped provider before changing
 * the mode. Autostart never stores or obtains a wallet passphrase. */
/** Persist a stop under the caller-held provider-work guard. */
bool PausePaymasterProvider(CWallet& wallet, bool pause_setup, int64_t now, std::string& error);

bool SetPaymasterProviderRuntimeSettings(
    CWallet& wallet,
    DigiDollar::Paymaster::ProviderOperationMode operation_mode,
    bool autostart,
    int64_t now,
    std::string& error);

bool GetPaymasterProviderPolicy(const CWallet& wallet,
                                DigiDollar::Paymaster::ProviderPolicy& policy);

bool GetPaymasterProviderSettings(const CWallet& wallet,
                                  DigiDollar::Paymaster::ProviderSettings& settings);

/** Persist the wallet-local provider loss ceilings and initialize the
 * monotonic budget ledger. The policy is never advertised to peers. */
bool SetPaymasterProviderSafetyPolicy(
    CWallet& wallet,
    const DigiDollar::Paymaster::ProviderSafetyPolicy& policy,
    int64_t now,
    std::string& error);

bool GetPaymasterProviderSafetyPolicy(
    const CWallet& wallet,
    DigiDollar::Paymaster::ProviderSafetyPolicy& policy);

bool GetPaymasterProviderBudgetLedger(
    const CWallet& wallet,
    DigiDollar::Paymaster::ProviderBudgetLedger& ledger);

/** Persist automatic liquidity targets and finite maintenance budgets. The
 * approval bit is the operator's one-time consent to paid replenishment. */
bool SetPaymasterProviderLiquidityPolicy(
    CWallet& wallet,
    const DigiDollar::Paymaster::ProviderLiquidityPolicy& policy,
    int64_t now,
    std::string& error);

bool GetPaymasterProviderLiquidityPolicy(
    const CWallet& wallet,
    DigiDollar::Paymaster::ProviderLiquidityPolicy& policy);

bool GetPaymasterProviderMaintenanceLedger(
    const CWallet& wallet,
    DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger);

/** Persist the wallet-local client service-fee ceilings and initialize its
 * durable rolling-day ledger. */
bool SetPaymasterClientSafetyPolicy(
    CWallet& wallet,
    const DigiDollar::Paymaster::ClientSafetyPolicy& policy,
    int64_t now,
    std::string& error);

struct ClientFeeBudgetSnapshot {
    bool have_policy{false};
    bool have_ledger{false};
    int64_t accounting_time_high_water{0};
    DigiDollar::Paymaster::ClientSafetyPolicy policy;
    DigiDollar::Paymaster::ClientFeeBudget budget;
};
/** One wallet-locked policy/ledger observation. Absence is distinct from a read error. */
bool CaptureClientFeeBudget(const CWallet& wallet, int64_t now,
                            ClientFeeBudgetSnapshot& snapshot, std::string& error);
bool GetPaymasterClientSafetyPolicy(
    const CWallet& wallet,
    DigiDollar::Paymaster::ClientSafetyPolicy& policy);

/** Recheck current wallet-local fee approval before creating new authority. */
bool CheckPaymasterClientServiceFee(const CWallet& wallet,
                                   DigiDollar::Paymaster::DDCents recipient_amount,
                                   DigiDollar::Paymaster::DDCents service_fee,
                                   std::string& error);
bool CheckPaymasterRecoveryServiceFee(const CWallet& wallet,
                                     const DigiDollar::Paymaster::AlternativeRecoveryManifest& manifest,
                                     std::string& error);

bool GetPaymasterClientFeeLedger(
    const CWallet& wallet,
    DigiDollar::Paymaster::ClientFeeLedger& ledger);

bool SetPaymasterProviderPoolEntries(
    CWallet& wallet,
    const std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& entries,
    std::string& error);

bool GetPaymasterProviderPoolEntries(
    const CWallet& wallet,
    std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& entries);

/** Collect maintenance sources and manually unavailable pool outputs with cs_wallet held. */
bool ReadUnavailableProviderPoolInputs(const CWallet& wallet,
    const std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& entries,
    std::set<COutPoint>& unavailable_inputs, std::string& error);

/** Readiness uses the shared pool rules and respects ordinary/manual wallet locks. */
DigiDollar::Paymaster::ProviderPoolReadiness GetPaymasterProviderPoolReadiness(
    const CWallet& wallet,
    const std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& entries,
    const DigiDollar::Paymaster::ProviderPolicy& policy,
    int32_t tip_height,
    int32_t minimum_confirmations);

/** The one rule for letting a pool entry leave the pool, shared by capital
 * release and RELEASE_SLOT: AVAILABLE without any reservation, a confirmed
 * unspent wallet output whose script, ownership and value match the entry.
 * check_manual_lock also treats an operator lock as a veto. Returns nullptr
 * when releasable, otherwise the PAYMASTER_CAPITAL_* reason. */
const char* PoolEntryReleaseBlocker(const CWallet& wallet, WalletBatch& batch,
                                    const DigiDollar::Paymaster::ProviderPoolEntry& entry,
                                    bool check_manual_lock);

/** Wallet-local, fee-free release of all quiescent pool capital. The caller
 * holds the provider work guard and verifies the runtime is stopped. Neither
 * preview nor execution signs, broadcasts, abandons or erases recovery data.
 * A changed plan (including a replay after success) must be reviewed again.
 * cancel_uncreated explicitly includes uncreated reserve funding in that
 * review; it cannot cancel signed/ambiguous work or be used for recovery.
 * checkpoint_lost, only with recovery, releases when this node holds no
 * usable checkpoint (CheckPaymasterLostCheckpointRecovery). It guards the
 * wallet as restored and retires the identity in this wallet only; the
 * checkpoint file is never recreated, so other copies are not fenced. */
struct PaymasterCapitalRelease {
    uint256 plan_id;
    int64_t dgb_satoshis{0};
    int64_t dd_cents{0};
    uint32_t entries{0};
    uint32_t uncreated_maintenance{0};
    bool recovery_release{false};
    bool checkpoint_lost{false};
};
/** Preserve ordinary wallet change from an exact provider final after
 * successor selection. Existing inventory and history always take priority. */
bool CollectOrdinaryProviderChange(const CWallet& wallet, WalletBatch& batch,
    const DigiDollar::Paymaster::ProviderCommitRecord& commit, const CTransaction& transaction,
    const std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& pool,
    std::optional<DigiDollar::Paymaster::DGBSatoshis> threshold,
    std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& ordinary_change, std::string& error);
bool ReleasePaymasterCapital(CWallet& wallet, bool execute, const uint256& expected_plan,
                            int64_t now, PaymasterCapitalRelease& result, std::string& error,
                            bool recovery = false, bool cancel_uncreated = false,
                            bool checkpoint_lost = false);

struct PaymasterMaintenanceCancellation {
    uint256 plan_id;
    int64_t released_fee_budget{0};
};
enum class PaymasterMaintenanceReleaseKind { RESERVE_FUNDING, CARRIER_WITHDRAWAL };
struct PaymasterMaintenanceRelease {
    DigiDollar::Paymaster::ProviderMaintenanceLedger ledger;
    std::vector<DigiDollar::Paymaster::ProviderPoolEntry> pool;
    int64_t released_fee_budget{0};
};
/** Prepare a release only after excluding independent signing evidence. Caller
 * holds cs_wallet and atomically persists both returned accounting records.
 * Withdrawal additionally requires the exact reserved, unspent source pool. */
bool PreparePaymasterMaintenanceRelease(
    CWallet& wallet, const DigiDollar::Paymaster::ProviderMaintenanceLedger& current,
    const std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& pool,
    const std::vector<uint256>& operation_ids, PaymasterMaintenanceReleaseKind kind,
    int64_t now, PaymasterMaintenanceRelease& released, std::string& error);
/** Build the same conservative cancellation transition for setup, selected
 * maintenance and retirement. Caller retains cs_wallet and atomically writes
 * the returned ledger with its role-specific policy changes. No I/O mutation. */
bool PreparePaymasterMaintenanceCancellation(
    CWallet& wallet, const DigiDollar::Paymaster::ProviderMaintenanceLedger& current,
    const std::vector<uint256>& operation_ids, int64_t now,
    DigiDollar::Paymaster::ProviderMaintenanceLedger& cancelled,
    int64_t& released_fee_budget, std::string& error);
/** Cancel only explicitly selected, provably uncreated reserve funding and
 * disable recurring refill atomically. Retains pools, provider settings and
 * unrelated/signed work. Caller must hold the provider work guard. */
bool CancelPaymasterMaintenance(CWallet& wallet, const std::vector<uint256>& operation_ids,
                               bool execute, const uint256& expected_plan, int64_t now,
                               PaymasterMaintenanceCancellation& result, std::string& error);

/** Review/adopt a current restored provider using an independently retained
 * checkpoint. Reuses the full quiescent-capital checks without releasing any
 * reserve or changing spending budgets. Provider stays persistently stopped. */
bool AdoptPaymasterBackup(CWallet& wallet, bool execute, const uint256& expected_plan,
                         int64_t now, PaymasterCapitalRelease& result, std::string& error);

/** Build the short-lived, provider-authenticated proof for one validated
 * PMCAPREQ. The supplied entries must be a confirmed operational slot that is
 * either AVAILABLE or already RESERVED by request.client_nonce. This helper
 * does not reserve the entries;
 * callers must persist the snapshot-to-quote binding atomically before
 * disclosing any client payment intent. */
bool BuildPaymasterCapacityProof(
    CWallet& wallet,
    const DigiDollar::Paymaster::ProviderIdentityRecord& identity,
    const DigiDollar::Paymaster::PaymasterCapacityRequest& request,
    const std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& selected_entries,
    const uint256& expected_genesis,
    const uint256& reference_block,
    int64_t now,
    DigiDollar::Paymaster::PaymasterCapacityProof& proof,
    std::string& error);

/** Atomically bind one confirmed operational slot to the canonical request
 * hash and request.client_nonce, then persist the exact signed response in the
 * same database transaction. canonical_netgroup is transient
 * NetGroupManager output and is wallet-HMACed before any database write. An
 * exact retry returns the byte-identical stored proof; reusing a nonce for
 * different request content is a conflict. */
bool ReserveAndBuildPaymasterCapacityProof(
    CWallet& wallet,
    const DigiDollar::Paymaster::ProviderIdentityRecord& identity,
    const DigiDollar::Paymaster::PaymasterCapacityRequest& request,
    const uint256& expected_genesis,
    const uint256& reference_block,
    int32_t tip_height,
    int32_t minimum_confirmations,
    const std::vector<unsigned char>& canonical_netgroup,
    int64_t now,
    DigiDollar::Paymaster::PaymasterCapacityProof& proof,
    std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& reserved,
    std::string& error);

/** Build and sign the provider's public discovery record from confirmed,
 * wallet-owned admission pool entries. Allocating its monotonic sequence is
 * durable; a later failure may skip a sequence but can never reuse one.
 */
bool BuildPaymasterAnnouncement(
    CWallet& wallet,
    const DigiDollar::Paymaster::ProviderIdentityRecord& identity,
    const DigiDollar::Paymaster::ProviderPolicy& policy,
    const std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& pool_entries,
    const CService& endpoint,
    const uint256& genesis_hash,
    const uint256& reference_block,
    int64_t now,
    uint8_t permitted_funding_models,
    DigiDollar::Paymaster::Announcement& announcement,
    std::string& error);

/** Build a provider-signed, non-gossiped restricted service descriptor. */
bool BuildRestrictedServiceDescriptor(
    CWallet& wallet,
    const DigiDollar::Paymaster::ProviderIdentityRecord& identity,
    const DigiDollar::Paymaster::ProviderPolicy& policy,
    const std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& pool_entries,
    const CService& endpoint,
    const XOnlyPubKey& sponsor_authorization_key,
    const std::string& sponsor_display_name,
    const uint256& genesis_hash,
    const uint256& reference_block,
    int64_t now,
    int64_t expires_at,
    DigiDollar::Paymaster::RestrictedServiceDescriptor& descriptor,
    std::string& error);

} // namespace wallet

#endif // DIGIBYTE_WALLET_PAYMASTERPROVIDER_H
