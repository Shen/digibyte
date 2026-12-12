// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Atomic wallet persistence API for all security-relevant Paymaster state. */

#ifndef DIGIBYTE_WALLET_PAYMASTERSTORE_H
#define DIGIBYTE_WALLET_PAYMASTERSTORE_H

#include <paymaster/protocol.h>
#include <paymaster/recovery.h>
#include <paymaster/reputation.h>
#include <paymaster/reservation.h>
#include <paymaster/sponsorship.h>
#include <primitives/transaction.h>
#include <wallet/db.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace DigiDollar::Paymaster {
class ExactFinalTransactionProof;
struct ProviderFirstSignatureRequest;
struct ProviderFirstSignatureResponse;
struct PaymasterFeeReplacementApproval;
struct PaymasterFeeReplacementResponse;
}

namespace wallet {

class CWallet;
class PaymasterInputConflictProof;
struct ExactFinalTransactionPreflight;
enum class PaymasterScan;
namespace test { class PaymasterLegacyFixtureAccess; }

/** Paymaster reservations are hard safety locks. Unlike ordinary lockunspent
 * hints they may not be bypassed by preset coin-control inputs.
 */
bool IsPaymasterInputReserved(const CWallet& wallet, const COutPoint& outpoint);

class WalletBatch;

/** One read-only coin/balance scan under cs_wallet. Lazily opens one database
 * batch and validates/indexes the provider pool once. Do not retain this view
 * across wallet mutations or release cs_wallet while using it. Point reservation
 * reads remain fail-closed; financial records are not cached between scans.
 * Historical candidate lookup is commit-aware and revalidates live sources.
 * A null wallet is
 * supported by the standalone DigiDollar test wallet. */
class PaymasterInputReservations
{
public:
    explicit PaymasterInputReservations(const CWallet* wallet);
    ~PaymasterInputReservations();
    /** FOUND means protected, NOT_FOUND means unreserved; other statuses keep
     * availability unknown. IsReserved retains the conservative selection API. */
    DatabaseReadStatus GetReservationStatus(const COutPoint& outpoint);
    /** Only the input-reservation record, without provider-pool protection.
     * Internal pool maintenance may spend protected pool inputs, never an
     * input that a payment or provider reservation still binds. */
    DatabaseReadStatus GetInputReservationStatus(const COutPoint& outpoint);
    bool IsReserved(const COutPoint& outpoint);
    /** Veto generic resubmission even if a peer delivered the payment before
     * the wallet recorded a final. Never grants authority to relay a payment. */
    bool RequiresPaymasterResubmission(const CTransaction& tx);
    DatabaseReadStatus GetProtectedPoolInputs(const CWallet& wallet, std::set<COutPoint>& inputs);

private:
    const CWallet* m_wallet;
    std::unique_ptr<WalletBatch> m_batch;
    bool m_pool_loaded{false};
    DatabaseReadStatus m_pool_status{DatabaseReadStatus::NOT_FOUND};
    std::set<COutPoint> m_pool_inputs;
};


/** Snapshot every live provider-pool input for one coin-selection pass. A
 * non-success status must make the caller fail closed instead of treating an
 * unreadable safety record as an empty pool. */
DatabaseReadStatus GetPaymasterProviderPoolInputs(
    const CWallet& wallet, std::set<COutPoint>& inputs);

/** Bind one provider-side alternative-recovery record to exactly one local
 * budget reservation. Current-policy mode is the first USER_SIGNED firewall;
 * historical mode is reserved for exact durable retries after that boundary. */
bool ValidateProviderAlternativeRecoveryBudgetAuthorization(
    const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
    const DigiDollar::Paymaster::ProviderSafetyPolicy* policy,
    const DigiDollar::Paymaster::ProviderBudgetLedger& ledger,
    DigiDollar::Paymaster::BudgetReservationState expected_state,
    bool allow_historical_policy,
    std::string& error);

enum class CreatePaymasterSessionResult {
    CREATED,
    JOINED,
    FINAL_TOMBSTONE,
    CONFLICT,
    DATABASE_ERROR,
};

/** A peer may be rejected only after absence, expiry or a request conflict was
 * established independently of unreadable or inconsistent local authority. */
enum class ProviderCapacityProofStatus {
    FOUND,
    NOT_FOUND,
    REQUEST_MISMATCH,
    EXPIRED,
    READ_ERROR,
};

/** Read-only, transient views; these are never serialized to the wallet DB. */
struct PaymasterTransactionObservation {
    uint256 txid;
    bool details_available{false};
    bool observation_available{false};
    int confirmations{0};
    bool in_mempool{false};
    uint256 block_hash;
    int block_height{-1};
    std::optional<uint32_t> recipient_vout;
    CScript recipient_script;
    /** Verified amount for the single output, or total for a verified batch with no single vout. */
    DigiDollar::Paymaster::DDCents recipient_amount;
    std::optional<DigiDollar::Paymaster::DGBSatoshis> replacement_network_fee;
};

/** The one outcome every frontend shows for a client session. */
enum class ClientPaymentOutcome { UNKNOWN, PENDING, PAID, RECOVERED, CANCELED, ATTENTION };
std::string_view ClientPaymentOutcomeName(ClientPaymentOutcome outcome);

struct PaymasterSessionObservation {
    uint256 tip_hash;
    int tip_height{-1};
    PaymasterTransactionObservation payment;
    PaymasterTransactionObservation recovery;

