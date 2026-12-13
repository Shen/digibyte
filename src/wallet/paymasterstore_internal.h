// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Internal helpers shared by the domain-specific PaymasterStore units. */

#ifndef DIGIBYTE_WALLET_PAYMASTERSTORE_INTERNAL_H
#define DIGIBYTE_WALLET_PAYMASTERSTORE_INTERNAL_H

#include <kernel/cs_main.h>
#include <paymaster/psbt.h>
#include <streams.h>
#include <version.h>
#include <wallet/paymasterstore.h>
#include <wallet/walletdb.h>

#include <optional>
#include <set>
#include <string_view>
#include <vector>

class CTxMemPool;
namespace wallet { class PaymasterInputConflictProof; }
namespace wallet::paymaster_store::internal {
using namespace DigiDollar::Paymaster;

bool CheckFeeReplacementRelay(CTxMemPool& pool, const PaymasterFeeReplacementTerms& terms,
                              const CollaborativePSBTTemplate& trusted, std::string& error);

/** Prepare a local ledger for a verified replacement. Only an authenticated
 * disconnected original may start from SPENT. The increased fee still needs
 * ReserveProviderReplacementBudget before any new signature. */
bool PrepareProviderReplacementBudget(WalletBatch& batch, const ProviderAttempt& attempt, const PaymentIntent& intent,
                                      const ProviderSafetyPolicy& policy, ProviderBudgetLedger& ledger,
                                      BudgetReservationState& expected_state, int64_t now, std::string& error);

inline constexpr size_t MAX_RECOVERY_ENDPOINT_BYTES{512};
inline constexpr int64_t CAPACITY_REPLAY_RETENTION_SECONDS{24 * 60 * 60};
inline constexpr size_t MAX_RETAINED_PROVIDER_SESSIONS{8192};
inline constexpr size_t MAX_PROVIDER_SESSION_PRUNES_PER_PASS{64};
inline constexpr size_t MAX_PROVIDER_CAPACITY_CLEANUP_RESPONSES{64};
inline constexpr size_t MAX_PROVIDER_CAPACITY_CLEANUP_BYTES{4 * (MAX_DIRECT_MESSAGE_BYTES + 128)};

/** Transport only. A reversible conflict keeps its payment and recovery
 * channels until the store returns the conflict tombstone. */
inline bool IsClientTransportClosed(const PaymentSession& session)
{
    return !session.provider_side &&
        (session.state == SessionState::CONFIRMED || session.state == SessionState::CANCELED_SAFE ||
         (session.state == SessionState::CONFLICTED && session.created_at == 0 && session.updated_at == 0 &&
          session.attempt_ids.empty() && session.user_inputs.empty()));
}

/** Normal sessions and active alternative provider recoveries share one
 * history budget. Confirmed recovery evidence is archived by maintenance at
 * the reorg safety depth and remains available through exact point reads. */
bool CheckProviderHistoryCapacity(WalletBatch& batch, WalletDatabase& database, const std::string& request_id,
                                  std::string& error, const uint256& recovery_id = {});

/** Translate typed wallet-database failures into stable Paymaster errors
 * without collapsing a present-but-unreadable authority record into absence. */
std::string PersistedVersionError(std::string_view record_type,
                                  uint16_t found,
                                  uint16_t expected,
                                  std::string_view invalid_error);

template <typename T>
std::string PersistedReadError(DatabaseReadStatus status,
                               std::string_view record_type,
                               const T& record,
                               std::string_view missing_error,
                               std::string_view invalid_error)
{
    if (status == DatabaseReadStatus::NOT_FOUND) {
        return std::string{missing_error};
    }
    if (status == DatabaseReadStatus::UNSUPPORTED_VERSION) {
        return PersistedVersionError(record_type, record.version,
                                     T::CURRENT_VERSION, invalid_error);
    }
    return std::string{invalid_error};
}

std::string ProviderPoolReadError(const std::vector<ProviderPoolEntry>& entries);
/** Exact current chain observation; uncertainty cannot revive an invalidated
 * successor. Does not sign, broadcast or write financial authority. */
bool ObservePaymasterPoolSuccessorReconfirmation(CWallet& wallet, const CTransaction& transaction);
bool Abort(WalletBatch& batch, std::string& error, const char* code);
/** Commit an existing wallet transaction together with the mandatory downgrade
 * fence when spending authority may exist. Publish flags only after success.
 * Callers retain cs_wallet across their complete transition. */
bool CommitWithPaymasterAuthorizationProtection(CWallet& wallet, WalletBatch& batch,
                                                bool authorization_may_exist,
                                                std::string& error);
/** A negative result/release needs proven absence of independent provider
 * signature evidence, including unknown and unreadable records. */
bool RequireNoProviderSignatureEvidence(WalletBatch& batch, const uint256& commit_key,
                                       std::string& error);
bool ReadMerchantRedemption(WalletBatch& batch, const ProviderAttempt& attempt, int64_t quote_expiry,
                            SponsorshipAuthorizationRecord& redemption, std::string& error);
/** Provider-local closure authenticates any retained negative response; a
 * response carrying final bytes, unknown records or a commit always veto it. */
bool ValidateProviderUnsignedAttempt(WalletBatch& batch, const PaymentSession& session,
                                      const ProviderAttempt& attempt, std::string& error);
bool ValidateProviderUnsignedRecovery(WalletBatch& batch, const AlternativeRecoveryRecord& recovery,
                                       std::string& error);
bool ValidateProviderAttemptReleaseBindings(const PaymentSession& session,
    const ProviderAttempt& attempt, const std::vector<ProviderPoolEntry>& pool, std::string& error);
bool ValidateProviderRecoveryReleaseBindings(const AlternativeRecoveryRecord& recovery,
    const std::vector<ProviderPoolEntry>& pool, std::string& error);
/** Shared financial transition for normal and recovery closures. Callers first
 * authenticate the corresponding authority and budget binding, retain
 * cs_wallet, and commit this working copy together with its terminal record.
 * A live signed proof retains the physical hold independently of the budget.
 * already_closed requires an authenticated closed owner and permits pruned
 * released-budget history, never a missing reservation for fresh closure. */
bool ReleaseProviderUnsignedBindings(const uint256& commit_key,
    const std::vector<COutPoint>& inputs, int64_t now, int64_t capacity_expires_at,
    std::vector<ProviderPoolEntry>& pool, ProviderBudgetLedger& ledger,
    std::string& error, bool already_closed = false);
/** Unsigned cancellation/expiry additionally require absent user authority. */
bool RequireNoAuthorizationEvidence(WalletBatch& batch, const uint256& commit_key,
                                    std::string& error);
/** Check one client attempt and its independent signature records. The
 * local-signature exception is reserved for explicit unsigned closure. */
bool RequireUnsignedClientAttempt(WalletBatch& batch, const ProviderAttempt& attempt,
                                  bool local_signature, std::string& error);
/** Prove a complete client session unsigned before releasing inputs or fee
 * authority. A bound negative response alone is not signature evidence. */
bool RequireNoClientAuthorizationEvidence(WalletBatch& batch, const PaymentSession& session,
                                          std::string& error, const uint256& local_signature_attempt = {});
/** Bounded observation of directly indexed artifacts. Success does not prove
 * absence of unindexed recovery evidence and grants no mutation authority. */
bool CheckIndexedClientAuthorizationEvidence(WalletBatch& batch, const PaymentSession& session,
                                             std::string& error);
/** Historical acceptance binding; expiry now never invalidates an old proof.
 * This predicate alone does not establish an active attempt or permit signing. */
bool HasAcceptedClientManifest(const ProviderAttempt& attempt, int64_t observation_time);
bool LoadClientProviderFirstApproval(WalletBatch& batch, const PaymentSession& session,
    const ProviderAttempt& attempt, ProviderFirstSignatureRequest& approval,
    int64_t now, PaymasterQuoteRequest& quote_request, PaymasterQuoteResponse& quote_response,
    CollaborativePSBTTemplate& trusted, std::string& error);
/** Recheck the accepted approval and the exact authenticated provider-only
 * PSBT. The observation time applies to the reply, not to new USER signing. */
bool ValidateClientProviderFirstResponse(WalletBatch& batch, const PaymentSession& session,
    const ProviderAttempt& attempt, const ProviderFirstSignatureResponse& response,
    int64_t now, PaymasterQuoteRequest& quote_request, PaymasterQuoteResponse& quote_response,
    CollaborativePSBTTemplate& trusted, std::string& error);
bool MakeProviderPoolRoom(std::vector<ProviderPoolEntry>& entries, size_t additional, std::string& error);
bool MakeProviderPoolRoom(std::vector<ProviderPoolEntry>& entries, size_t additional, std::string& error,
    const std::set<COutPoint>& retained);
/** Read a disposition from the original inventory or its durable terminal
 * history. Preserve the original snapshot while pruning the working vector. */
DatabaseReadStatus ReadProviderPoolDisposition(WalletBatch& batch,
    const std::vector<ProviderPoolEntry>& original, const COutPoint& outpoint, ProviderPoolEntry& entry);
bool ValidateProviderPoolSources(const std::vector<ProviderPoolEntry>& pool,
    const uint256& commit_key, const std::vector<COutPoint>& inputs, PoolEntryState state, std::string& error);
/** Prepare the original's sources for the first bump after a disconnect.
 * Requires an authenticated provider commit. Persist only alongside the new signature. */
bool PrepareOriginalReplacementSources(const ProviderCommitRecord& commit, const CTransactionRef& live_original,
    std::vector<ProviderPoolEntry>& pool, bool& repaired, std::string& error);
bool ValidateProviderPoolReservation(const std::vector<ProviderPoolEntry>& pool,
    const uint256& commit_key, const std::vector<COutPoint>& inputs, std::string& error);
/** Output locations derived only from a fully authenticated exact final.
 * This plan is not independent signing or spending authority. */
struct ProviderPoolSuccessorPlan {
    std::optional<COutPoint> carrier_input;
    std::optional<uint32_t> carrier_output;
    std::optional<uint32_t> dgb_change_output;
    DDCents service_fee;
    DGBSatoshis maximum_network_fee;
};
/** Keep change that covers the advertised cap in the pool, even when
 * temporarily unusable. Older records can lack an advertised policy. */
inline DGBSatoshis ProviderChangeThreshold(const std::optional<ProviderPolicy>& policy, DGBSatoshis reserved_fee)
{
    return policy ? policy->maximum_network_fee : reserved_fee;
}
bool RegisterProviderPoolSuccessors(CWallet& wallet, const ProviderPoolSuccessorPlan& plan,
                                    const ProviderCommitRecord& commit,
                                    const CTransaction& transaction,
                                    const std::optional<ProviderPolicy>& policy,
                                    std::vector<ProviderPoolEntry>& entries,
                                    bool& changed, std::string& error,
                                    const std::vector<ProviderPoolEntry>* source_entries = nullptr);
bool RegisterProviderPoolSuccessors(CWallet& wallet, const ProviderAttempt& attempt,
                                    const ProviderCommitRecord& commit,
                                    const CTransaction& transaction,
                                    const std::optional<ProviderPolicy>& policy,
                                    std::vector<ProviderPoolEntry>& entries,
                                    bool& changed,
                                    std::string& error,
                                    const std::vector<ProviderPoolEntry>* source_entries = nullptr);
bool RegisterProviderRecoveryPoolSuccessors(CWallet& wallet, const AlternativeRecoveryRecord& recovery,
                                    const ProviderCommitRecord& commit,
                                    const std::optional<ProviderPolicy>& policy,
                                    std::vector<ProviderPoolEntry>& entries,
                                    bool& changed, std::string& error,
                                    const std::vector<ProviderPoolEntry>* source_entries = nullptr);
bool PrepareProviderTransferFinanceEvent(WalletBatch& batch,
                                         const ProviderIdentityRecord& identity,
                                         const ProviderAttempt& attempt,
                                         const ProviderCommitRecord& commit,
                                         const uint256& expected_genesis,
                                         ProviderFinanceMetadata& ledger,
                                         ProviderFinanceEvent& event,
                                         bool& changed,
                                         std::string& error);
bool PrepareProviderReplacementFinanceEvent(CWallet& wallet, const ProviderIdentityRecord& identity,
    const ProviderAttempt& attempt, const ProviderCommitRecord& commit, const ProviderFinanceEvent& previous,
    int64_t now, ProviderFinanceEvent& confirmed, std::string& error);
bool PrepareProviderRecoveryFinanceEvent(WalletBatch& batch,
                                         const ProviderIdentityRecord& identity,
                                         const AlternativeRecoveryRecord& recovery,
                                         const ProviderCommitRecord& commit,
                                         ProviderFinanceMetadata& ledger,
                                         ProviderFinanceEvent& event,
                                         bool& changed,
                                         std::string& error);
bool HasAuthorizationRisk(SessionState state);
bool AttemptHasReached(AttemptState state, AttemptState threshold);
bool HasTimelyDurableProviderSignature(const ProviderAttempt& attempt);

// Provider budget and commit authorization firewalls shared by normal and
// alternative-recovery finalization paths.
/** Validate SPENT authority from the rolling ledger or an exact locally
 * retained commit after its accounting window. Never grants a new signature,
 * writes a reservation, or changes expenditure timestamps. */
bool ValidateRetainedProviderBudget(WalletBatch& batch,
                                    const ProviderAttempt& attempt,
                                    const ProviderSafetyPolicy& policy,
                                    const ProviderBudgetLedger& ledger,
                                    std::string& error);
/** Closure-only budget proof; requires a freshly verified mature input
 * conflict. Does not grant execution authority or change rolling accounting. */
bool ValidateProviderConflictBudget(CWallet& wallet, WalletBatch& batch, const ProviderAttempt& attempt,
    const ProviderCommitRecord& commit, const PaymasterInputConflictProof& proof, std::string& error);
bool ValidateRetainedProviderRecoveryBudget(WalletBatch& batch,
                                            const AlternativeRecoveryRecord& recovery,
                                            const ProviderBudgetLedger& ledger,
                                            std::string& error);
bool ValidateProviderBudgetState(const ProviderAttempt& attempt,
                                 const ProviderSafetyPolicy& policy,
                                 const ProviderBudgetLedger& ledger,
                                 BudgetReservationState expected_state,
                                 bool allow_historical_policy,
                                 std::string& error);
bool ValidateProviderAlternativeRecoveryBudgetAuthorizationImpl(
    const AlternativeRecoveryRecord& recovery,
    const ProviderSafetyPolicy* policy,
    const ProviderBudgetLedger& ledger,
    BudgetReservationState expected_state,
    bool allow_historical_policy,
    std::string& error);
bool SameCommit(const ProviderCommitRecord& lhs, const ProviderCommitRecord& rhs);

/** Serialize an authority object exactly as it is hashed, signed, compared,
 * or retained as equivocation evidence. */
template <typename T>
std::vector<unsigned char> CanonicalBytes(const T& value)
{
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << value;
    const auto bytes = MakeUCharSpan(stream);
    return {bytes.begin(), bytes.end()};
}

bool SameAlternativeRecoveryRecord(const AlternativeRecoveryRecord& lhs,
                                   const AlternativeRecoveryRecord& rhs);
bool SameAlternativeRecoveryProgression(const AlternativeRecoveryRecord& current,
                                        const AlternativeRecoveryRecord& next);
bool ValidateAlternativeRecoveryRecordShape(const AlternativeRecoveryRecord& recovery,
                                            std::string& error);
bool ValidateProviderAlternativeRecoveryCommitBinding(
    const AlternativeRecoveryRecord& recovery,
    const ProviderCommitRecord& commit,
    CMutableTransaction& transaction,
    std::vector<COutPoint>& provider_inputs,
    std::string& error);

// Exact final artifacts deliberately bind serialized bytes, txid, and wtxid;
// matching only one identifier is insufficient for restart authorization.
struct ExactFinalArtifact {
    std::vector<unsigned char> bytes;
    CMutableTransaction transaction;
    uint256 txid;
    uint256 wtxid;
};

bool DecodeExactFinalArtifact(const std::vector<unsigned char>& bytes,
                              const uint256& expected_txid,
                              ExactFinalArtifact& artifact,
                              std::string& error);
bool LoadPaymentFinalArtifact(WalletBatch& batch,
                              const PaymentSession& session,
                              ExactFinalArtifact& artifact,
                              std::optional<ProviderAttempt>& observed_attempt,
                              std::string& error);
bool LoadRecoveryFinalArtifact(WalletBatch& batch,
                               const PaymentSession& session,
                               ExactFinalArtifact& artifact,
                               std::string& error);

struct ExactFinalObservation {
    int confirmation_depth{0};
    bool in_mempool{false};
};

//! Whether `copy` is the instance of its txid that the node validated: its
//! mempool or stempool entry, or the transaction in the active-chain block
//! named by `record`, the wallet row for this txid (may be null).
bool IsNodeValidatedFinalCopy(const CWallet& wallet, const CWalletTx* record,
                              const CTransaction& copy) EXCLUSIVE_LOCKS_REQUIRED(::cs_main);
bool IsActiveChainFinalCopy(const CWallet& wallet, const CWalletTx* record,
                           const CTransaction& copy) EXCLUSIVE_LOCKS_REQUIRED(::cs_main);
//! Observe the wallet row for an exact final. A row holding another witness
//! for the same template is accepted only as the node-validated copy.
bool ObserveExactWalletArtifact(const CWallet& wallet,
                                const ExactFinalArtifact& artifact,
                                ExactFinalObservation& observation,
                                std::string& error);
//! Display only. The caller must first authenticate the final and observe
//! the selected payment on this wallet's current chain or in its pool.
bool RecordValidatedClientSend(CWallet& wallet, const PaymentSession& session,
                               const ProviderAttempt& attempt, const uint256& txid, std::string& error);
//! A signed return supersedes local payment relay, even before its provider
//! supplies the final. The original can still be observed on chain.
bool ClientPaymentRelayAllowed(const PaymasterStore& store, const PaymentSession& session, std::string& error);
//! Accept `transaction` as an observation of `artifact`: these exact bytes, or
//! the node-validated copy of the same template (requires cs_wallet).
bool ValidateExactObservedTransaction(const CWallet& wallet,
                                      const CTransaction& transaction,
                                      const ExactFinalArtifact& artifact,
                                      std::string& error);

// Capacity proof validation and equivocation evidence. Functions ending in
// Locked participate in a caller-owned wallet database transaction.
bool SameCapacitySnapshot(const ValidatedCapacitySnapshot& lhs,
                          const ValidatedCapacitySnapshot& rhs);
bool StagePendingEquivocationLocked(WalletBatch& batch,
                                    const PaymasterEquivocationEvidence& evidence,
                                    std::string& error);
bool PromotePendingEquivocationLocked(WalletBatch& batch,
                                      const PaymasterId& provider_id,
                                      std::string& error);
bool PersistEquivocation(WalletBatch& batch,
                         EquivocationKind kind,
                         const PaymasterId& provider_id,
                         const uint256& semantic_key,
                         const std::vector<unsigned char>& first_artifact,
                         const std::vector<unsigned char>& second_artifact,
                         int64_t now,
                         std::string& error);
bool DecodeCanonicalCapacityProof(const std::vector<unsigned char>& bytes,
                                  PaymasterCapacityProof& proof);
/** Validate the signed response and database indexes at creation time.
 * Callers separately evaluate live admission, expiry and pool ownership. */
bool ReadBoundProviderCapacity(WalletBatch& batch, const ProviderIdentityRecord& identity,
                               const uint256& expected_genesis, const uint256& request_hash,
                               const std::vector<unsigned char>& encoded, PaymasterCapacityRequest& request,
                               PaymasterCapacityProof& proof, std::string& error);
uint256 GetPersistedCapacitySessionKey(const PaymasterCapacityProof& proof);
bool ReadProviderCapacityRequestForContinuation(
    WalletBatch& batch,
    const ProviderIdentityRecord& identity,
    const uint256& expected_genesis,
    const PaymasterId& provider_id,
    const std::string& request_id,
    const uint256& session_id,
    const uint256& client_nonce,
    int64_t now,
    PaymasterCapacityRequest& request,
    PaymasterCapacityProof& proof,
    uint256& request_hash,
    std::string& error);
ProviderCapacityProofStatus ReadProviderCapacityRequestForContinuationWithStatus(
    WalletBatch& batch,
    const ProviderIdentityRecord& identity,
    const uint256& expected_genesis,
    const PaymasterId& provider_id,
    const std::string& request_id,
    const uint256& session_id,
    const uint256& client_nonce,
    int64_t now,
    PaymasterCapacityRequest& request,
    PaymasterCapacityProof& proof,
    uint256& request_hash,
    std::string& error);
bool CapacityProofMatchesPoolEntry(const CapacityDGBInput& input,
                                   const ProviderPoolEntry& entry);
bool CapacityProofMatchesPoolEntry(const CapacityDDCarrier& carrier,
                                   const ProviderPoolEntry& entry);
bool ValidateProviderCapacityAdmissionForCommit(
    const ProviderBudgetLedger& ledger,
    const PaymasterCapacityRequest& request,
    const uint256& request_hash,
    const uint256& quote_request_hash,
    const uint256& commit_key,
    const uint256& netgroup_bucket,
    CapacityAdmissionState expected_state,
    int64_t effective_now,
    std::string& error);
bool ValidateQuoteCapacityResources(const PaymasterCapacityProof& proof,
                                    const PaymasterQuote& quote,
                                    const ProviderAuthorizationManifest& manifest,
                                    const std::vector<ProviderPoolEntry>& pool,
                                    const uint256& client_nonce,
                                    const uint256& active_reservation_id,
                                    std::string& error);
bool ValidateRecoveryCapacityResources(
    const AlternativeRecoveryRecord& recovery,
    const PaymasterCapacityRequest& capacity_request,
    const PaymasterCapacityProof& proof,
    const std::vector<unsigned char>& persisted_proof,
    const std::vector<ProviderPoolEntry>& pool,
    const uint256& active_reservation_id,
    std::string& error);
bool ValidatePersistedCapacityClaimCandidate(
    const std::vector<unsigned char>& candidate,
    const PaymasterCapacityRequest& request,
    const XOnlyPubKey& identity_key,
    const char* corruption_error,
    std::string& error);
bool VerifyCapacityEvidenceArtifact(const std::vector<unsigned char>& bytes,
                                    const PaymasterCapacityRequest& request,
                                    const XOnlyPubKey& identity_key,
                                    PaymasterCapacityProof& proof);
bool CapacityProofContainsOutpoint(const PaymasterCapacityProof& proof,
                                   const COutPoint& outpoint);
bool RecordCapacityEquivocationLocked(
    WalletBatch& batch,
    const PaymasterCapacityRequest& request,
    const XOnlyPubKey& identity_key,
    const std::vector<unsigned char>& first_capacity_proof,
    const std::vector<unsigned char>& second_capacity_proof,
    const uint256& semantic_key,
    int64_t now,
    std::string& error);
bool RecordCapacityResourceEquivocationLocked(
    WalletBatch& batch,
    const PaymasterId& provider_id,
    const XOnlyPubKey& identity_key,
    const COutPoint& outpoint,
    const std::vector<unsigned char>& first_capacity_proof,
    const std::vector<unsigned char>& second_capacity_proof,
    int64_t now,
    std::string& error);
bool SameCapacityResourceBinding(const CapacityResourceBinding& lhs,
                                 const CapacityResourceBinding& rhs);
bool BuildCapacityResourceBindings(const ValidatedCapacitySnapshot& snapshot,
                                   const PaymasterCapacityProof& proof,
                                   std::vector<CapacityResourceBinding>& bindings,
                                   std::string& error);
/** One conflict/index mutation contract for payment and recovery capacity.
 * Prepare outside the caller's transaction (signed evidence may be persisted);
 * begin the index transaction, then add the role-specific writes and commit.
 * Callers hold cs_wallet throughout preparation and commit. */
struct CapacitySnapshotMutation {
    std::vector<CapacityResourceBinding> resources;
    std::vector<bool> replace_resources;
    bool replace_slot{false};
};
bool PrepareCapacitySnapshotMutation(
    WalletBatch& batch, const PaymasterCapacityRequest& capacity_request,
    const XOnlyPubKey& identity_key, const std::vector<unsigned char>& claim_candidate,
    const ValidatedCapacitySnapshot& snapshot, const PaymasterCapacityProof& proof,
    int64_t now, CapacitySnapshotMutation& plan, std::string& error);
bool BeginCapacitySnapshotMutation(WalletBatch& batch,
    const ValidatedCapacitySnapshot& snapshot, const CapacitySnapshotMutation& plan, std::string& error);

bool DecodeCanonicalQuoteRequest(const std::vector<unsigned char>& bytes,
                                 PaymasterQuoteRequest& request);
bool DecodeCanonicalQuoteResponse(const std::vector<unsigned char>& bytes,
                                  PaymasterQuoteResponse& response);
bool ValidatePersistedCapacityRequestAuthority(const PaymentSession& session,
                                               const ProviderAttempt& attempt,
                                               PaymasterCapacityRequest& request,
                                               std::string& error);
bool ValidatePersistedRecoveryCapacityRequestAuthority(
    const AlternativeRecoveryRecord& recovery,
    std::string& error);
bool ValidatePersistedQuoteRequestAuthority(const PaymentSession& session,
                                            const ProviderAttempt& attempt,
                                            PaymasterQuoteRequest& request,
                                            std::string& error);
bool ValidatePersistedQuoteClaimCandidate(
    const PaymentSession& session,
    const ProviderAttempt& attempt,
    const PaymasterQuoteRequest& authoritative_request,
    std::string& error);
bool RecordQuoteEquivocationPairLocked(
    WalletBatch& batch,
    const PaymentSession& session,
    const ProviderAttempt& attempt,
    const std::vector<unsigned char>& first_signed_quote,
    const std::vector<unsigned char>& second_signed_quote,
    int64_t now,
    std::string& error);
bool RecordQuoteEquivocationLocked(
    WalletBatch& batch,
    const PaymentSession& session,
    const ProviderAttempt& attempt,
    const std::vector<unsigned char>& conflicting_signed_quote,
    int64_t now,
    std::string& error);

// Result progression and reconstruction of the immutable authorization
// artifacts used at signing, finalization, and rebroadcast boundaries.
bool IsFinalResultStatus(PaymasterResultStatus status);
bool IsNegativeTerminalResultStatus(PaymasterResultStatus status);
std::vector<unsigned char> SerializeResultTransaction(
    const CMutableTransaction& transaction);
bool SameResult(const PaymasterResult& lhs, const PaymasterResult& rhs);
bool ValidateResultProgression(const PaymasterResult& previous,
                               const PaymasterResult& next,
                               bool allow_negative_to_final,
                               std::string& error);
bool ValidateQuotedTemplate(const ProviderAttempt& attempt, std::string& error);
bool LoadAttemptAuthorizationArtifacts(const ProviderAttempt& attempt,
                                       PaymasterQuoteRequest& request,
                                       PaymasterQuoteResponse& response,
                                       CollaborativePSBTTemplate& trusted,
                                       std::string& error);
bool ValidateAttemptAuthorizationManifest(const ProviderAttempt& attempt,
                                          bool provider_side,
                                          std::string& error);
/** Prove that a missing fee row belongs to an already committed client final
 * outside the rolling window. Never authorizes a first settlement. */
bool ValidatePrunedClientFinalFee(WalletBatch& batch, const PaymentSession& session,
                                  const ProviderAttempt& attempt, const ClientFeeLedger& ledger,
                                  std::string& error);
/** Restore existing signed fee liabilities for unpruned client recoveries.
 * Stages ledger changes only; callers persist them with their atomic transition.
 * A null session checks all retained recoveries before new authorization;
 * final observation paths supply their session to avoid wallet-wide rescans.
 * This never grants new authority or raises the user's saved fee limits. */
bool RestoreClientRecoveryFeeReservations(WalletBatch& batch,
                                          ClientFeeLedger& ledger,
                                          int64_t now,
                                          bool& changed,
                                          std::string& error,
                                          const PaymentSession* recovery_session = nullptr);
/** Stage release only while the caller holds active-chain proof at safety
 * depth that the original payment or an external spend defeated recovery. */
bool ReleaseDefeatedRecoveryFee(const PaymentSession& session, const ProviderAttempt& payment,
                               const AlternativeRecoveryRecord& recovery, ClientFeeLedger& ledger,
                               int64_t now, bool& changed, std::string& error);
bool DecodeUnsignedIntent(const std::vector<unsigned char>& bytes,
                          PaymentIntent& intent,
                          int64_t now,
                          CollaborativeSigningOrder order,
                          std::string& error);
bool LoadProviderFirstSignedTemplate(const ProviderAttempt& attempt, int64_t now,
                                    CMutableTransaction& transaction, uint256& authority, std::string& error);
bool LoadFeeReplacementHistory(WalletBatch& batch, const ProviderAttempt& attempt, int64_t now,
    PaymasterFeeReplacementHistory& history, std::vector<uint256>& txids, std::string& error);
/** False with no error means the proven winner belongs to this payment and
 * must be booked as such, even when its local wallet copy is still missing. */
bool IsExternalPaymasterConflict(const PaymasterInputConflictProof& proof,
    const std::vector<uint256>& family, std::string& error);
/** Finish an authenticated family at safety depth. An external conflict
 * has no winning payment and its pool sources are settled by the proof. */
bool RetireProviderReplacementFamily(const ProviderAttempt& attempt,
    const PaymasterFeeReplacementHistory& history, const std::vector<uint256>& variants,
    const uint256& winning_payment, DGBSatoshis charged_fee, int64_t now,
    std::vector<ProviderPoolEntry>& pool, ProviderBudgetLedger& budget, std::string& error);
/** Stage final accounting for a confirmed replacement family. The caller
 * holds the active-chain proof at safety depth through the tombstone commit. */
bool PrepareProviderReplacementSettlement(CWallet& wallet, WalletBatch& batch,
    const ProviderAttempt& attempt, int64_t now, std::vector<ProviderPoolEntry>& pool,
    ProviderBudgetLedger& budget, std::string& error);

} // namespace wallet::paymaster_store::internal

#endif // DIGIBYTE_WALLET_PAYMASTERSTORE_INTERNAL_H