    bool PaymentConfirmed(DigiDollar::Paymaster::SessionState state) const;
    std::string_view Status(DigiDollar::Paymaster::SessionState state) const;
    /** A stored FAILED or CONFLICTED state needs ATTENTION. CANCELED_SAFE is
     * RECOVERED only with a confirmed recovery transaction, else CANCELED.
     * Otherwise an unobserved chain is UNKNOWN; PAID needs a session that
     * settled on its final (MEMPOOL or CONFIRMED), a known final txid and a
     * validated recipient output at positive local depth. A terminal flag or
     * a provider result alone is never payment. */
    ClientPaymentOutcome Outcome(DigiDollar::Paymaster::SessionState state, bool observed) const;
};

enum class ClientAuthorizationState { NONE, ACCEPTED_UNSIGNED, CLOSED_UNSIGNED, SIGNED, FINAL };
enum class ClientProviderFirstStep { UNAVAILABLE, AWAIT_RESPONSE, UNLOCK_TO_PUBLISH, PUBLISH };

struct ClientFeeReplacementReview {
    uint256 predecessor_txid;
    DigiDollar::Paymaster::DGBSatoshis predecessor_fee;
    DigiDollar::Paymaster::DGBSatoshis maximum_fee;
    std::optional<DigiDollar::Paymaster::DGBSatoshis> approved_fee;
    std::optional<int64_t> approval_expires_at;
    bool renewal_required{false};
    std::optional<uint256> ready_to_publish;
};

class PaymasterStore
{
public:
    explicit PaymasterStore(CWallet& wallet) : m_wallet{wallet} {}

    CreatePaymasterSessionResult CreateOrJoinSession(
        const std::string& request_id,
        const uint256& canonical_request_hash,
        DigiDollar::Paymaster::FeeMode requested_mode,
        int64_t now,
        DigiDollar::Paymaster::PaymentSession& session,
        std::string& error,
        const DigiDollar::Paymaster::ClientPaymentOrder* order = nullptr);

    DatabaseReadStatus GetClientPaymentOrderWithStatus(
        const std::string& request_id,
        DigiDollar::Paymaster::ClientPaymentOrder& order) const;

    /** Bind the wallet-local amount semantics before any USER_DD input is
     * reserved. Exact retries are idempotent; any material change fails
     * closed under the existing request id. */
    bool BindClientPaymentOrder(
        const std::string& request_id,
        DigiDollar::Paymaster::DDCents requested_amount,
        bool subtract_paymaster_fee_from_amount,
        bool send_all_spendable_dd,
        std::string& error);

    /** Only NOT_FOUND permits starting another payment. Read failures must
     * remain distinguishable when deciding whether an AUTO request is new. */
    DatabaseReadStatus GetSessionByRequestIdWithStatus(
        const std::string& request_id,
        DigiDollar::Paymaster::PaymentSession& session) const;
    bool GetSessionByRequestId(const std::string& request_id,
                               DigiDollar::Paymaster::PaymentSession& session) const;
    /** Verify a compacted client closure against its canonical tombstone. */
    bool IsPrunedClientSession(const DigiDollar::Paymaster::PaymentSession& session,
                               std::string& error) const;
    /** Preserve missing/index/read/version failures for RPC status inspection. */
    DatabaseReadStatus GetSessionBySessionIdWithStatus(
        const uint256& session_id,
        DigiDollar::Paymaster::PaymentSession& session) const;
    bool GetSessionBySessionId(const uint256& session_id,
                               DigiDollar::Paymaster::PaymentSession& session) const;
    /** Snapshot client-side sessions for periodic inbox maintenance. Provider
     * records are deliberately excluded so remote conflict evidence is never
     * interpreted using local provider authority. */
    bool ListClientSessions(
        std::vector<DigiDollar::Paymaster::PaymentSession>& sessions,
        std::string& error) const;
    bool ListClientSessionsPage(const std::string& after, size_t maximum_rows,
        std::vector<DigiDollar::Paymaster::PaymentSession>& sessions,
        std::string& next, std::string& error) const;
    /** Report whether a client session still owns any live USER_DD
     * reservation. This is a read-only inbox/status aid; mutation RPCs remain
     * the sole authority for deciding whether an input can be released. */
    bool ClientSessionHasLiveReservations(
        const DigiDollar::Paymaster::PaymentSession& session,
        bool& has_live_reservations,
        std::string& error, bool summary_only = false) const;

    /** Read-only safety check for unsigned actions; execution repeats it under
     * the same wallet lock as the release. Unknown authority fails closed. */
    bool ValidateUnsignedClientSession(
        const DigiDollar::Paymaster::PaymentSession& session, std::string& error) const;

    /** Classify current authority, preserving accepted unsigned history without
     * treating it as a live signing request. Closed work must prove the whole
     * session unsigned; corruption and unknown independent authority fail. */
    /** Point-read summary check only; never sufficient for unsigned release. */
    bool CheckClientSessionSummaryEvidence(const DigiDollar::Paymaster::PaymentSession& session,
                                           std::string& error) const;
    /** Latest explicit wallet restore that recorded client sessions, or 0.
     * Sessions open before it cannot prove from local records that they
     * stayed unsigned. Read failures and unknown versions fail. */
    bool GetClientRestoredAt(int64_t& restored_at, std::string& error) const;
    /** A restored wallet can omit later authorization for a session that was
     * still open in its backup. Earlier terminal records establish closure. */
    bool CheckClientRestoreUncertainty(const DigiDollar::Paymaster::PaymentSession& session,
                                       bool& uncertain, std::string& error) const;
    bool GetClientAuthorizationState(
        const DigiDollar::Paymaster::PaymentSession& session,
        const DigiDollar::Paymaster::ProviderAttempt& attempt, int64_t now,
        ClientAuthorizationState& state, std::string& error) const;

    /** Validate durable artifacts and read the current wallet chain snapshot.
     * Does not reconcile, reserve, sign, broadcast, or contact providers. */
    bool GetSessionObservation(
        const DigiDollar::Paymaster::PaymentSession& session,
        PaymasterSessionObservation& observation,
        std::string& error) const;

    /** Repair display history only for an authenticated exact recipient payment
     * accepted by this wallet. Stored signatures/final bytes alone do not
     * establish a send. Does not sign, broadcast or change payment authority. */
    bool ReconcileClientPaymentHistory(const std::string& request_id, std::string& error);

    bool TransitionSession(const std::string& request_id,
                           DigiDollar::Paymaster::SessionState state,
                           DigiDollar::Paymaster::PendingPhase phase,
                           const uint256& final_txid,
                           int64_t now,
                           std::string& error);

    /** Persist an unsigned intent and reserve its USER_DD inputs before an
     * encrypted wallet is unlocked. */
    bool PreparePaymentIntent(
        const std::string& request_id,
        DigiDollar::Paymaster::ProviderAttempt attempt,
        int64_t now,
        std::string& error);
    /** Persist the canonical capacity request before it is disclosed. No
     * signed payment intent, DD outpoint proof or restricted capability may be
     * attached at this stage. */
    bool PrepareCapacityRequest(
        const std::string& request_id,
        const uint256& attempt_id,
        const std::vector<unsigned char>& capacity_request,
        int64_t now,
        std::string& error);
    /** Atomically bind one fully validated capacity snapshot to this client
     * attempt and to its exact operational-resource commitment. */
    bool CommitValidatedCapacitySnapshot(
        const std::string& request_id,
        const uint256& attempt_id,
        DigiDollar::Paymaster::ValidatedCapacitySnapshot snapshot,
        int64_t now,
        std::string& error);
    /** Persist the first canonical identity-signed Capacity claim for this
     * exact client attempt before chainstate validation. The candidate is an
     * evidence-only replay barrier and never authorizes use of its resources.
     * An exact retry is idempotent. A different overlapping signed claim is
     * converted to durable two-phase equivocation evidence and sets
     * equivocation=true. */
    bool StageCapacityProofClaimCandidate(
        const uint256& attempt_id,
        const std::vector<unsigned char>& capacity_proof,
        int64_t observed_at,
        bool& equivocation,
        std::string& error);
    /** Verify and durably retain two provider-signed capacity proofs for the
     * same client-side request binding, then permanently block that provider
     * locally. Invalid, unsigned, or differently bound artifacts cannot
     * create a block. */
    bool RecordCapacityEquivocation(
        const uint256& attempt_id,
        const std::vector<unsigned char>& conflicting_capacity_proof,
        int64_t observed_at,
        std::string& error);
    /** Record two conflicting proofs observed before the first normal client
     * snapshot can be committed. Both artifacts are independently verified
     * against the exact persisted capacity request and provider identity. */
    bool RecordPendingCapacityEquivocation(
        const uint256& attempt_id,
        const std::vector<unsigned char>& first_capacity_proof,
        const std::vector<unsigned char>& conflicting_capacity_proof,
        int64_t observed_at,
        std::string& error);
    /** Capacity evidence for the mandatory handshake of an alternative
     * recovery provider. This has the same signature-only evidence boundary
     * as RecordCapacityEquivocation and never trusts peer-supplied state. */
    bool RecordAlternativeRecoveryCapacityEquivocation(
        const uint256& recovery_id,
        const std::vector<unsigned char>& conflicting_capacity_proof,
        int64_t observed_at,
        std::string& error);
    /** Record two conflicting proofs observed before the first recovery
     * snapshot can be committed. Both artifacts are independently verified
     * against the already persisted, non-payment-revealing capacity request. */
    bool RecordPendingAlternativeRecoveryCapacityEquivocation(
        const uint256& recovery_id,
        const std::vector<unsigned char>& first_capacity_proof,
        const std::vector<unsigned char>& conflicting_capacity_proof,
        int64_t observed_at,
        std::string& error);
    /** Recovery equivalent of StageCapacityProofClaimCandidate. The first
     * signed claim remains distinct from capacity_snapshot and every recovery
     * authorization field. */
    bool StageAlternativeRecoveryCapacityProofClaimCandidate(
        const uint256& recovery_id,
        const std::vector<unsigned char>& capacity_proof,
        int64_t observed_at,
        bool& equivocation,
        std::string& error);
    /** Reload the exact provider-side capacity proof previously committed for
     * this canonical request. This is the only authority an alternative
     * recovery request may use to bind the already reserved pool slot. */
    bool GetProviderCapacityProof(
        const DigiDollar::Paymaster::PaymasterCapacityRequest& request,
        int64_t now,
        DigiDollar::Paymaster::PaymasterCapacityProof& proof,
        std::string& error) const;
    ProviderCapacityProofStatus GetProviderCapacityProofWithStatus(
        const DigiDollar::Paymaster::PaymasterCapacityRequest& request,
        int64_t now,
        DigiDollar::Paymaster::PaymasterCapacityProof& proof,
        std::string& error) const;
    /** Attach the exact signed request to an already reserved intent without
     * changing its provider, nonce, inputs, outputs, or policy binding. */
    bool FinalizePaymentIntent(
        const std::string& request_id,
        const uint256& attempt_id,
        const std::vector<unsigned char>& quote_request,
        int64_t now,
        std::string& error);
    /** Close the latest unsigned client attempt while retaining the exact
     * USER_DD reservations for a sequential provider fallback. This is
     * forbidden once a user PSBT or any final transaction may exist. */
    bool AbandonClientAttemptForFallback(
        const std::string& request_id,
        const uint256& attempt_id,
        int64_t now,
        std::string& error);
    /** Atomically terminate a client session for which no transaction
     * signature or final transaction can exist. Every USER_DD reservation and
     * still-reserved client fee is released. Exact retries are idempotent;
     * any durable authorization evidence makes the operation fail closed. */
    bool AbandonUnsignedClientSession(
        const std::string& request_id,
        int64_t now,
        std::string& error);
    /** Pure preflight for a quote that continues one exact durable Capacity
     * admission. canonical_netgroup is transient NetGroupManager output and
     * is wallet-HMACed without being persisted. The authoritative quote hash
     * binding, admission promotion, budget reservation and pool rebind occur
     * together in CommitProviderQuote. */
    bool CheckProviderQuoteAdmission(
        const DigiDollar::Paymaster::PaymasterQuoteRequest& request,
        const uint256& request_hash,
        const std::vector<unsigned char>& canonical_netgroup,
        bool requires_carrier,
        DigiDollar::Paymaster::DGBSatoshis proposed_network_fee,
        int64_t now,
        uint256& netgroup_bucket,
        std::string& error) const;
    /** Pure equivalent for an alternative-recovery quote. It consumes no
     * durable budget authority and exists only to reject stale, mismatched or
     * economically inadmissible work before key derivation and signing. */
    bool CheckProviderRecoveryAdmission(
        const DigiDollar::Paymaster::AlternativeRecoveryRequest& request,
        const uint256& request_hash,
        const std::vector<unsigned char>& canonical_netgroup,
        bool requires_carrier,
        DigiDollar::Paymaster::DGBSatoshis proposed_network_fee,
        int64_t now,
        uint256& netgroup_bucket,
        std::string& error) const;
    /** Atomically create the provider-side session, persist its signed quote,
     * indexes and bind every operational pool input to the commit key. */
    bool CommitProviderQuote(
        DigiDollar::Paymaster::ProviderAttempt attempt,
        const uint256& expected_genesis,
        int64_t now,
        std::string& error);
    bool CommitProviderQuote(
        DigiDollar::Paymaster::ProviderAttempt attempt,
        std::optional<DigiDollar::Paymaster::SponsorshipAuthorizationRecord> sponsorship,
        const uint256& expected_genesis,
        int64_t now,
        std::string& error);
    bool CommitProviderQuote(
        DigiDollar::Paymaster::ProviderAttempt attempt,
        const DigiDollar::Paymaster::MerchantVoucher& voucher,
        const uint256& expected_genesis,
        int64_t now,
        std::string& error);
    bool UpdateAttempt(const std::string& request_id,
                       const DigiDollar::Paymaster::ProviderAttempt& update,
                       std::string& error);
    /** Persist a newly created client signature and its private disposition in one transaction. */
    bool StoreLocalClientSignature(const std::string& request_id,
        const DigiDollar::Paymaster::ProviderAttempt& attempt, std::string& error);
    /** Record possible external exposure before giving the exact signature to transport or RPC. */
    bool MarkClientSignatureExposed(const std::string& request_id,
        const DigiDollar::Paymaster::ProviderAttempt& attempt, std::string& error);
    /** Project only an already exposed artifact from a current, coherent wallet snapshot. */
    std::optional<std::vector<unsigned char>> GetExposedClientSignature(
        const std::string& request_id, const DigiDollar::Paymaster::ProviderAttempt& attempt) const;
    bool CanAbandonLocalClientSignature(const std::string& request_id) const;
    /** Persist the user's explicit approval of the exact client manifest.
     * Only a client-side QUOTED attempt can acquire this immutable binding.
     * Exact retries are read-only and conflicting commitments fail closed. */
    bool AcceptClientAuthorization(const std::string& request_id,
                                   const uint256& attempt_id,
                                   const uint256& manifest_id,
                                   int64_t now,
                                   std::string& error);
    bool AcceptClientAuthorization(const std::string& request_id,
                                   const uint256& attempt_id,
                                   const uint256& manifest_id,
                                   int64_t now,
                                   const DigiDollar::Paymaster::ProviderFirstSignatureRequest* approval,
                                   std::string& error);
    bool StoreClientProviderFirstResponse(
        const uint256& attempt_id, const DigiDollar::Paymaster::ProviderFirstSignatureResponse& response,
        int64_t now, std::string& error);
    ClientProviderFirstStep GetClientProviderFirstStep(const DigiDollar::Paymaster::PaymentSession& session,
        const DigiDollar::Paymaster::ProviderAttempt& attempt, int64_t now) const;
    /** Sign under the cancellation lock and commit the exact final before its
     * transaction ID can be handed to the node's durable execution path. */
    bool CommitClientProviderFirstPayment(const std::string& request_id, const uint256& manifest_id,
        uint256& txid, std::string& error);
    bool GetAttempt(const uint256& attempt_id,
                    DigiDollar::Paymaster::ProviderAttempt& attempt) const;
    bool GetAttemptByTemplateCommitment(
        const uint256& template_commitment,
        DigiDollar::Paymaster::ProviderAttempt& attempt) const;
    bool GetAttemptByUnsignedTxid(
        const uint256& unsigned_txid,
        DigiDollar::Paymaster::ProviderAttempt& attempt) const;

    /** Re-read the wallet-local safety policy and ledger and require the
     * attempt's provider manifest to bind exactly one reservation in the
     * requested state. This is the last database-backed firewall before a
     * provider signature, exact retry, recovery, or broadcast. */
    bool ValidateProviderBudgetAuthorization(
        const DigiDollar::Paymaster::ProviderAttempt& attempt,
        DigiDollar::Paymaster::BudgetReservationState expected_state,
        bool allow_historical_policy,
        std::string& error) const;

    /** Last read-only database firewall before creating a normal provider
     * input signature. The exact durable USER authorization, Capacity
     * admission/proof, pool reservation and budget reservation are reloaded
     * under one wallet lock. On success the returned Capacity artifacts are
     * canonical wallet records. Validate them against current chainstate at
     * the timely durable receipt's accepted_at for an exact retry; now still
     * bounds new signing by retry_until. Repeat this local firewall under the
     * final signing lock after chain/index waits. */
    bool ValidateProviderPreSignatureAuthorization(
        const DigiDollar::Paymaster::ProviderAttempt& attempt,
        const uint256& expected_genesis,
        int64_t now,
        DigiDollar::Paymaster::PaymasterCapacityRequest& capacity_request,
        DigiDollar::Paymaster::PaymasterCapacityProof& capacity_proof,
        std::string& error) const;

    /** Return the durable response for this exact approval. On a miss, an
     * optional candidate can be committed after the caller has checked the
     * live chain and run the role-limited signer. The store rechecks the
     * exact quote, approval, capacity and budget before publishing any bytes. */
    bool CommitProviderFirstSignature(
        const DigiDollar::Paymaster::ProviderFirstSignatureRequest& approval,
        const DigiDollar::Paymaster::ProviderFirstSignatureResponse* candidate,
        const uint256& expected_genesis, int64_t now,
        std::vector<unsigned char>& durable_response, std::string& error);

    bool SignProviderFeeReplacement(const DigiDollar::Paymaster::PaymasterFeeReplacementApproval& approval,
                                    int64_t now, DigiDollar::Paymaster::PaymasterFeeReplacementResponse& durable_response,
                                    std::string& error);
    bool GetClientFeeReplacementReview(const uint256& session_id, int64_t now,
        ClientFeeReplacementReview& review, std::string& error) const;
    /** A durable replacement approval excludes a competing self-recovery,
     * even if its predecessor is no longer available for a fee review. */
    bool ClientHasFeeReplacement(const uint256& commit_key, bool& authorized, std::string& error) const;

    /** Prepare exact terms first. Ownership proofs require explicit approval
     * of the returned commitment and are retained before being exposed.
     * Preview supplies renewal_of for an expired approval. Echo both on retry. */
    bool PrepareClientFeeReplacement(const uint256& session_id, DigiDollar::Paymaster::DGBSatoshis fee,
        const uint256& accepted_commitment, int64_t now, uint256& renewal_of,
        DigiDollar::Paymaster::PaymasterFeeReplacementApproval& result, std::string& error);
    bool FinalizeClientFeeReplacement(const uint256& session_id,
        const DigiDollar::Paymaster::PaymasterFeeReplacementResponse& response, int64_t now,
        uint256& txid, std::string& error);
    /** Publish only the latest exact, already checkpointed replacement. */
    bool PublishClientFeeReplacement(const uint256& session_id, const uint256& txid, int64_t now,
        bool& already_confirmed, bool& relay_submitted, std::string& error);

    /** Atomically close a provider-side quote and release only its bound pool
     * and budget after proving no provider payment signature exists. Received
     * USER-only signatures may be retained; client-side authority is rejected. */
    bool CancelProviderQuote(const uint256& attempt_id,
                             int64_t now,
                             DigiDollar::Paymaster::ProviderAttempt& attempt,
                             std::string& error);
    /** Close an expired provider attempt only after proving that no provider
     * payment signature exists. Received USER signatures remain evidence, not
     * an obligation to keep provider liquidity reserved beyond its deadline. */
    bool CloseExpiredProviderAttempt(const uint256& attempt_id, int64_t now,
        DigiDollar::Paymaster::ProviderAttempt& attempt, std::string& error);
    /** Atomically expire provider quotes before any provider signature and
     * client quotes before any user authority. Provider quotes release pool and
     * budget; client quotes release fee and USER_DD reservations atomically.
     * Any possible provider signature or client authority wins over timeout. */
    bool ExpireProviderQuotes(int64_t now,
                              size_t& expired_quotes,
                              std::string& error);

    /** Atomically release provider-pool slots held only by an expired signed
     * PMCAPREQ response. Responses and semantic indexes remain replay barriers
     * through the bounded evidence horizon and are compacted afterwards. A
     * quote/authorization/signature/final binding always wins and leaves the
     * slots untouched. */
    bool ExpireProviderCapacityReservations(int64_t now,
                                            size_t& expired_reservations,
                                            std::string& error);

    /** Compact expired client-side capacity snapshots and their matching
     * slot/outpoint indexes after the replay/evidence horizon. Attempts and
     * recovery records retain their exact embedded authorization artifacts;
     * separately persisted equivocation evidence is never removed here. */
    bool CompactClientCapacitySnapshots(int64_t now,
                                        size_t& compacted_snapshots,
                                        std::string& error);

    /** Verify and durably retain two provider-signed quote responses for the
     * same client-side semantic binding, then permanently block that provider
     * locally. Invalid or differently bound artifacts cannot create a block. */
    bool RecordQuoteEquivocation(
        const uint256& attempt_id,
        const std::vector<unsigned char>& conflicting_signed_quote,
        int64_t now,
        std::string& error);
    /** Record two conflicting provider-signed responses received before either
     * quote can become the attempt's durable accepted quote. */
    bool RecordPendingQuoteEquivocation(
        const uint256& attempt_id,
        const std::vector<unsigned char>& first_signed_quote,
        const std::vector<unsigned char>& conflicting_signed_quote,
        int64_t observed_at,
        std::string& error);
    /** Persist the first canonical identity-signed quote claim for this exact
     * client attempt without treating it as a validated quote. Exact retries
     * are idempotent; a different overlapping claim produces durable
     * two-phase evidence and sets equivocation=true. */
    bool StageQuoteResponseClaimCandidate(
        const uint256& attempt_id,
        const std::vector<unsigned char>& signed_quote,
        int64_t observed_at,
        bool& equivocation,
        std::string& error);

    /** Atomically reject a submit whose unsigned template can no longer be
     * mined, release its still-unused provider pool entries, and persist the
     * signed terminal result. This is deliberately separate from quote
     * cancellation: a user authorization may already exist, but no provider
     * signature or durable final commit may exist. */
    bool RejectUnavailableProviderSubmit(
        const uint256& attempt_id,
        const DigiDollar::Paymaster::PaymasterResult& result,
        const uint256& expected_genesis,
        DigiDollar::Paymaster::ProviderAttempt& attempt,
        std::string& error);

    bool AcceptUserAuthorization(
        const std::string& request_id,
        const uint256& attempt_id,
        const uint256& canonical_psbt_hash,
        int64_t now,
        std::string& error);
    bool GetUserAuthorization(
        const uint256& commit_key,
        DigiDollar::Paymaster::UserAuthorizationRecord& authorization) const;

    bool ReserveSponsorshipAuthorization(
        const DigiDollar::Paymaster::SponsorshipAuthorizationRecord& authorization,
        std::string& error);
    bool GetSponsorshipAuthorization(
        const uint256& capability_hash,
        DigiDollar::Paymaster::SponsorshipAuthorizationRecord& authorization) const;

    bool CommitProviderFinalTransaction(
        const std::string& request_id,
        const uint256& attempt_id,
        const DigiDollar::Paymaster::ProviderCommitRecord& commit,
        const DigiDollar::Paymaster::PaymasterResult& result,
        const uint256& expected_genesis,
        std::string& error);
    bool CommitProviderFinalTransaction(
        const std::string& request_id,
        const uint256& attempt_id,
        const DigiDollar::Paymaster::ProviderCommitRecord& commit,
        const std::optional<uint256>& sponsorship_capability_hash,
        const DigiDollar::Paymaster::PaymasterResult& result,
        const uint256& expected_genesis,
        std::string& error);
    bool GetProviderCommit(
        const uint256& commit_key,
        DigiDollar::Paymaster::ProviderCommitRecord& commit) const;
    bool ListProviderCommits(
        std::vector<DigiDollar::Paymaster::ProviderCommitRecord>& commits) const;
    bool ListProviderCommits(std::vector<DigiDollar::Paymaster::ProviderCommitRecord>& commits,
        bool bounded) const;
    bool ListProviderCommits(std::vector<DigiDollar::Paymaster::ProviderCommitRecord>& commits,
        bool bounded, bool relay_scan, bool& wrapped) const;
    /** Idempotently reconstruct wallet-owned pool successors for durable
     * provider commits created by older builds before successor persistence
     * was atomic. */
    bool ReconcileProviderPoolSuccessors(size_t& recovered, std::string& error);
    bool ReconcileProviderPoolSuccessors(size_t& recovered, std::string& error, bool bounded);
    bool ReconcileProviderRecoveryPoolSuccessors(size_t& recovered, std::string& error, bool bounded);
    /** List provider-side attempts whose complete provider signature and
     * private signed-result envelope are durable but whose atomic commit was
     * interrupted. Malformed individual entries are skipped fail-closed so
     * they cannot block recovery of independent valid attempts. */
    bool ListProviderSignedAttemptsWithoutCommit(
        std::vector<DigiDollar::Paymaster::ProviderAttempt>& attempts) const;
    bool ListProviderSignedAttemptsWithoutCommit(
        std::vector<DigiDollar::Paymaster::ProviderAttempt>& attempts, bool bounded) const;
    bool ListProviderSignedAttemptsWithoutCommit(
        std::vector<DigiDollar::Paymaster::ProviderAttempt>& attempts, bool bounded, bool relay_scan, bool& wrapped) const;
    /** Bounded page with the caller's own disposable cursor, so independent
     * background passes never advance each other's continuation. */
    bool ListProviderSignedAttemptsWithoutCommit(
        std::vector<DigiDollar::Paymaster::ProviderAttempt>& attempts, PaymasterScan scan, bool& wrapped) const;

    /** Persist a provider result monotonically. Once a final transaction is
     * durable, every later result must retain its exact TXID, witness and raw
     * transaction. */
    bool StoreProviderResult(const DigiDollar::Paymaster::PaymasterResult& result,
                             const uint256& expected_genesis,
                             std::string& error);
    /** Validate a client result against its durable attempt/session and commit
     * the result plus newly learned final artifacts as one database unit. */
    bool StoreClientResult(const DigiDollar::Paymaster::PaymasterResult& result,
                           const uint256& expected_genesis,
                           const uint256& attempt_id,
                           int64_t now,
                           std::string& error);
    enum class ClientResultDisposition { STORED, REMOTE_CONFLICT, LOCAL_FAILURE };
    ClientResultDisposition StoreClientResultWithDisposition(
        const DigiDollar::Paymaster::PaymasterResult& result, const uint256& expected_genesis,
        const uint256& attempt_id, int64_t now, std::string& error);
private:
    bool StoreClientResultInternal(const DigiDollar::Paymaster::PaymasterResult& result,
        const uint256& expected_genesis, const uint256& attempt_id, int64_t now,
        std::string& error, ClientResultDisposition& disposition);

public:
    /** Atomically retain recovery authority when an untrusted final result
     * fails validation before it can be stored. The attempt, session,
     * user-input reservations and durable wallet flag advance together.
     * Network-observed and terminal safe states are never regressed. */
    bool MarkClientFinalValidationFailureRecoverable(
        const std::string& request_id,
        const uint256& attempt_id,
        int64_t now,
        std::string& error);
    /** Atomically record that the exact durable final transaction failed the
     * last authorization/preflight/broadcast firewall. The exact final result,
     * transaction bytes, user-input reservations and fee accounting are kept
     * intact so chain reconciliation or explicit recovery remains possible.
     * Already confirmed payments and safely confirmed cancellations are
     * immutable and make this operation an idempotent no-op. */
    bool RecordClientFinalConflict(const std::string& request_id,
                                   const uint256& attempt_id,
                                   const uint256& expected_txid,
                                   const uint256& expected_wtxid,
                                   int64_t now,
                                   std::string& error);
    /** Observe an exact deeply confirmed payment or alternative recovery.
     * Creates no signature, remote result or broadcast authority. */
    bool CompleteClientConfirmedFinal(const std::string& request_id,
                                      int64_t now, bool& completed, std::string& error);
    /** Complete a client payment from its exact locally confirmed transaction
     * after the provider replay-retention depth. No result signature is invented
     * and no broadcast authority is created. A shallower active-chain match
     * can repair DD display history but cannot settle the payment. */
    bool CompleteClientConfirmedPayment(const std::string& request_id,
                                        const uint256& attempt_id,
                                        int64_t now,
                                        bool& completed,
                                        std::string& error);
    bool GetProviderResult(const uint256& commit_key,
                           DigiDollar::Paymaster::PaymasterResult& result) const;
    /** Preserve unreadable/unsupported state; result is usable only on FOUND. */
    DatabaseReadStatus GetProviderResultWithStatus(
        const uint256& commit_key,
        DigiDollar::Paymaster::PaymasterResult& result) const;

    bool GetSelfRecovery(
        const std::string& request_id,
        DigiDollar::Paymaster::SelfRecoveryRecord& recovery) const;

    /** Persist the recovery provider/capacity choice before any DD outpoint or
     * return script is disclosed. Existing USER_DD reservations must belong
     * to the ambiguous original session and remain authorization-risk locked. */
    bool PrepareAlternativeRecovery(
        const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
        std::string& error);
    bool UpdateAlternativeRecovery(
        const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
        std::string& error);
    /** Atomically bind the exact recovery authorization and reserve its
     * client fee before any USER signing operation is invoked. Exact retries
     * are idempotent; a different commitment or exhausted fee budget fails
     * without changing the recovery record. */
    bool AcceptAlternativeRecoveryAuthorization(
        const std::string& request_id,
        const uint256& authorization_commitment,
        int64_t now,
        std::string& error);
    bool GetAlternativeRecovery(
        const std::string& request_id,
        DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery) const;
    /** Only a missing request index means NOT_FOUND; a missing indexed record
     * is READ_ERROR. Recovery is usable only on FOUND. */
    DatabaseReadStatus GetAlternativeRecoveryWithStatus(
        const std::string& request_id,
        DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery) const;
    bool GetAlternativeRecoveryById(
        const uint256& recovery_id,
        DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery) const;
    /** Distinguish a missing peer-named recovery from unreadable local state. */
    DatabaseReadStatus GetAlternativeRecoveryByIdWithStatus(
        const uint256& recovery_id,
        DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery) const;
    bool ListClientAlternativeRecoveries(
        std::vector<DigiDollar::Paymaster::AlternativeRecoveryRecord>& recoveries,
        std::string& error) const;
    /** Resolve and revalidate the exact provider-side alternative-recovery
     * authority behind a durable commit. This is the startup/retry fallback
     * when no ordinary ProviderAttempt template index exists. */
    bool GetProviderAlternativeRecoveryByCommit(
        const DigiDollar::Paymaster::ProviderCommitRecord& commit,
        DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
        std::string& error) const;

    /** Detect durable provider work, including exact unexpired capacity
     * continuations, that must remain drainable even when a safety limit or
     * the corresponding pool reservation prevents announcing new quotes. */
    bool HasProviderDrainWork(
        const DigiDollar::Paymaster::PaymasterId& provider_id,
        bool& has_work,
        std::string& error) const;

    /** Atomically expire recovery quotes that never received a user PSBT.
     * Provider pool/budget and client fee reservations are released in the
     * same database transaction. USER_SIGNED/final records are never freed. */
    bool ExpireAlternativeRecoveries(int64_t now,
                                     size_t& expired_recoveries,
                                     std::string& error);
    /** Apply the same expiry to the client recovery of one payment when its
     * unsigned deadline has passed, without waiting for the paged chain-tip
     * pass. It releases the recovery's own fee reservation and detaches the
     * record from the payment, so cancel_to_self can start a fresh recovery.
     * The original payment's inputs stay reserved. Signed phases, records not
     * yet due and payments without a recovery are left unchanged. */
    bool ExpireDueClientAlternativeRecovery(const std::string& request_id,
                                            int64_t now,
                                            bool& expired,
                                            std::string& error);
    /** Provider-only expiry of an exact recovery that has no provider payment
     * signature. Client USER_SIGNED recovery authority is never closed here. */
    bool CloseExpiredProviderRecovery(const uint256& recovery_id, int64_t now,
                                     std::string& error);

    /** Atomically bind the capacity-reserved provider pool and worst-case DGB
     * budget to an authenticated recovery response. */
    bool CommitProviderAlternativeRecoveryQuote(
        const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
        const uint256& netgroup_bucket,
        const uint256& expected_genesis,
        int64_t now,
        std::string& error);

    /** Last read-only database firewall before an alternative recovery
     * provider signs. This rejects any drift in the durable recovery record,
     * promoted Capacity admission, exact pool slots or reserved budget. */
    bool ValidateProviderAlternativeRecoveryPreSignatureAuthorization(
        const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
        const uint256& expected_genesis,
        int64_t now,
        std::string& error) const;

    /** Atomically persist the provider's fully signed recovery, consume its
     * safety budget and make the committed pool entries unavailable forever. */
    bool CommitProviderAlternativeRecoveryFinal(
        const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
        const DigiDollar::Paymaster::ProviderCommitRecord& commit,
        const DigiDollar::Paymaster::PaymasterResult& result,
        const uint256& expected_genesis,
        std::string& error);

    /** Commit a fully verified remote recovery and bind it to recovery_txid in
     * the original client session in one database transaction. */
    bool CommitClientAlternativeRecoveryFinal(
        const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
        const DigiDollar::Paymaster::SelfRecoveryRecord& final_recovery,
        std::string& error);
    /** Mark a durably committed alternative recovery as conflicted after its
     * last pre-broadcast firewall fails. Exact recovery bytes, the spent fee
     * reservation and every original USER_DD lock remain intact. A confirmed
     * payment or CANCELED_SAFE recovery is never overwritten. */
    bool RecordClientAlternativeRecoveryConflict(
        const std::string& request_id,
        const uint256& recovery_id,
        const uint256& expected_txid,
        const uint256& expected_wtxid,
        int64_t now,
        std::string& error);

    bool RecordProviderOutcome(const uint256& attempt_id,
                               DigiDollar::Paymaster::ReliabilityOutcome outcome,
                               int64_t observed_at,
                               std::optional<int64_t> successful_latency_ms,
                               std::string& error);
    bool GetProviderReliability(
        const DigiDollar::Paymaster::PaymasterId& provider_id,
        DigiDollar::Paymaster::PaymasterReliabilityRecord& record) const;
    /** Preserve missing history separately from unreadable aggregates or
     * permanent provider-block records. Blocks remain authoritative when the
     * aggregate history was explicitly cleared. */
    DatabaseReadStatus GetProviderReliabilityWithStatus(
        const DigiDollar::Paymaster::PaymasterId& provider_id,
        DigiDollar::Paymaster::PaymasterReliabilityRecord& record,
        std::string& error) const;
    bool ListProviderReliability(
        std::vector<DigiDollar::Paymaster::PaymasterReliabilityRecord>& records) const;
    bool ClearProviderReliability(
        const DigiDollar::Paymaster::PaymasterId& provider_id,
        std::string& error);
    /** Stage already verified, canonical signed conflict evidence in an
     * independent transaction. The Record*Equivocation entry points perform
     * the required cryptographic and semantic validation before calling this
     * persistence boundary. */
    bool StagePendingEquivocation(
        const DigiDollar::Paymaster::PaymasterEquivocationEvidence& evidence,
        std::string& error);
    /** Atomically promote one staged record to final evidence plus a
     * permanent local provider block. A failed promotion retains Pending. */
    bool PromotePendingEquivocation(
        const DigiDollar::Paymaster::PaymasterId& provider_id,
        std::string& error);
    /** Promote every valid staged record, including records recovered after
     * restart before any corresponding Manager message is available. */
    bool PromotePendingEquivocations(std::string& error);
    DatabaseReadStatus GetPendingEquivocation(
        const DigiDollar::Paymaster::PaymasterId& provider_id,
        DigiDollar::Paymaster::PaymasterEquivocationEvidence& evidence,
        std::string& error) const;
    bool GetEquivocationEvidence(
        const uint256& evidence_id,
        DigiDollar::Paymaster::PaymasterEquivocationEvidence& evidence) const;
    DatabaseReadStatus GetProviderBlock(
        const DigiDollar::Paymaster::PaymasterId& provider_id,
        DigiDollar::Paymaster::PaymasterProviderBlock& block,
        std::string& error) const;

    /** Return the one exact final that a client session is currently allowed
     * to retry. A committed cancel-to-self recovery takes precedence over the
     * original provider final because broadcasting both would create a local
     * double-spend race. */
    bool ListClientDurableFinalTransactions(
        std::vector<CTransactionRef>& transactions,
        std::string& error) const;
    bool ListClientDurableFinalTransactions(std::vector<CTransactionRef>& transactions,
        std::string& error, bool bounded) const;
    bool ListClientDurableFinalTransactions(std::vector<CTransactionRef>& transactions,
        std::string& error, bool bounded, bool relay_scan, bool& wrapped) const;

    /** Reconstruct and revalidate the exact current client authority for one
     * durable final immediately before a startup/retry broadcast. This checks
     * ordinary payment and alternative-recovery manifests, the accepted user
     * PSBT, capacity/control proofs, all final witnesses, and current
     * chainstate. Historical reconstruction requires the proof returned by
     * the canonical exact-final preflight, bound to this transaction and tip.
     * A separate mempool preflight remains mandatory immediately before
     * insertion or broadcast. */
    bool ValidateClientDurableFinalForBroadcast(
        const CTransaction& transaction,
        int64_t now,
        const DigiDollar::Paymaster::ExactFinalTransactionProof* final_proof,
        std::string& error) const;

    /** Reconcile every session bound to an exact wallet transaction
     * observation. The complete witness serialization is compared with the
     * durable authorized artifact before any state transition. Depth and
     * mempool arguments are notification hints; current wallet observations
     * under cs_wallet authorize transitions. The supplied depth only permits
     * safety-depth pruning when it reaches that threshold, so direct replay
     * callers can deliberately retain evidence by passing depth one. Confirmation
     * is reversible on reorg; unconfirmed disappearance returns the session
     * to its durable pending-network state. */
    bool ReconcileFinalTransaction(const CTransaction& transaction,
                                   int confirmation_depth,
                                   bool in_mempool,
                                   int64_t now,
                                   std::string& error);

    /** Deterministically re-evaluate all durable payment/recovery finals from
     * the current wallet view. Intended for startup and updated-tip hooks so
     * reorg handling does not depend on notification order. */
    bool ReconcileFinalSessionsAtTip(int64_t now, std::string& error);
    /** Canonical closure notifications for application transport cleanup.
     * Partial notifications survive a later read failure; they grant no
     * financial authority and delivery is idempotent. */
    bool ReconcileFinalSessionsAtTip(int64_t now,
        std::vector<uint256>& closed_clients, std::string& error);

    /** Prune validated terminal history, retaining signed finals and fees if
     * their current exact wallet observation is below the safety depth. */
    bool PruneFinalSession(const std::string& request_id, std::string& error);
    bool SettleProviderConflict(const DigiDollar::Paymaster::ProviderCommitRecord& commit,
        const PaymasterInputConflictProof& proof, int64_t now, std::string& error);
    bool SettleProviderFirstConflict(const uint256& attempt_id,
        const PaymasterInputConflictProof& proof, int64_t now, std::string& error);
    bool RecordConfirmedProviderFirstPayment(const uint256& attempt_id, const CTransactionRef& transaction,
        const ExactFinalTransactionPreflight& observation, int64_t now, std::string& error);

private:
    bool CommitProviderQuoteInternal(DigiDollar::Paymaster::ProviderAttempt attempt,
        std::optional<DigiDollar::Paymaster::SponsorshipAuthorizationRecord> sponsorship,
        const DigiDollar::Paymaster::MerchantVoucher* voucher, const uint256& expected_genesis,
        int64_t now, std::string& error);
    bool UpdateAttempt(const std::string& request_id,
        const DigiDollar::Paymaster::ProviderAttempt& update, bool local_client_signing, std::string& error);
    //! Shared listing: a scan kind selects one bounded disposable page.
    bool ListProviderSignedAttemptsWithoutCommitPage(
        std::vector<DigiDollar::Paymaster::ProviderAttempt>& attempts,
        std::optional<PaymasterScan> scan, bool& wrapped) const;
    friend class test::PaymasterLegacyFixtureAccess;
    bool ReconcileCurrentFinalTransaction(const CTransaction& transaction,
                                          bool allow_final_prune,
                                          int64_t now, std::string& error,
                                          std::vector<uint256>* closed_clients = nullptr);
    /** With unsigned_expiry_time > 0, erase only expired unsigned provider
     * history after its complete replay window; retain no permanent tombstone. */
    bool PruneSession(const std::string& request_id, std::string& error,
                      int64_t unsigned_expiry_time, bool& pruned,
                      const DigiDollar::Paymaster::AlternativeRecoveryRecord* observed_recovery = nullptr,
                      const DigiDollar::Paymaster::ExactFinalTransactionProof* final_proof = nullptr,
                      const CTransactionRef& observed_transaction = {},
                       int64_t observation_time = 0,
                       const PaymasterInputConflictProof* conflict_proof = nullptr);
    enum class ProviderClosure { CANCEL, EXPIRED, INPUT_UNAVAILABLE };
    bool CloseProviderAttempt(const uint256& attempt_id, ProviderClosure reason, int64_t now,
        const std::optional<DigiDollar::Paymaster::PaymasterResult>& result,
        DigiDollar::Paymaster::ProviderAttempt& attempt, std::string& error);
    CWallet& m_wallet;
};

} // namespace wallet

#endif // DIGIBYTE_WALLET_PAYMASTERSTORE_H
