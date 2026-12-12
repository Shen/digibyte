// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Provider commits, exact results, and client finalization state. */

#include <wallet/paymasterstore.h>
#include <wallet/paymastersessionindex.h>
#include <wallet/paymasterstore_internal.h>
#include <paymaster/finance.h>

#include <chainparams.h>
#include <digidollar/digidollar.h>
#include <digidollar/validation.h>
#include <hash.h>
#include <interfaces/chain.h>
#include <kernel/cs_main.h>
#include <net.h>
#include <node/context.h>
#include <paymaster/client.h>
#include <paymaster/protocol.h>
#include <paymaster/psbt.h>
#include <paymaster/validation.h>
#include <paymaster/wire.h>
#include <random.h>
#include <streams.h>
#include <tinyformat.h>
#include <txmempool.h>
#include <util/time.h>
#include <version.h>
#include <wallet/paymastercheckpoint.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/paymasterconflicts.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterprovider.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <algorithm>
#include <cassert>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <utility>

namespace wallet {
using namespace DigiDollar::Paymaster;
using namespace paymaster_store::internal;

bool paymaster_store::internal::LoadFeeReplacementHistory(WalletBatch& batch, const ProviderAttempt& attempt,
    int64_t now, PaymasterFeeReplacementHistory& history, std::vector<uint256>& txids, std::string& error)
{
    txids.clear();
    const auto status = batch.ReadPaymasterFeeReplacementHistory(attempt.commit_key, history);
    if (status == DatabaseReadStatus::NOT_FOUND) {
        history.commit_key = attempt.commit_key;
        return true;
    }
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse quote;
    CollaborativePSBTTemplate original;
    if (status != DatabaseReadStatus::FOUND ||
        !LoadAttemptAuthorizationArtifacts(attempt, request, quote, original, error) ||
        !ValidatePaymasterFeeReplacementHistory(history, request.intent, quote.quote, original,
            attempt.provider_identity_key, now, txids, error)) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
        return false;
    }
    return true;
}

namespace {
struct ClientFeeReplacementContext {
    PaymentSession session;
    ProviderAttempt attempt;
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse quote;
    CollaborativePSBTTemplate original;
    CMutableTransaction original_final;
    PaymasterFeeReplacementHistory history;
    std::vector<uint256> variants;

    // A pending approval has no transaction to relay. Its predecessor
    // remains the last checkpointed final even if it leaves the mempool.
    std::optional<size_t> LatestFinal() const
    {
        for (size_t i = history.variants.size(); i > 0; --i) {
            if (!history.variants[i - 1].final_transaction.empty()) return i - 1;
        }
        return std::nullopt;
    }
};

bool LoadClientFeeReplacementContext(const PaymasterStore& store, WalletBatch& batch, const uint256& session_id,
                                    int64_t now, ClientFeeReplacementContext& context, std::string& error)
{
    PaymentSession& session = context.session;
    SelfRecoveryRecord local_recovery;
    uint256 remote_recovery;
    if (!store.GetSessionBySessionId(session_id, session) || session.provider_side || session.attempt_ids.empty() ||
        session.final_txid.IsNull() || !session.recovery_txid.IsNull() ||
        batch.ReadPaymasterRecoveryWithStatus(session.request_id, local_recovery) != DatabaseReadStatus::NOT_FOUND ||
        batch.ReadPaymasterAlternativeRecoveryRequestWithStatus(session.request_id, remote_recovery) != DatabaseReadStatus::NOT_FOUND ||
        batch.ReadPaymasterAttemptWithStatus(session.attempt_ids.back(), context.attempt) != DatabaseReadStatus::FOUND ||
        context.attempt.session_id != session.session_id ||
        context.attempt.client_manifest.canonical_request_hash != session.canonical_request_hash ||
        context.attempt.final_txid != session.final_txid || context.attempt.final_transaction.empty() ||
        !ValidateClientFinalForExecution(context.attempt, Hash(context.attempt.final_transaction), context.original_final, error) ||
        !LoadAttemptAuthorizationArtifacts(context.attempt, context.request, context.quote, context.original, error) ||
        !context.request.intent.AllowsFeeReplacement() ||
        !CheckPaymentRelayProfile(context.request.intent.privacy_profile, CollaborativeSigningOrder::PROVIDER_FIRST, error)) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_ORIGINAL_AUTHORITY";
        return false;
    }
    const auto history_status = batch.ReadPaymasterFeeReplacementHistory(context.attempt.commit_key, context.history);
    if (history_status == DatabaseReadStatus::NOT_FOUND) {
        context.history.commit_key = context.attempt.commit_key;
    } else if (history_status != DatabaseReadStatus::FOUND ||
        !ValidatePaymasterFeeReplacementHistory(context.history, context.request.intent, context.quote.quote,
            context.original, context.attempt.provider_identity_key, now, context.variants, error) ||
        std::any_of(context.history.variants.begin(), context.history.variants.end(), [](const auto& variant) {
            // The client checkpoints the response and its own final together.
            return variant.response && variant.final_transaction.empty();
        })) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
        return false;
    }
    return true;
}
} // namespace

bool PaymasterStore::GetClientFeeReplacementReview(const uint256& session_id, int64_t now,
    ClientFeeReplacementReview& review, std::string& error) const
{
    review = {};
    error.clear();
    if (Params().GetChainType() != ChainType::REGTEST || now <= 0) {
        error = "PAYMASTER_REPLACEMENT_NOT_ACTIVE";
        return false;
    }
    LOCK(m_wallet.cs_wallet);
    LOCK(cs_main);
    WalletBatch batch{m_wallet.GetDatabase()};
    ClientFeeReplacementContext context;
    if (!LoadClientFeeReplacementContext(*this, batch, session_id, now, context, error)) return false;
    const auto* node = m_wallet.chain().context();
    if (!node || !node->mempool) {
        error = "PAYMASTER_REPLACEMENT_PREDECESSOR_NOT_IN_MEMPOOL";
        return false;
    }
    review.predecessor_txid = context.quote.quote.unsigned_txid;
    review.predecessor_fee = context.quote.quote.network_fee;
    review.maximum_fee = context.request.intent.maximum_replacement_fee;
    if (const auto final = context.LatestFinal()) {
        const auto& terms = context.history.variants[*final].approval.terms;
        if (!node->mempool->get(context.variants[*final])) {
            review.predecessor_txid = terms.predecessor_txid;
            review.predecessor_fee = terms.predecessor_fee;
            review.approved_fee = terms.network_fee;
            review.ready_to_publish = context.variants[*final];
            return true;
        }
        review.predecessor_txid = context.variants[*final];
        review.predecessor_fee = terms.network_fee;
    }
    if (!context.history.variants.empty() && context.history.variants.back().final_transaction.empty()) {
        const auto& pending = context.history.variants.back().approval;
        review.approved_fee = pending.terms.network_fee;
        review.approval_expires_at = pending.expires_at;
        review.renewal_required = !IsPaymasterAuthorizationCurrent(pending.expires_at, now);
    } else if (context.history.variants.size() >= PaymasterFeeReplacementHistory::MAX_VARIANTS) {
        error = "PAYMASTER_REPLACEMENT_HISTORY_LIMIT";
        return false;
    }
    if (!node->mempool->get(review.predecessor_txid) || review.predecessor_fee.value >= review.maximum_fee.value) {
        error = "PAYMASTER_REPLACEMENT_PREDECESSOR_NOT_IN_MEMPOOL";
        return false;
    }
    bool restore_uncertain{false};
    if (!CheckClientRestoreUncertainty(context.session, restore_uncertain, error) || restore_uncertain) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_RESTORE_UNCERTAIN";
        return false;
    }
    return true;
}

bool PaymasterStore::PrepareClientFeeReplacement(const uint256& session_id, DGBSatoshis fee,
    const uint256& accepted_commitment, int64_t now, uint256& renewal_of,
    PaymasterFeeReplacementApproval& result, std::string& error)
{
    result = {};
    error.clear();
    if (Params().GetChainType() != ChainType::REGTEST || now <= 0) {
        error = "PAYMASTER_REPLACEMENT_NOT_ACTIVE";
        return false;
    }
    LOCK(m_wallet.cs_wallet);
    LOCK(cs_main);
    WalletBatch batch{m_wallet.GetDatabase()};
    ClientFeeReplacementContext context;
    if (!LoadClientFeeReplacementContext(*this, batch, session_id, now, context, error)) return false;
    auto& history = context.history;
    // The local review binds both the exact template and the expired approval.
    // The signed wire commitment always identifies the template itself.
    const auto review_commitment = [&](const uint256& commitment) {
        if (renewal_of.IsNull()) return commitment;
        return (TaggedHash("DigiByte Paymaster Fee Replacement Renewal v1")
            << commitment << renewal_of).GetSHA256();
    };
    const bool preview = accepted_commitment.IsNull();
    if (preview) renewal_of.SetNull();
    if (!history.variants.empty() && history.variants.back().final_transaction.empty()) {
        const auto& pending = history.variants.back().approval;
        if (pending.terms.network_fee != fee) {
            error = "PAYMASTER_REPLACEMENT_PENDING";
            return false;
        }
        if (IsPaymasterAuthorizationCurrent(pending.expires_at, now)) {
            // Lost reply after a successful renewal: only return the previously
            // checkpointed approval. Never sign again or extend its deadline.
            if (!preview && accepted_commitment != review_commitment(pending.replacement_commitment)) {
                error = "PAYMASTER_REPLACEMENT_PENDING";
                return false;
            }
            if (!preview && !CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error)) return false;
            result = pending;
            if (preview) result.input_approvals.clear();
            return true;
        }
        // A delayed retry of the old approval must not extend its deadline.
        // Bind a new local review to the expired approval, including its exact
        // template. No client transaction witness exists for this last slot.
        const uint256 expired_id = GetPaymasterFeeReplacementApprovalId(pending);
        if (preview) renewal_of = expired_id;
        if (renewal_of != expired_id) {
            error = "PAYMASTER_REPLACEMENT_APPROVAL_EXPIRED";
            return false;
        }
        history.variants.pop_back();
        context.variants.pop_back();
    } else if (!renewal_of.IsNull()) {
        error = "PAYMASTER_REPLACEMENT_APPROVAL_BINDING";
        return false;
    }
    if (history.variants.size() >= PaymasterFeeReplacementHistory::MAX_VARIANTS) {
        error = "PAYMASTER_REPLACEMENT_HISTORY_LIMIT";
        return false;
    }

    const auto& intent = context.request.intent;
    const auto& quote = context.quote.quote;
    const PaymasterFeeReplacementTerms terms{
        context.variants.empty() ? quote.unsigned_txid : context.variants.back(),
        history.variants.empty() ? quote.network_fee : history.variants.back().approval.terms.network_fee,
        fee, intent.maximum_replacement_fee};
    CollaborativePSBTTemplate replacement;
    uint256 commitment;
    node::NodeContext* node = m_wallet.chain().context();
    if (!node || !node->mempool || !BuildPaymasterFeeReplacement(intent, quote, context.original, terms,
            replacement, commitment, error) || !CheckFeeReplacementRelay(*node->mempool, terms, replacement, error)) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_PREDECESSOR_NOT_IN_MEMPOOL";
        return false;
    }
    PaymasterFeeReplacementApproval approval;
    approval.genesis_hash = intent.genesis_hash;
    approval.provider_id = intent.provider_id;
    approval.session_id = intent.session_id;
    approval.original_template_commitment = quote.template_commitment;
    approval.terms = terms;
    approval.replacement_commitment = commitment;
    approval.expires_at = SaturatingAddSeconds(now, MAX_QUOTE_TTL_SECONDS);
    if (preview) {
        approval.replacement_commitment = review_commitment(commitment);
        result = std::move(approval);
        return true;
    }
    if (accepted_commitment != review_commitment(commitment)) {
        error = "PAYMASTER_REPLACEMENT_APPROVAL_BINDING";
        return false;
    }
    bool restore_uncertain{false};
    if (!CheckClientRestoreUncertainty(context.session, restore_uncertain, error) ||
        restore_uncertain || !CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error) ||
        !ValidateClientAuthorizationOwnership(m_wallet, context.attempt.client_manifest, error) ||
        !CheckPaymasterClientServiceFee(m_wallet, context.attempt.client_manifest.recipient_amount,
            context.attempt.client_manifest.service_fee, error)) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_APPROVAL_BINDING";
        return false;
    }
    for (size_t i{0}; i < intent.user_dd_inputs.size(); ++i) {
        const auto& input = intent.user_dd_inputs[i];
        CTxOut prevout;
        Bip86ControlSignature proof;
        if (!context.original.psbt.GetInputUTXO(prevout, static_cast<int>(i)) ||
            SignPaymasterBip86Control(m_wallet, input, prevout.scriptPubKey,
                GetPaymasterFeeReplacementApprovalHash(approval, input), proof) != Bip86ControlSigningError::NONE) {
            error = "PAYMASTER_REPLACEMENT_APPROVAL_SIGNING";
            return false;
        }
        approval.input_approvals.push_back({input, std::move(proof.signature)});
    }
    if (!ValidatePaymasterFeeReplacementApproval(approval, intent, quote, context.original, now, replacement, error)) return false;

    history.variants.push_back({approval, std::nullopt, {}});
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterFeeReplacementHistory(history)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!CommitWithPaymasterAuthorizationProtection(m_wallet, batch, /*authorization_may_exist=*/true, error)) return false;
    result = std::move(approval);
    return true;
}

bool PaymasterStore::FinalizeClientFeeReplacement(const uint256& session_id, const PaymasterFeeReplacementResponse& response,
    int64_t now, uint256& txid, std::string& error)
{
    error.clear();
    txid.SetNull();
    if (Params().GetChainType() != ChainType::REGTEST || now <= 0) {
        error = "PAYMASTER_REPLACEMENT_NOT_ACTIVE";
        return false;
    }
    LOCK(m_wallet.cs_wallet);
    LOCK(cs_main);
    WalletBatch batch{m_wallet.GetDatabase()};
    ClientFeeReplacementContext context;
    if (!LoadClientFeeReplacementContext(*this, batch, session_id, now, context, error)) return false;
    if (context.history.variants.empty()) {
        error = "PAYMASTER_REPLACEMENT_APPROVAL_REQUIRED";
        return false;
    }
    auto& pending = context.history.variants.back();
    if (pending.response && CanonicalBytes(*pending.response) == CanonicalBytes(response) && !pending.final_transaction.empty()) {
        txid = context.variants.back();
        return true;
    }
    PartiallySignedTransaction psbt;
    CollaborativePSBTTemplate replacement;
    node::NodeContext* node = m_wallet.chain().context();
    bool restore_uncertain{false};
    if (!pending.response && !IsPaymasterAuthorizationCurrent(pending.approval.expires_at, now)) {
        error = "PAYMASTER_REPLACEMENT_APPROVAL_EXPIRED";
        return false;
    }
    if (pending.response || !node || !node->mempool ||
        !CheckClientRestoreUncertainty(context.session, restore_uncertain, error) || restore_uncertain ||
        !CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error) ||
        !ValidatePaymasterFeeReplacementResponse(response, pending.approval, context.request.intent, context.quote.quote,
            context.original, context.attempt.provider_identity_key, now, psbt, error, &replacement) ||
        !ValidateClientAuthorizationOwnership(m_wallet, context.attempt.client_manifest, error) ||
        !CheckPaymasterClientServiceFee(m_wallet, context.attempt.client_manifest.recipient_amount,
            context.attempt.client_manifest.service_fee, error) ||
        !CheckFeeReplacementRelay(*node->mempool, pending.approval.terms, replacement, error) ||
        !SignCollaborativePSBTForParty(m_wallet, psbt, replacement, SigningParty::USER,
            CollaborativeSigningOrder::PROVIDER_FIRST, pending.approval.expires_at - 1, error)) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_APPROVAL_REQUIRED";
        return false;
    }
    CMutableTransaction final;
    if (!FinalizeAndExtractPSBT(psbt, final)) {
        error = "PAYMASTER_REPLACEMENT_FINALIZATION";
        return false;
    }
    pending.response = response;
    pending.final_transaction = CanonicalBytes(CTransaction{final});
    if (!ValidatePaymasterFeeReplacementHistory(context.history, context.request.intent, context.quote.quote,
            context.original, context.attempt.provider_identity_key, now, context.variants, error)) return false;
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterFeeReplacementHistory(context.history)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!CommitWithPaymasterAuthorizationProtection(m_wallet, batch, /*authorization_may_exist=*/true, error)) return false;
    txid = context.variants.back();
    return true;
}

bool PaymasterStore::PublishClientFeeReplacement(const uint256& session_id, const uint256& txid, int64_t now,
    bool& already_confirmed, bool& relay_submitted, std::string& error)
{
    error.clear();
    already_confirmed = relay_submitted = false;
    if (Params().GetChainType() != ChainType::REGTEST || now <= 0) {
        error = "PAYMASTER_REPLACEMENT_NOT_ACTIVE";
        return false;
    }
    LOCK(m_wallet.cs_wallet);
    ClientFeeReplacementContext context;
    {
        LOCK(cs_main);
        WalletBatch batch{m_wallet.GetDatabase()};
        if (!CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error) ||
            !LoadClientFeeReplacementContext(*this, batch, session_id, now, context, error)) return false;
    }
    // Keep cs_wallet through handoff. Exact preflight and reconciliation
    // bind their own chain observations and release cs_main for DD history.
    const auto latest = context.LatestFinal();
    if (!latest || txid != context.variants[*latest]) {
        error = "PAYMASTER_REPLACEMENT_FINAL_BINDING";
        return false;
    }
    ExactFinalArtifact final;
    if (!DecodeExactFinalArtifact(context.history.variants[*latest].final_transaction, txid, final, error) ||
        !InsertAndBroadcastExactPaymasterTransaction(m_wallet, MakeTransactionRef(final.transaction), already_confirmed,
            error, ExactFinalBroadcastMode::RELAY, nullptr, relay_submitted)) return false;
    return ReconcileFinalTransaction(CTransaction{context.original_final}, 0, false, now, error);
}

bool PaymasterStore::AcceptUserAuthorization(
    const std::string& request_id,
    const uint256& attempt_id,
    const uint256& canonical_psbt_hash,
    int64_t now,
    std::string& error)
{
    error.clear();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    if (!batch.ReadPaymasterSession(request_id, session) ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) || attempt.session_id != session.session_id) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }
    if (attempt.commit_key.IsNull() || attempt.user_signed_psbt.empty() || canonical_psbt_hash.IsNull() ||
        Hash(attempt.user_signed_psbt) != canonical_psbt_hash || now <= 0 || now > attempt.retry_until) {
        error = "PAYMASTER_INVALID_USER_AUTHORIZATION";
        return false;
    }

    UserAuthorizationRecord existing;
    const auto authorization_status = batch.ReadPaymasterUserAuthorizationWithStatus(attempt.commit_key, existing);
    if (authorization_status == DatabaseReadStatus::FOUND) {
        if (existing.attempt_id == attempt_id && existing.canonical_psbt_hash == canonical_psbt_hash &&
            attempt.state >= AttemptState::USER_PSBT_ACCEPTED && attempt.state <= AttemptState::MEMPOOL &&
            existing.commit_key == attempt.commit_key &&
            existing.accepted_at >= attempt.created_at && existing.accepted_at <= attempt.updated_at &&
            existing.accepted_at <= attempt.quote_expires_at && existing.accepted_at <= now &&
            existing.retry_until == attempt.retry_until) return true;
        error = "PAYMASTER_USER_AUTHORIZATION_CONFLICT";
        return false;
    }
    if (authorization_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ";
        return false;
    }
    if (!session.provider_side || attempt.state != AttemptState::USER_SIGNED) {
        error = "PAYMASTER_INVALID_ATTEMPT_TRANSITION";
        return false;
    }

    // The exact quote already has a durable budget reservation. A later
    // wallet-local safety-policy change must not strand a matching user
    // authorization, but it also must not relax any other binding below.
    // Stopping the provider or replacing its advertised policy remains an
    // explicit fail-closed boundary.
    ProviderPolicy advertised_policy;
    ProviderSettings settings;
    ProviderSafetyPolicy safety_policy;
    ProviderBudgetLedger budget_ledger;
    if (!batch.ReadPaymasterPolicy(advertised_policy)) {
        error = "PAYMASTER_PROVIDER_POLICY_NOT_FOUND";
        return false;
    }
    if (!batch.ReadPaymasterSettings(settings)) {
        error = "PAYMASTER_PROVIDER_SETTINGS_NOT_FOUND";
        return false;
    }
    if (!settings.enabled) {
        error = "PAYMASTER_PROVIDER_NOT_RUNNING";
        return false;
    }
    PaymasterQuoteRequest quote_request;
    PaymasterQuoteResponse quote_response;
    const uint256 advertised_policy_hash{
        GetProviderPolicyHash(advertised_policy)};
    if (!DecodeCanonicalQuoteRequest(attempt.quote_request, quote_request) ||
        !DecodeCanonicalQuoteResponse(attempt.signed_quote, quote_response) ||
        quote_request.intent.policy_hash != advertised_policy_hash ||
        quote_response.quote.policy_hash != advertised_policy_hash ||
        settings.policy_hash != advertised_policy_hash ||
        attempt.intent_hash != GetPaymentIntentHash(quote_request.intent) ||
        quote_response.quote.intent_hash != attempt.intent_hash) {
        error = "PAYMASTER_PROVIDER_POLICY_NOT_CURRENT";
        return false;
    }
    const bool have_safety_policy =
        batch.ReadPaymasterProviderSafetyPolicy(safety_policy);
    const bool have_budget_ledger =
        batch.ReadPaymasterProviderBudgetLedger(budget_ledger);
    if (!have_safety_policy || !have_budget_ledger) {
        error = "PAYMASTER_INVALID_PROVIDER_BUDGET_STATE";
        return false;
    }
    if (!ValidateProviderSafetyPolicy(
            safety_policy, advertised_policy, error) ||
        !ValidateProviderBudgetState(
            attempt, safety_policy, budget_ledger,
            BudgetReservationState::RESERVED,
            /*allow_historical_policy=*/true, error)) {
        return false;
    }

    // A retry may use a timely durable receipt, but must never manufacture
    // that receipt after the quote or its capacity admission has expired.
    ProviderIdentityRecord identity;
    std::vector<ProviderPoolEntry> pool;
    PaymasterCapacityRequest capacity_request;
    PaymasterCapacityProof capacity_proof;
    uint256 capacity_request_hash;
    if (now < attempt.created_at || !IsPaymasterAuthorizationCurrent(attempt.quote_expires_at, now) ||
        !batch.ReadPaymasterIdentity(identity) ||
        !batch.ReadPaymasterProviderPool(pool) ||
        !ReadProviderCapacityRequestForContinuation(
            batch, identity, quote_request.intent.genesis_hash, attempt.provider_id,
            request_id, session.session_id, attempt.client_nonce, now,
            capacity_request, capacity_proof, capacity_request_hash, error) ||
        capacity_request.funding_model != quote_request.intent.funding_model ||
        capacity_request.requires_carrier != quote_response.quote.reserved_carrier.has_value() ||
        !ValidateProviderCapacityAdmissionForCommit(
            budget_ledger, capacity_request, capacity_request_hash,
            Hash(attempt.quote_request), attempt.commit_key, attempt.provider_netgroup_bucket,
            CapacityAdmissionState::PROMOTED, now, error) ||
        !ValidateQuoteCapacityResources(
            capacity_proof, quote_response.quote, attempt.provider_manifest, pool,
            attempt.client_nonce, attempt.commit_key, error)) {
        if (error.empty()) error = "PAYMASTER_USER_AUTHORIZATION_EXPIRED";
        return false;
    }

    const UserAuthorizationRecord authorization{
        UserAuthorizationRecord::CURRENT_VERSION, attempt.commit_key, attempt.attempt_id,
        canonical_psbt_hash, now, attempt.retry_until};
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterUserAuthorization(authorization, false)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!ApplyState(attempt, AttemptState::USER_PSBT_ACCEPTED, StateRule::WORKFLOW)) {
        return Abort(batch, error, "PAYMASTER_INVALID_ATTEMPT_TRANSITION");
    }
    attempt.updated_at = std::max(attempt.updated_at, now);
    if (!batch.WritePaymasterAttempt(attempt)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!ApplyState(session, SessionState::PENDING_PROVIDER, StateRule::WORKFLOW)) {
        return Abort(batch, error, "PAYMASTER_INVALID_SESSION_TRANSITION");
    }
    session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
    session.updated_at = std::max(session.updated_at, now);
    if (!batch.WritePaymasterSession(session)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool PaymasterStore::GetUserAuthorization(
    const uint256& commit_key,
    UserAuthorizationRecord& authorization) const
{
    LOCK(m_wallet.cs_wallet);
    return WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterUserAuthorization(commit_key, authorization);
}

bool PaymasterStore::ReserveSponsorshipAuthorization(
    const SponsorshipAuthorizationRecord& authorization,
    std::string& error)
{
    error.clear();
    std::string validation_error;
    if (authorization.state != SponsorshipAuthorizationState::RESERVED ||
        !ValidateSponsorshipAuthorizationRecord(authorization, validation_error)) {
        error = validation_error.empty() ? "PAYMASTER_INVALID_SPONSORSHIP_STATE" : validation_error;
        return false;
    }
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    SponsorshipAuthorizationRecord existing;
    if (batch.ReadPaymasterSponsorshipAuthorization(authorization.capability_hash, existing)) {
        if (existing.state == SponsorshipAuthorizationState::RESERVED &&
            existing.payment_binding_hash == authorization.payment_binding_hash &&
            existing.reservation_id == authorization.reservation_id &&
            existing.reserved_at == authorization.reserved_at &&
            existing.expires_at == authorization.expires_at) return true;
        error = "PAYMASTER_SPONSORSHIP_ALREADY_USED";
        return false;
    }
    if (!batch.WritePaymasterSponsorshipAuthorization(authorization, false)) {
        error = "PAYMASTER_DATABASE_WRITE";
        return false;
    }
    return true;
}

bool PaymasterStore::GetSponsorshipAuthorization(
    const uint256& capability_hash,
    SponsorshipAuthorizationRecord& authorization) const
{
    LOCK(m_wallet.cs_wallet);
    return WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterSponsorshipAuthorization(
        capability_hash, authorization);
}

bool paymaster_store::internal::ValidateProviderPoolSources(const std::vector<ProviderPoolEntry>& pool,
    const uint256& commit_key, const std::vector<COutPoint>& inputs, PoolEntryState state, std::string& error)
{
    const auto fail = [&] {
        error = "PAYMASTER_PROVIDER_POOL_COMMIT_MISMATCH";
        return false;
    };
    std::set<COutPoint> expected(inputs.begin(), inputs.end());
    if (expected.empty() || expected.size() != inputs.size() || commit_key.IsNull()) return fail();
    for (const ProviderPoolEntry& entry : pool) {
        if (entry.reservation_id != commit_key ||
            (state == PoolEntryState::COMMITTED && entry.origin_commit_key == commit_key)) continue;
        if (entry.purpose != PoolPurpose::OPERATIONAL || entry.state != state ||
            expected.erase(entry.outpoint) != 1) return fail();
    }
    return expected.empty() || fail();
}

bool paymaster_store::internal::ValidateProviderPoolReservation(const std::vector<ProviderPoolEntry>& pool,
    const uint256& commit_key, const std::vector<COutPoint>& inputs, std::string& error)
{
    return ValidateProviderPoolSources(pool, commit_key, inputs, PoolEntryState::RESERVED, error);
}

bool paymaster_store::internal::PrepareProviderReplacementSettlement(CWallet& wallet, WalletBatch& batch,
    const ProviderAttempt& attempt, int64_t now, std::vector<ProviderPoolEntry>& pool,
    ProviderBudgetLedger& budget, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    AssertLockHeld(cs_main);
    ProviderCommitRecord commit;
    ProviderCommitArtifacts artifacts;
    PaymasterFeeReplacementHistory history;
    std::vector<uint256> variants;
    if (!CheckPaymasterProviderRestoreGuard(wallet, error) ||
        !LoadFeeReplacementHistory(batch, attempt, now, history, variants, error) || variants.empty() ||
        !history.variants.back().response ||
        !batch.ReadPaymasterProviderCommit(attempt.commit_key, commit) ||
        !ValidateProviderCommitArtifacts(attempt, commit, artifacts, error) ||
        (commit.HasReplacementAuthorization() && std::find(variants.begin(), variants.end(), commit.final_txid) == variants.end()) ||
        !IsActiveChainFinalCopy(wallet, wallet.GetWalletTx(commit.final_txid), CTransaction{artifacts.final_transaction}) ||
        !batch.ReadPaymasterProviderPool(pool) ||
        !ValidateProviderPoolSources(pool, commit.commit_key, commit.provider_inputs, PoolEntryState::COMMITTED, error) ||
        !batch.ReadPaymasterProviderBudgetLedger(budget)) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
        return false;
    }
    return RetireProviderReplacementFamily(attempt, history, variants, commit.final_txid,
        artifacts.network_fee, now, pool, budget, error);
}

bool paymaster_store::internal::RetireProviderReplacementFamily(const ProviderAttempt& attempt,
    const PaymasterFeeReplacementHistory& history, const std::vector<uint256>& variants,
    const uint256& winning_payment, DGBSatoshis charged_fee, int64_t now,
    std::vector<ProviderPoolEntry>& pool, ProviderBudgetLedger& budget, std::string& error)
{
    if (history.commit_key != attempt.commit_key || variants.empty() ||
        variants.size() != history.variants.size() || !history.variants.back().response ||
        !UpdateProviderReplacementBudget(budget, attempt.commit_key, charged_fee, now, error) ||
        !ValidateProviderBudgetState(attempt, ProviderSafetyPolicy{}, budget, BudgetReservationState::SPENT, true, error)) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
        return false;
    }

    // Preserve the charged fee and its original accounting time. Once the
    // entire family is retired the ordinary rolling budget can age it out.
    const auto entry = std::find_if(budget.reservations.begin(), budget.reservations.end(),
        [&](const auto& reservation) { return reservation.commit_key == attempt.commit_key; });
    if (entry == budget.reservations.end() ||
        entry->OutstandingNetworkFee() != history.variants.back().approval.terms.network_fee.value) {
        error = "PAYMASTER_REPLACEMENT_BUDGET_BINDING";
        return false;
    }
    entry->network_fee = charged_fee;
    entry->version = entry->BaseVersion();
    entry->replacement_network_fee = {};
    entry->settled_replacement_network_fee = {};
    for (auto& row : pool) {
        if (!winning_payment.IsNull() && row.reservation_id == attempt.commit_key && row.origin_commit_key != attempt.commit_key) {
            row.state = PoolEntryState::SPENT;
            row.reservation_id.SetNull();
            row.updated_at = std::max(row.updated_at, now);
        } else if (row.origin_commit_key == attempt.commit_key && row.outpoint.hash != winning_payment &&
                   row.state == PoolEntryState::INVALIDATED && row.reservation_id.IsNull() &&
                   (row.outpoint.hash == attempt.unsigned_txid ||
                    std::find(variants.begin(), variants.end(), row.outpoint.hash) != variants.end())) {
            // A reorg can leave change from a losing variant in the pool.
            // Retire that nonexistent output without granting new capacity.
            SettleProviderPoolSuccessorConflict(row, now);
        }
    }
    return ValidateProviderBudgetLedger(budget, error) && ValidateProviderPoolEntries(pool, error);
}

bool PaymasterStore::CommitProviderFinalTransaction(
    const std::string& request_id,
    const uint256& attempt_id,
    const ProviderCommitRecord& commit,
    const PaymasterResult& result,
    const uint256& expected_genesis,
    std::string& error)
{
    return CommitProviderFinalTransaction(
        request_id, attempt_id, commit, std::nullopt,
        result, expected_genesis, error);
}

bool PaymasterStore::CommitProviderFinalTransaction(
    const std::string& request_id,
    const uint256& attempt_id,
    const ProviderCommitRecord& commit,
    const std::optional<uint256>& sponsorship_capability_hash,
    const PaymasterResult& result,
    const uint256& expected_genesis,
    std::string& error)
{
    error.clear();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    if (!PaymasterConflictClosureIsAbsent(batch, commit.final_txid, error)) return false;
    PaymentSession session;
    ProviderAttempt attempt;
    ProviderIdentityRecord identity;
    if (!batch.ReadPaymasterSession(request_id, session) ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        !batch.ReadPaymasterIdentity(identity) ||
        attempt.session_id != session.session_id) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }

    UserAuthorizationRecord authorization;
    if (!batch.ReadPaymasterUserAuthorization(attempt.commit_key, authorization) ||
        authorization.attempt_id != attempt.attempt_id ||
        authorization.canonical_psbt_hash != Hash(attempt.user_signed_psbt)) {
        error = "PAYMASTER_USER_AUTHORIZATION_MISSING";
        return false;
    }

    ProviderSafetyPolicy safety_policy;
    ProviderBudgetLedger budget_ledger;
    const bool have_safety_policy = batch.ReadPaymasterProviderSafetyPolicy(safety_policy);
    const bool have_budget_ledger = batch.ReadPaymasterProviderBudgetLedger(budget_ledger);
    if ((!have_safety_policy && batch.HasPaymasterProviderSafetyPolicy()) ||
        (!have_budget_ledger && batch.HasPaymasterProviderBudgetLedger())) {
        error = "PAYMASTER_INVALID_PROVIDER_BUDGET_STATE";
        return false;
    }
    bool budget_changed{false};
    const auto spend_budget = [&](int64_t committed_at) {
        if (!have_safety_policy || !have_budget_ledger) {
            error = "PAYMASTER_INVALID_PROVIDER_BUDGET_STATE";
            return false;
        }
        const auto reservation = std::find_if(
            budget_ledger.reservations.begin(), budget_ledger.reservations.end(),
            [&](const ProviderBudgetReservation& entry) {
                return entry.commit_key == attempt.commit_key;
            });
        if (reservation == budget_ledger.reservations.end()) {
            error = "PAYMASTER_BUDGET_RESERVATION_MISSING";
            return false;
        }
        if ((reservation->state != BudgetReservationState::RESERVED &&
             reservation->state != BudgetReservationState::SPENT) ||
            !ValidateProviderBudgetState(
                attempt, safety_policy, budget_ledger, reservation->state,
                /*allow_historical_policy=*/true, error)) {
            if (error.empty()) {
                error = "PAYMASTER_PROVIDER_BUDGET_BINDING_MISMATCH";
            }
            return false;
        }
        const BudgetReservationState previous_state = reservation->state;
        if (!SpendProviderBudget(budget_ledger, attempt.commit_key,
                                 committed_at, error)) {
            return false;
        }
        budget_changed = previous_state != BudgetReservationState::SPENT;
        return true;
    };

    ProviderCommitRecord existing;
    const bool have_existing_commit =
        batch.ReadPaymasterProviderCommit(commit.commit_key, existing);
    PaymasterResult signed_envelope;
    std::string envelope_error;
    const bool have_signed_envelope =
        DecodeProviderSignedResultEnvelope(
            attempt, signed_envelope, envelope_error);
    const bool exact_signed_envelope =
        have_signed_envelope &&
        CanonicalBytes(result) == attempt.provider_signed_result;
    if (!ValidatePaymasterResult(result, expected_genesis, commit.provider_id,
                                 commit.commit_key, identity.identity_key,
                                 1, error) ||
        result.result_sequence != 1 ||
        result.status != PaymasterResultStatus::FINAL_COMMITTED ||
        !exact_signed_envelope || !result.txid ||
        *result.txid != commit.final_txid || !result.raw_transaction_hash ||
        *result.raw_transaction_hash != commit.raw_transaction_hash ||
        !result.final_transaction ||
        SerializeResultTransaction(*result.final_transaction) !=
            commit.final_transaction) {
        if (error.empty()) error = "PAYMASTER_RESULT_DOES_NOT_MATCH_FINAL_COMMIT";
        return false;
    }
    // The first atomic commit is a financial authorization boundary: prove
    // every provider input and return script is still wallet-owned before the
    // budget is spent and the final transaction becomes durable.
    if (attempt.provider_manifest.manifest_id.IsNull() ||
        !ValidateProviderAuthorizationOwnership(
            m_wallet, attempt.provider_manifest, error)) {
        if (error.empty()) {
            error = "PAYMASTER_PROVIDER_AUTH_MANIFEST_REQUIRED";
        }
        return false;
    }

    CMutableTransaction mutable_transaction;
    try {
        SpanReader stream{::PROTOCOL_VERSION, commit.final_transaction};
        stream >> mutable_transaction;
        if (!stream.empty()) {
            error = "PAYMASTER_INVALID_PROVIDER_COMMIT";
            return false;
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_INVALID_PROVIDER_COMMIT";
        return false;
    }
    const CTransaction transaction{mutable_transaction};

    std::vector<ProviderPoolEntry> pool_entries;
    const DatabaseReadStatus pool_status{
        batch.ReadPaymasterProviderPoolWithStatus(pool_entries)};
    if (pool_status != DatabaseReadStatus::FOUND) {
        error = pool_status == DatabaseReadStatus::NOT_FOUND
                    ? "PAYMASTER_PROVIDER_POOL_COMMIT_MISMATCH"
                    : ProviderPoolReadError(pool_entries);
        return false;
    }
    ProviderPolicy provider_policy;
    const std::optional<ProviderPolicy> successor_policy =
        batch.ReadPaymasterPolicy(provider_policy)
            ? std::optional<ProviderPolicy>{provider_policy}
            : std::nullopt;
    ProviderFinanceMetadata finance_ledger;
    ProviderFinanceEvent finance_event;
    bool finance_changed{false};
    if (!PrepareProviderTransferFinanceEvent(
            batch, identity, attempt, commit, expected_genesis,
            finance_ledger, finance_event, finance_changed, error)) {
        return false;
    }

    PaymasterResult existing_result;
    const bool have_existing_result =
        batch.ReadPaymasterResult(commit.commit_key, existing_result);
    if (!have_existing_result && batch.HasPaymasterResult(commit.commit_key)) {
        error = "PAYMASTER_PERSISTED_RESULT_CORRUPT";
        return false;
    }
    if (have_existing_commit) {
        if (!SameCommit(existing, commit)) {
            error = "PAYMASTER_PROVIDER_COMMIT_CONFLICT";
            return false;
        }
        if (have_existing_result && !SameResult(existing_result, result)) {
            error = "PAYMASTER_PROVIDER_RESULT_CONFLICT";
            return false;
        }
        if (sponsorship_capability_hash) {
            SponsorshipAuthorizationRecord committed_sponsorship;
            if (!batch.ReadPaymasterSponsorshipAuthorization(
                    *sponsorship_capability_hash, committed_sponsorship) ||
                committed_sponsorship.state !=
                    SponsorshipAuthorizationState::CONSUMED ||
                committed_sponsorship.reservation_id != commit.commit_key) {
                error = "PAYMASTER_SPONSORSHIP_COMMIT_MISSING";
                return false;
            }
        }
        const bool aged_budget = have_safety_policy && have_budget_ledger &&
            std::none_of(budget_ledger.reservations.begin(), budget_ledger.reservations.end(),
                [&](const ProviderBudgetReservation& entry) { return entry.commit_key == existing.commit_key; });
        if (aged_budget) {
            if (!ValidateRetainedProviderBudget(batch, attempt, safety_policy, budget_ledger, error)) return false;
        } else if (!spend_budget(existing.committed_at)) {
            return false;
        }
        bool pool_changed{false};
        if (!RegisterProviderPoolSuccessors(
                m_wallet, attempt, existing, transaction, successor_policy,
                pool_entries, pool_changed, error)) {
            return false;
        }
        if (have_existing_result && !budget_changed && !pool_changed &&
            !finance_changed &&
            m_wallet.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION)) return true;

        // Repair a crash window where the commit became durable before the
        // initial result, budget, pool, or finance update completed.
        if (!batch.TxnBegin()) {
            error = "PAYMASTER_DATABASE_BEGIN";
            return false;
        }
        if ((!have_existing_result &&
             !batch.WritePaymasterResult(result, false)) ||
            (budget_changed &&
             !batch.WritePaymasterProviderBudgetLedger(budget_ledger)) ||
            (pool_changed &&
             !batch.WritePaymasterProviderPool(pool_entries)) ||
            (finance_changed &&
             !batch.WritePaymasterFinanceEvents(finance_ledger, {finance_event}, error))) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
        return CommitWithPaymasterAuthorizationProtection(m_wallet, batch, true, error);
    }

    SponsorshipAuthorizationRecord sponsorship;
    if (sponsorship_capability_hash) {
        if (!batch.ReadPaymasterSponsorshipAuthorization(*sponsorship_capability_hash, sponsorship) ||
            sponsorship.state != SponsorshipAuthorizationState::RESERVED ||
            sponsorship.reservation_id != commit.commit_key ||
            (sponsorship.expires_at < commit.committed_at &&
             (!HasTimelyDurableProviderSignature(attempt) ||
              sponsorship.expires_at < attempt.provider_signed_at))) {
            error = "PAYMASTER_SPONSORSHIP_AUTHORIZATION_MISSING";
            return false;
        }
    }

    if (commit.version != ProviderCommitRecord::CURRENT_VERSION || commit.commit_key.IsNull() ||
        commit.provider_id.IsNull() || commit.quote_id.IsNull() || commit.template_commitment.IsNull() ||
        commit.final_txid.IsNull() || commit.raw_transaction_hash.IsNull() ||
        commit.final_transaction.empty() || commit.provider_inputs.empty() || commit.committed_at <= 0 ||
        commit.committed_at < attempt.provider_signed_at ||
        !HasTimelyDurableProviderSignature(attempt) ||
        Hash(commit.final_transaction) != commit.raw_transaction_hash ||
        transaction.GetHash() != commit.final_txid || attempt.state != AttemptState::PROVIDER_SIGNED ||
        attempt.commit_key != commit.commit_key || attempt.provider_id != commit.provider_id ||
        attempt.quote_id != commit.quote_id || attempt.template_commitment != commit.template_commitment ||
        attempt.commit_key != GetPaymasterCommitKey(attempt.provider_id, attempt.client_nonce,
                                                    attempt.intent_hash, attempt.quote_id,
                                                    attempt.template_commitment) ||
        attempt.final_txid != commit.final_txid || attempt.final_transaction != commit.final_transaction) {
        error = "PAYMASTER_INVALID_PROVIDER_COMMIT";
        return false;
    }
    std::vector<COutPoint> expected_provider_inputs;
    if (attempt.input_roles.size() != transaction.vin.size() ||
        commit.final_txid != attempt.unsigned_txid) {
        error = "PAYMASTER_INVALID_PROVIDER_COMMIT";
        return false;
    }
    for (size_t index = 0; index < attempt.input_roles.size(); ++index) {
        const ReservationRole role = attempt.input_roles[index];
        if (role == ReservationRole::PROVIDER_CARRIER || role == ReservationRole::PROVIDER_DGB) {
            expected_provider_inputs.push_back(transaction.vin[index].prevout);
        }
    }
    if (expected_provider_inputs.empty() || commit.provider_inputs != expected_provider_inputs) {
        error = "PAYMASTER_INVALID_PROVIDER_COMMIT";
        return false;
    }

    if (!ValidateProviderPoolReservation(pool_entries, commit.commit_key, commit.provider_inputs, error) ||
        !spend_budget(commit.committed_at)) return false;

    bool pool_changed{false};
    if (!RegisterProviderPoolSuccessors(
            m_wallet, attempt, commit, transaction, successor_policy,
            pool_entries, pool_changed, error)) {
        return false;
    }
    std::vector<ProviderPoolEntry> ordinary_change;
    if (!CollectOrdinaryProviderChange(m_wallet, batch, commit, transaction, pool_entries,
            ProviderChangeThreshold(successor_policy, attempt.provider_manifest.maximum_network_fee), ordinary_change, error)) return false;

    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterProviderCommit(commit, false) ||
        !batch.WritePaymasterResult(result, false)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (sponsorship_capability_hash) {
        sponsorship.state = SponsorshipAuthorizationState::CONSUMED;
        sponsorship.consumed_at = sponsorship.expires_at < commit.committed_at ? attempt.provider_signed_at : commit.committed_at;
        if (!batch.WritePaymasterSponsorshipAuthorization(sponsorship, true)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
    }
    {
        for (ProviderPoolEntry& entry : pool_entries) {
            if (entry.reservation_id == commit.commit_key) {
                if (entry.origin_commit_key == commit.commit_key) continue;
                entry.state = PoolEntryState::COMMITTED;
                entry.updated_at = commit.committed_at;
                pool_changed = true;
            }
        }
        if ((pool_changed || !ordinary_change.empty()) &&
            !batch.WritePaymasterProviderPool(pool_entries, /*overwrite=*/true, ordinary_change)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
    }
    if (budget_changed && !batch.WritePaymasterProviderBudgetLedger(budget_ledger)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (finance_changed &&
        !batch.WritePaymasterFinanceEvents(finance_ledger, {finance_event}, error)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!ApplyState(attempt, AttemptState::FINAL_COMMITTED, StateRule::WORKFLOW)) {
        return Abort(batch, error, "PAYMASTER_INVALID_ATTEMPT_TRANSITION");
    }
    attempt.updated_at = std::max(attempt.updated_at, commit.committed_at);
    if (!batch.WritePaymasterAttempt(attempt)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!ApplyState(session, SessionState::PENDING_PROVIDER, StateRule::WORKFLOW)) {
        return Abort(batch, error, "PAYMASTER_INVALID_SESSION_TRANSITION");
    }
    session.pending_phase = PendingPhase::PENDING_NETWORK;
    session.final_txid = commit.final_txid;
    session.updated_at = std::max(session.updated_at, commit.committed_at);
    if (!batch.WritePaymasterSession(session)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    return CommitWithPaymasterAuthorizationProtection(m_wallet, batch, true, error);
}

bool PaymasterStore::RecordConfirmedProviderFirstPayment(const uint256& attempt_id,
    const CTransactionRef& transaction, const ExactFinalTransactionPreflight& observation, int64_t now, std::string& error)
{
    error.clear();
    if (now <= 0 || !transaction || observation.presence != ExactFinalTransactionPresence::CONFIRMED ||
        observation.consensus_wtxid != transaction->GetWitnessHash() || !observation.final_proof) {
        error = "PAYMASTER_PROVIDER_FIRST_CONFIRMATION_REQUIRED";
        return false;
    }
    LOCK(m_wallet.cs_wallet);
    if (!CheckPaymasterProviderRestoreGuard(m_wallet, error)) return false;
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderAttempt attempt;
    PaymentSession session;
    ProviderIdentityRecord identity;
    if (batch.ReadPaymasterAttemptWithStatus(attempt_id, attempt) != DatabaseReadStatus::FOUND ||
        attempt.version != ProviderAttempt::PROVIDER_FIRST_VERSION ||
        !GetSessionBySessionId(attempt.session_id, session) || !session.provider_side ||
        session.attempt_ids != std::vector<uint256>{attempt_id} ||
        session.canonical_request_hash != Hash(attempt.quote_request) || !session.recovery_txid.IsNull() ||
        batch.ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND ||
        identity.provider_id != attempt.provider_id || identity.identity_key != attempt.provider_identity_key) {
        error = "PAYMASTER_PROVIDER_FIRST_ATTEMPT_CONFLICT";
        return false;
    }

    ProviderCommitRecord existing;
    const auto commit_status{batch.ReadPaymasterProviderCommitWithStatus(attempt.commit_key, existing)};
    const bool switching = commit_status == DatabaseReadStatus::FOUND && existing.final_txid != transaction->GetHash();
    if (commit_status == DatabaseReadStatus::FOUND) {
        ProviderCommitArtifacts artifacts;
        if (existing.final_txid != session.final_txid ||
            !ValidateProviderCommitArtifacts(attempt, existing, artifacts, error)) {
            if (error.empty()) error = "PAYMASTER_PROVIDER_COMMIT_CONFLICT";
            return false;
        }
        if (!switching) {
            if (existing.final_transaction == CanonicalBytes(*transaction)) {
                return ApplyExactPaymasterFinalObservation(m_wallet, transaction, observation, error);
            }
            error = "PAYMASTER_PROVIDER_COMMIT_CONFLICT";
            return false;
        }
    } else if (commit_status != DatabaseReadStatus::NOT_FOUND || attempt.state != AttemptState::QUOTED ||
               session.state != SessionState::INPUTS_RESERVED || !session.final_txid.IsNull() ||
               !attempt.final_transaction.empty() || !attempt.final_txid.IsNull() || !attempt.user_signed_psbt.empty()) {
        error = "PAYMASTER_PROVIDER_FIRST_ATTEMPT_CONFLICT";
        return false;
    }

    ProviderFirstSignatureRequest approval;
    ProviderFirstSignatureResponse saved;
    if (batch.ReadPaymasterProviderFirstApproval(attempt.commit_key, approval) != DatabaseReadStatus::FOUND ||
        !DecodeProviderFirstSignedAttemptResponse(attempt, saved, error) ||
        saved.authorization_id != GetProviderFirstAuthorizationId(approval) ||
        !PaymasterConflictClosureIsAbsent(batch, attempt.unsigned_txid, error) ||
        (!switching && !ValidateProviderBudgetAuthorization(attempt, BudgetReservationState::RESERVED, true, error)) ||
        !ValidateProviderAuthorizationOwnership(m_wallet, attempt.provider_manifest, error)) {
        if (error.empty()) error = "PAYMASTER_PROVIDER_FIRST_APPROVAL_CONFLICT";
        return false;
    }

    ProviderCommitRecord commit;
    commit.commit_key = attempt.commit_key;
    commit.provider_id = attempt.provider_id;
    commit.quote_id = attempt.quote_id;
    commit.template_commitment = attempt.template_commitment;
    commit.final_txid = transaction->GetHash();
    commit.raw_transaction_hash = transaction->GetWitnessHash();
    commit.final_transaction = CanonicalBytes(*transaction);
    commit.committed_at = switching ? existing.committed_at : std::max(now, attempt.updated_at);
    commit.retry_until = attempt.retry_until;
    PaymasterFeeReplacementHistory history;
    std::vector<uint256> variants;
    if (!LoadFeeReplacementHistory(batch, attempt, now, history, variants, error)) return false;
    if (switching && variants.empty()) {
        error = "PAYMASTER_PROVIDER_COMMIT_CONFLICT";
        return false;
    }
    if (commit.final_txid != attempt.unsigned_txid) {
        const auto candidate = std::find(variants.begin(), variants.end(), commit.final_txid);
        if (candidate == variants.end()) {
            error = "PAYMASTER_PROVIDER_FIRST_ATTEMPT_CONFLICT";
            return false;
        }
        const auto& variant = history.variants[std::distance(variants.begin(), candidate)];
        if (!variant.response || (!variant.final_transaction.empty() && variant.final_transaction != commit.final_transaction)) {
            error = "PAYMASTER_REPLACEMENT_FINAL_BINDING";
            return false;
        }
        CDataStream authorization{SER_NETWORK, ::PROTOCOL_VERSION};
        authorization << variant.approval << *variant.response;
        const auto bytes = MakeUCharSpan(authorization);
        commit.version = ProviderCommitRecord::FEE_REPLACEMENT_VERSION;
        commit.replacement_authorization.assign(bytes.begin(), bytes.end());
    }
    if (attempt.input_roles.size() != transaction->vin.size()) {
        error = "PAYMASTER_PROVIDER_COMMIT_INPUT_MISMATCH";
        return false;
    }
    for (size_t i{0}; i < attempt.input_roles.size(); ++i) {
        const auto role{attempt.input_roles[i]};
        if (role == ReservationRole::PROVIDER_CARRIER || role == ReservationRole::PROVIDER_DGB) {
            commit.provider_inputs.push_back(transaction->vin[i].prevout);
        }
    }
    ProviderFinanceMetadata finance_ledger;
    ProviderFinanceEvent finance_event;
    ProviderFinanceEvent previous_finance;
    bool finance_changed{false};
    if (switching &&
        (!PrepareProviderTransferFinanceEvent(batch, identity, attempt, existing, Params().GenesisBlock().GetHash(),
             finance_ledger, previous_finance, finance_changed, error) || finance_changed)) {
        if (error.empty()) error = "PAYMASTER_FINANCE_REPLACEMENT_BINDING";
        return false;
    }
    attempt.final_txid = commit.final_txid;
    attempt.final_transaction = commit.final_transaction;
    // The full family was authenticated against now. Persist the observation
    // of this winner independently of the first transfer's accounting time.
    attempt.updated_at = std::max(attempt.updated_at, now);
    if (switching) {
        ProviderCommitArtifacts candidate;
        if (!ValidateProviderCommitArtifacts(attempt, commit, candidate, error)) return false;
    } else if (!PrepareProviderTransferFinanceEvent(batch, identity, attempt, commit, Params().GenesisBlock().GetHash(),
            finance_ledger, finance_event, finance_changed, error)) {
        return false;
    }

    ProviderBudgetLedger budget;
    ProviderPolicy policy;
    std::vector<ProviderPoolEntry> pool;
    if (!batch.ReadPaymasterProviderBudgetLedger(budget) || !batch.ReadPaymasterPolicy(policy) ||
        !batch.ReadPaymasterProviderPool(pool) || !ValidateProviderPoolEntries(pool, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_PROVIDER_BUDGET_STATE";
        return false;
    }
    if (!ValidateProviderPoolSources(pool, commit.commit_key, commit.provider_inputs,
            switching ? PoolEntryState::COMMITTED : PoolEntryState::RESERVED, error)) return false;

    LOCK(cs_main);
    if (!ApplyExactPaymasterFinalObservation(m_wallet, transaction, observation, error)) return false;
    if (switching) {
        if (!PrepareProviderReplacementFinanceEvent(m_wallet, identity, attempt, commit, previous_finance,
                now, finance_event, error)) return false;
        for (auto& entry : pool) {
            if (entry.origin_commit_key != commit.commit_key || entry.outpoint.hash == commit.final_txid ||
                (entry.state != PoolEntryState::AVAILABLE && entry.state != PoolEntryState::PENDING_SUCCESSOR)) continue;
            entry.state = PoolEntryState::INVALIDATED;
            entry.confirmation_height = 0;
            entry.reservation_id.SetNull();
            entry.updated_at = std::max(entry.updated_at, now);
        }
    }
    if (variants.empty()) {
        if (!SpendProviderBudget(budget, commit.commit_key, commit.committed_at, error)) return false;
    } else if (!UpdateProviderReplacementBudget(budget, commit.commit_key, finance_event.dgb_cost, now, error)) {
        return false;
    }

    bool pool_changed{false};
    if (!RegisterProviderPoolSuccessors(m_wallet, attempt, commit, *transaction, policy, pool, pool_changed, error)) return false;
    std::vector<ProviderPoolEntry> ordinary_change;
    if (!CollectOrdinaryProviderChange(m_wallet, batch, commit, *transaction, pool,
            policy.maximum_network_fee, ordinary_change, error)) return false;
    for (ProviderPoolEntry& entry : pool) {
        if (entry.reservation_id != commit.commit_key || entry.origin_commit_key == commit.commit_key) continue;
        entry.state = PoolEntryState::COMMITTED;
        entry.updated_at = std::max(entry.updated_at, now);
    }
    const StateRule route = switching ? StateRule::CHAIN_OBSERVATION : StateRule::PROVIDER_FIRST_CONFIRMED;
    if (!ApplyState(attempt, AttemptState::MEMPOOL, route) || !ApplyState(session, SessionState::CONFIRMED, route)) {
        error = "PAYMASTER_INVALID_ATTEMPT_TRANSITION";
        return false;
    }
    session.final_txid = commit.final_txid;
    session.pending_phase = PendingPhase::NONE;
    session.updated_at = std::max(session.updated_at, now);
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterAttempt(attempt) || !batch.WritePaymasterSession(session) ||
        !batch.WritePaymasterProviderCommit(commit, switching) ||
        !batch.WritePaymasterProviderPool(pool, /*overwrite=*/true, ordinary_change) ||
        !batch.WritePaymasterProviderBudgetLedger(budget) ||
        (finance_changed && !batch.WritePaymasterFinanceEvents(finance_ledger, {finance_event}, error))) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (switching && !batch.ReplacePaymasterFinanceTransfer(finance_ledger, previous_finance, finance_event, error)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    return CommitWithPaymasterAuthorizationProtection(m_wallet, batch, true, error);
}

bool PaymasterStore::GetProviderCommit(
    const uint256& commit_key,
    ProviderCommitRecord& commit) const
{
    LOCK(m_wallet.cs_wallet);
    return WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterProviderCommit(commit_key, commit);
}

bool PaymasterStore::ListProviderCommits(
    std::vector<ProviderCommitRecord>& commits) const
{
    return ListProviderCommits(commits, false);
}

bool PaymasterStore::ListProviderCommits(std::vector<ProviderCommitRecord>& commits, bool bounded) const
{
    bool wrapped{false};
    return ListProviderCommits(commits, bounded, false, wrapped);
}

bool PaymasterStore::ListProviderCommits(std::vector<ProviderCommitRecord>& commits, bool bounded,
    bool relay_scan, bool& wrapped) const
{
    wrapped = false;
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    if (!bounded) {
        const bool read = batch.ListPaymasterProviderCommits(commits);
        wrapped = read;
        return read;
    }
    PaymasterScanPage page{m_wallet.GetDatabase(), relay_scan ? PaymasterScan::RELAY_PROVIDER_COMMITS : PaymasterScan::PROVIDER_COMMITS};
    uint256 next;
    if (!batch.ListPaymasterProviderCommitsPage(page.after.record, commits, next)) return false;
    page.Complete(next);
    wrapped = next.IsNull();
    return true;
}

bool PaymasterStore::ReconcileProviderPoolSuccessors(size_t& recovered, std::string& error)
{
    return ReconcileProviderPoolSuccessors(recovered, error, false);
}

bool PaymasterStore::ReconcileProviderPoolSuccessors(size_t& recovered,
                                                     std::string& error, bool bounded)
{
    recovered = 0;
    error.clear();
    if (!ReconcileProviderRecoveryPoolSuccessors(recovered, error, bounded)) return false;
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    std::vector<ProviderPoolEntry> pool_entries;
    const DatabaseReadStatus pool_status =
        batch.ReadPaymasterProviderPoolWithStatus(pool_entries);
    if (pool_status == DatabaseReadStatus::NOT_FOUND) return true;
    if (pool_status != DatabaseReadStatus::FOUND) {
        error = ProviderPoolReadError(pool_entries);
        return false;
    }

    std::vector<ProviderCommitRecord> commits;
    std::vector<PaymentSession> sessions;
    PaymasterScanPage page{m_wallet.GetDatabase(), PaymasterScan::POOL_SUCCESSORS};
    std::string next;
    if (!(bounded ? batch.ListPaymasterSessionsPage(page.after.request, PAYMASTER_BACKGROUND_SESSION_ROWS,
                        PAYMASTER_BACKGROUND_SESSION_BYTES, sessions, next)
                  : batch.ListPaymasterSessions(sessions))) {
        error = "PAYMASTER_POOL_RECONCILIATION_READ_FAILED";
        return false;
    }
    ProviderPolicy provider_policy;
    const DatabaseReadStatus policy_status =
        batch.ReadPaymasterPolicyWithStatus(provider_policy);
    if (policy_status != DatabaseReadStatus::FOUND &&
        policy_status != DatabaseReadStatus::NOT_FOUND) {
        error = PersistedReadError(
            policy_status, "ProviderPolicy", provider_policy,
            "PAYMASTER_POLICY_NOT_FOUND", "PAYMASTER_INVALID_PROVIDER_POLICY");
        return false;
    }
    const std::optional<ProviderPolicy> successor_policy =
        policy_status == DatabaseReadStatus::FOUND
            ? std::optional<ProviderPolicy>{provider_policy}
            : std::nullopt;

    std::map<uint256, ProviderAttempt> attempts_by_commit;
    for (const PaymentSession& session : sessions) {
        if (!session.provider_side) continue;
        for (const uint256& attempt_id : session.attempt_ids) {
            ProviderAttempt attempt;
            const DatabaseReadStatus attempt_status =
                batch.ReadPaymasterAttemptWithStatus(attempt_id, attempt);
            if (attempt_status != DatabaseReadStatus::FOUND) {
                error = PersistedReadError(
                    attempt_status, "ProviderAttempt", attempt,
                    "PAYMASTER_POOL_RECONCILIATION_ATTEMPT_MISSING",
                    "PAYMASTER_POOL_RECONCILIATION_ATTEMPT_READ_FAILED");
                return false;
            }
            if (attempt.commit_key.IsNull() ||
                attempt.provider_manifest.manifest_id.IsNull() ||
                attempt.provider_manifest.manifest_id !=
                    GetProviderAuthorizationManifestId(attempt.provider_manifest)) {
                continue;
            }
            ProviderCommitRecord commit;
            const auto commit_status = batch.ReadPaymasterProviderCommitWithStatus(attempt.commit_key, commit);
            if (commit_status == DatabaseReadStatus::NOT_FOUND) continue;
            if (commit_status != DatabaseReadStatus::FOUND) {
                error = "PAYMASTER_POOL_RECONCILIATION_READ_FAILED";
                return false;
            }
            if (attempts_by_commit.emplace(attempt.commit_key, std::move(attempt)).second)
                commits.push_back(std::move(commit));
        }
    }

    const auto source_entries = pool_entries;
    bool changed{false};
    for (const ProviderCommitRecord& commit : commits) {
        const auto found = attempts_by_commit.find(commit.commit_key);
        if (found == attempts_by_commit.end()) continue;
        const ProviderAttempt& attempt = found->second;
        if (attempt.final_txid != commit.final_txid ||
            attempt.final_transaction != commit.final_transaction ||
            attempt.provider_id != commit.provider_id ||
            attempt.template_commitment != commit.template_commitment) {
            continue;
        }
        const auto source_present = [&](const COutPoint& outpoint) {
            ProviderPoolEntry source;
            return ReadProviderPoolDisposition(batch, source_entries, outpoint, source) == DatabaseReadStatus::FOUND;
        };
        if ((!attempt.provider_manifest.provider_carrier_inputs.empty() &&
             !std::all_of(attempt.provider_manifest.provider_carrier_inputs.begin(),
                          attempt.provider_manifest.provider_carrier_inputs.end(),
                          source_present)) ||
            !std::all_of(attempt.provider_manifest.provider_dgb_inputs.begin(),
                         attempt.provider_manifest.provider_dgb_inputs.end(),
                         source_present)) {
            continue;
        }

        CMutableTransaction mutable_transaction;
        try {
            SpanReader stream{::PROTOCOL_VERSION, commit.final_transaction};
            stream >> mutable_transaction;
            if (!stream.empty()) continue;
        } catch (const std::ios_base::failure&) {
            continue;
        }
        if (CTransaction{mutable_transaction}.GetHash() != commit.final_txid) continue;

        bool commit_changed{false};
        std::string commit_error;
        if (!RegisterProviderPoolSuccessors(
                m_wallet, attempt, commit, CTransaction{mutable_transaction},
                successor_policy, pool_entries, commit_changed, commit_error, &source_entries)) {
            // A malformed historical record is isolated from independent
            // valid commits. Exact outpoint conflicts remain fail-closed.
            if (commit_error == "PAYMASTER_PROVIDER_SUCCESSOR_CONFLICT") {
                error = commit_error;
                return false;
            }
            continue;
        }
        if (commit_changed) {
            changed = true;
            ++recovered;
        }
    }
    if (!changed) {
        if (bounded) page.Complete(next);
        return true;
    }
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterProviderPool(pool_entries)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    if (bounded) page.Complete(next);
    return true;
}

bool PaymasterStore::ListProviderSignedAttemptsWithoutCommit(
    std::vector<ProviderAttempt>& attempts) const
{
    return ListProviderSignedAttemptsWithoutCommit(attempts, false);
}

bool PaymasterStore::ListProviderSignedAttemptsWithoutCommit(
    std::vector<ProviderAttempt>& attempts, bool bounded) const
{
    bool wrapped{false};
    return ListProviderSignedAttemptsWithoutCommit(attempts, bounded, false, wrapped);
}

bool PaymasterStore::ListProviderSignedAttemptsWithoutCommit(
    std::vector<ProviderAttempt>& attempts, bool bounded, bool relay_scan, bool& wrapped) const
{
    if (bounded) {
        return ListProviderSignedAttemptsWithoutCommit(
            attempts, relay_scan ? PaymasterScan::RELAY_SIGNED_ATTEMPTS : PaymasterScan::SIGNED_ATTEMPTS, wrapped);
    }
    return ListProviderSignedAttemptsWithoutCommitPage(attempts, std::nullopt, wrapped);
}

bool PaymasterStore::ListProviderSignedAttemptsWithoutCommit(
    std::vector<ProviderAttempt>& attempts, PaymasterScan scan, bool& wrapped) const
{
    return ListProviderSignedAttemptsWithoutCommitPage(attempts, scan, wrapped);
}

bool PaymasterStore::ListProviderSignedAttemptsWithoutCommitPage(
    std::vector<ProviderAttempt>& attempts, std::optional<PaymasterScan> scan, bool& wrapped) const
{
    const bool bounded{scan.has_value()};
    wrapped = false;
    attempts.clear();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    std::vector<PaymentSession> sessions;
    PaymasterScanPage page{m_wallet.GetDatabase(), scan.value_or(PaymasterScan::SIGNED_ATTEMPTS)};
    std::string next;
    if (bounded ? !batch.ListPaymasterSessionsPage(page.after.request,
            PAYMASTER_BACKGROUND_SESSION_ROWS, PAYMASTER_BACKGROUND_SESSION_BYTES, sessions, next)
                : !batch.ListPaymasterSessions(sessions)) return false;
    for (const PaymentSession& session : sessions) {
        if (!session.provider_side) continue;
        for (const uint256& attempt_id : session.attempt_ids) {
            ProviderAttempt attempt;
            if (!batch.ReadPaymasterAttempt(attempt_id, attempt) ||
                attempt.session_id != session.session_id) {
                // A corrupt reference must not suppress recovery of unrelated
                // provider-signed attempts. The individual entry remains
                // unusable and is skipped fail-closed.
                continue;
            }
            const bool provider_first_conflict{scan == PaymasterScan::PROVIDER_SIGNED_CONFLICTS &&
                attempt.version == ProviderAttempt::PROVIDER_FIRST_VERSION && attempt.state == AttemptState::QUOTED &&
                (attempt.provider_signed_at != 0 || !attempt.provider_signed_result.empty())};
            if (attempt.state != AttemptState::PROVIDER_SIGNED && !provider_first_conflict) continue;
            ProviderCommitRecord commit;
            const DatabaseReadStatus commit_status{
                batch.ReadPaymasterProviderCommitWithStatus(
                    attempt.commit_key, commit)};
            if (commit_status == DatabaseReadStatus::NOT_FOUND) {
                attempts.push_back(std::move(attempt));
            } else if (commit_status != DatabaseReadStatus::FOUND) {
                return false;
            }
        }
    }
    if (bounded) page.Complete(next);
    wrapped = !bounded || next.empty();
    return true;
}

bool PaymasterStore::StoreProviderResult(const PaymasterResult& result,
                                         const uint256& expected_genesis,
                                         std::string& error)
{
    error.clear();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderCommitRecord commit;
    ProviderIdentityRecord identity;
    if (!batch.ReadPaymasterProviderCommit(result.commit_key, commit) ||
        !batch.ReadPaymasterIdentity(identity)) {
        error = "PAYMASTER_RESULT_COMMIT_OR_IDENTITY_MISSING";
        return false;
    }
    PaymasterResult existing;
    const bool have_existing = batch.ReadPaymasterResult(result.commit_key, existing);
    if (!have_existing && batch.HasPaymasterResult(result.commit_key)) {
        error = "PAYMASTER_PERSISTED_RESULT_CORRUPT";
        return false;
    }
    if (!ValidatePaymasterResult(result, expected_genesis, commit.provider_id,
                                 commit.commit_key, identity.identity_key,
                                 1, error)) return false;
    if (result.status != PaymasterResultStatus::FINAL_COMMITTED &&
        result.status != PaymasterResultStatus::BROADCAST_ATTEMPTED) {
        error = "PAYMASTER_RESULT_DOES_NOT_MATCH_FINAL_COMMIT";
        return false;
    }
    const CTransaction transaction{*result.final_transaction};
    const std::vector<unsigned char> final_transaction =
        SerializeResultTransaction(*result.final_transaction);
    if (*result.txid != commit.final_txid || transaction.GetHash() != commit.final_txid ||
        *result.raw_transaction_hash != commit.raw_transaction_hash ||
        final_transaction != commit.final_transaction) {
        error = "PAYMASTER_RESULT_DOES_NOT_MATCH_FINAL_COMMIT";
        return false;
    }
    if (have_existing) {
        if (SameResult(result, existing)) return true;
        if (!ValidateResultProgression(existing, result,
                                       /*allow_negative_to_final=*/false,
                                       error)) return false;
    }
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterResult(result, have_existing)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool PaymasterStore::StoreClientResult(const PaymasterResult& result,
                                       const uint256& expected_genesis,
                                       const uint256& attempt_id,
                                       int64_t now,
                                       std::string& error)
{
    return StoreClientResultWithDisposition(result, expected_genesis, attempt_id, now, error) ==
           ClientResultDisposition::STORED;
}

PaymasterStore::ClientResultDisposition PaymasterStore::StoreClientResultWithDisposition(
    const PaymasterResult& result, const uint256& expected_genesis,
    const uint256& attempt_id, int64_t now, std::string& error)
{
    ClientResultDisposition disposition{ClientResultDisposition::LOCAL_FAILURE};
    if (StoreClientResultInternal(result, expected_genesis, attempt_id, now, error, disposition)) {
        return ClientResultDisposition::STORED;
    }
    return disposition;
}

bool PaymasterStore::StoreClientResultInternal(const PaymasterResult& result,
    const uint256& expected_genesis, const uint256& attempt_id, int64_t now,
    std::string& error, ClientResultDisposition& disposition)
{
    error.clear();
    if (now <= 0) {
        error = "PAYMASTER_INVALID_RESULT_TIME";
        return false;
    }
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderAttempt attempt;
    PaymentSession session;
    std::string request_id;
    if (!batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.version != ProviderAttempt::CURRENT_VERSION ||
        attempt.provider_id.IsNull() || !attempt.provider_identity_key.IsFullyValid() ||
        attempt.commit_key.IsNull() || attempt.unsigned_txid.IsNull() ||
        !batch.ReadPaymasterSessionId(attempt.session_id, request_id) ||
        !batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        session.session_id != attempt.session_id ||
        std::find(session.attempt_ids.begin(), session.attempt_ids.end(), attempt_id) == session.attempt_ids.end()) {
        error = "PAYMASTER_CLIENT_RESULT_BINDING_MISSING";
        return false;
    }
    if (!ValidatePaymasterResult(result, expected_genesis, attempt.provider_id,
                                 attempt.commit_key, attempt.provider_identity_key,
                                 1, error)) {
        return false;
    }
    const bool final_result = IsFinalResultStatus(result.status);
    const bool negative_result = IsNegativeTerminalResultStatus(result.status);
    const bool attempt_has_user_authorization =
        AttemptHasReached(attempt.state, AttemptState::USER_SIGNED) ||
        attempt.state == AttemptState::AMBIGUOUS;
    PaymasterResult existing;
    const auto existing_status = batch.ReadPaymasterResultWithStatus(result.commit_key, existing);
    const bool have_existing = existing_status == DatabaseReadStatus::FOUND;
    if (existing_status != DatabaseReadStatus::NOT_FOUND &&
        (!have_existing || !ValidatePaymasterResult(existing, expected_genesis, attempt.provider_id,
            attempt.commit_key, attempt.provider_identity_key, 1, error))) {
        error = "PAYMASTER_PERSISTED_RESULT_CORRUPT";
        return false;
    }
    const bool exact_replay = have_existing && SameResult(result, existing);
    if (have_existing && !exact_replay &&
        !ValidateResultProgression(
            existing, result,
            /*allow_negative_to_final=*/final_result &&
                attempt_has_user_authorization,
            error)) {
        disposition = ClientResultDisposition::REMOTE_CONFLICT;
        return false;
    }

    const bool has_current_accepted_client_manifest =
        HasAcceptedClientManifest(attempt, now) &&
        attempt.client_manifest_accepted_at <= session.updated_at;
    const bool final_artifact_known = AttemptHasReached(attempt.state, AttemptState::FINAL_COMMITTED) ||
                                      !attempt.final_txid.IsNull() ||
                                      !attempt.final_transaction.empty();
    if ((session.state == SessionState::CONFIRMED || final_artifact_known) && !final_result) {
        error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
        return false;
    }
    if ((attempt.state == AttemptState::REJECTED ||
         attempt.state == AttemptState::QUOTE_EXPIRED ||
         attempt.state == AttemptState::CONFLICTED ||
         (IsTerminal(session.state) && session.state != SessionState::CONFIRMED)) &&
        final_result) {
        error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
        return false;
    }

    std::vector<unsigned char> final_transaction;
    if (result.final_transaction) {
        const CTransaction transaction{*result.final_transaction};
        final_transaction = SerializeResultTransaction(*result.final_transaction);
        if (!result.txid || *result.txid != attempt.unsigned_txid ||
            transaction.GetHash() != attempt.unsigned_txid) {
            error = "PAYMASTER_RESULT_TEMPLATE_MISMATCH";
            return false;
        }
        if ((!attempt.final_txid.IsNull() && attempt.final_txid != *result.txid) ||
            (!attempt.final_transaction.empty() && attempt.final_transaction != final_transaction) ||
            (!session.final_txid.IsNull() && session.final_txid != *result.txid)) {
            error = "PAYMASTER_FINAL_TX_CONFLICT";
            return false;
        }
    }

    if (final_result) {
        // A result received now is remote input. Only an explicitly accepted
        // current manifest may authorize state progression or create
        // client-side authorization evidence.
        if (!has_current_accepted_client_manifest) {
            error = "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED";
            return false;
        }
        PaymasterQuoteRequest authorized_request;
        PaymasterQuoteResponse authorized_response;
        CollaborativePSBTTemplate trusted_template;
        if (!LoadAttemptAuthorizationArtifacts(
                attempt, authorized_request, authorized_response,
                trusted_template, error)) {
            return false;
        }
        if (!ValidateClientAuthorizationManifest(
                attempt.client_manifest, authorized_request.intent,
                authorized_response.quote, attempt.capacity_snapshot,
                trusted_template, error) ||
            !ValidateClientAuthorizationOwnership(
                m_wallet, attempt.client_manifest, error)) {
            return false;
        }
        if (!ValidateFinalCollaborativeTransaction(
                *result.final_transaction, *result.txid,
                *result.raw_transaction_hash, trusted_template, error)) {
            if (error.empty()) error = "PAYMASTER_CLIENT_RESULT_AUTHORIZATION_INVALID";
            return false;
        }
    }

    if (!exact_replay &&
        (attempt.state == AttemptState::REJECTED ||
         attempt.state == AttemptState::QUOTE_EXPIRED ||
         attempt.state == AttemptState::CONFLICTED ||
         (IsTerminal(session.state) && session.state != SessionState::CONFIRMED))) {
        error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
        return false;
    }
    UserAuthorizationRecord authorization;
    const bool have_authorization =
        batch.ReadPaymasterUserAuthorization(attempt.commit_key, authorization);
    bool write_authorization{false};
    if (final_result) {
        if (!attempt_has_user_authorization ||
            attempt.user_signed_psbt.empty()) {
            error = "PAYMASTER_RESULT_WITHOUT_USER_AUTHORIZATION";
            return false;
        }
        const uint256 canonical_psbt_hash{Hash(attempt.user_signed_psbt)};
        if (have_authorization) {
            if (authorization.version != UserAuthorizationRecord::CURRENT_VERSION ||
                authorization.commit_key != attempt.commit_key ||
                authorization.attempt_id != attempt.attempt_id ||
                authorization.canonical_psbt_hash != canonical_psbt_hash ||
                authorization.retry_until != attempt.retry_until) {
                error = "PAYMASTER_USER_AUTHORIZATION_CONFLICT";
                return false;
            }
        } else {
            if (attempt.retry_until <= 0 || attempt.updated_at <= 0) {
                error = "PAYMASTER_INVALID_USER_AUTHORIZATION";
                return false;
            }
            authorization = {
                UserAuthorizationRecord::CURRENT_VERSION,
                attempt.commit_key,
                attempt.attempt_id,
                canonical_psbt_hash,
                std::min(attempt.updated_at, attempt.retry_until),
                attempt.retry_until,
            };
            write_authorization = true;
        }
    }

    ClientFeeLedger client_fee_ledger;
    bool client_fee_changed{false};
    if (final_result) {
        ClientSafetyPolicy client_policy;
        const bool have_client_policy = batch.ReadPaymasterClientSafetyPolicy(client_policy);
        const bool have_client_ledger = batch.ReadPaymasterClientFeeLedger(client_fee_ledger);
        if ((!have_client_policy && batch.HasPaymasterClientSafetyPolicy()) ||
            (!have_client_ledger && batch.HasPaymasterClientFeeLedger()) ||
            have_client_policy != have_client_ledger) {
            error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
            return false;
        }
        if (have_client_policy) {
            if (!RestoreClientRecoveryFeeReservations(batch, client_fee_ledger,
                    now, client_fee_changed, error, &session)) return false;
            const auto reservation = std::find_if(
                client_fee_ledger.reservations.begin(), client_fee_ledger.reservations.end(),
                [&](const ClientFeeReservation& entry) {
                    return entry.commit_key == attempt.commit_key;
                });
            if (reservation != client_fee_ledger.reservations.end()) {
                const BudgetReservationState previous_state = reservation->state;
                if (!SpendClientFee(client_fee_ledger, attempt.commit_key, now, error)) {
                    return false;
                }
                client_fee_changed |= previous_state != BudgetReservationState::SPENT;
            } else if (attempt.created_at >= client_policy.updated_at && attempt.client_manifest.service_fee.value != 0) {
                // The manifest above binds the exact signed quote and its fee.
                // Only an already authenticated final can outlive a SPENT row.
                if (!have_existing || !IsFinalResultStatus(existing.status)) {
                    error = "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING";
                    return false;
                }
                if (!ValidatePrunedClientFinalFee(batch, session, attempt, client_fee_ledger, error)) return false;
            }
        }
    }

    bool write_attempt{false};
    bool write_session{false};
    if (final_result) {
        if (attempt.final_txid.IsNull()) {
            attempt.final_txid = *result.txid;
            write_attempt = true;
        }
        if (attempt.final_transaction.empty()) {
            attempt.final_transaction = final_transaction;
            write_attempt = true;
        }
        if (session.final_txid.IsNull()) {
            session.final_txid = *result.txid;
            write_session = true;
        }
        // The validated final is the evidence the central rule requires; the
        // ordinary single-step workflow would refuse this adoption.
        if (CanAdoptProviderFinal(attempt.state)) {
            if (!ApplyState(attempt, AttemptState::PROVIDER_SIGNED, StateRule::PROVIDER_FINAL)) {
                error = "PAYMASTER_INVALID_ATTEMPT_TRANSITION";
                return false;
            }
            write_attempt = true;
        }
        if (session.state == SessionState::AUTHORIZED ||
            session.state == SessionState::PENDING_PROVIDER) {
            if (session.state != SessionState::PENDING_PROVIDER ||
                session.pending_phase != PendingPhase::PROVIDER_SIGNED_KNOWN) {
                if (!ApplyState(session, SessionState::PENDING_PROVIDER, StateRule::WORKFLOW)) {
                    error = "PAYMASTER_INVALID_SESSION_TRANSITION";
                    return false;
                }
                session.pending_phase = PendingPhase::PROVIDER_SIGNED_KNOWN;
                write_session = true;
            }
        } else if (session.state != SessionState::STEMPOOL &&
                   session.state != SessionState::MEMPOOL &&
                   session.state != SessionState::CONFIRMED) {
            error = "PAYMASTER_INVALID_SESSION_TRANSITION";
            return false;
        }
    } else if (negative_result) {
        if (attempt_has_user_authorization) {
            // A hostile provider can sign a negative response and still sign
            // the already authorized transaction later. Keep the inputs and
            // session recoverable instead of treating that response as proof
            // that spending risk disappeared.
            if (attempt.state != AttemptState::AMBIGUOUS) {
                if (!ApplyState(attempt, AttemptState::AMBIGUOUS, StateRule::WORKFLOW)) {
                    error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
                    return false;
                }
                write_attempt = true;
            }
            if (session.state == SessionState::AUTHORIZED ||
                session.state == SessionState::PENDING_PROVIDER) {
                if (session.state != SessionState::PENDING_PROVIDER ||
                    session.pending_phase == PendingPhase::NONE) {
                    if (!ApplyState(session, SessionState::PENDING_PROVIDER, StateRule::WORKFLOW)) {
                        error = "PAYMASTER_INVALID_SESSION_TRANSITION";
                        return false;
                    }
                    session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
                    write_session = true;
                }
            } else if (!HasAuthorizationRisk(session.state)) {
                error = "PAYMASTER_INVALID_SESSION_TRANSITION";
                return false;
            }
        } else if (attempt.state != AttemptState::REJECTED) {
            if (!ApplyState(attempt, AttemptState::REJECTED, StateRule::WORKFLOW)) {
                error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
                return false;
            }
            write_attempt = true;
        }
    }

    const bool authorization_risk = final_result || attempt_has_user_authorization;
    const bool protect_wallet = authorization_risk && !m_wallet.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION);
    std::vector<InputReservation> reservations;
    bool write_reservations{false};
    if (authorization_risk && !session.provider_side) {
        reservations.reserve(session.user_inputs.size());
        for (const COutPoint& outpoint : session.user_inputs) {
            InputReservation reservation;
            if (!batch.ReadPaymasterReservation(outpoint, reservation) ||
                reservation.request_id != request_id ||
                reservation.session_id != session.session_id ||
                reservation.role != ReservationRole::USER_DD) {
                error = "PAYMASTER_RESERVATION_MISSING";
                return false;
            }
            if (!reservation.authorization_may_exist) {
                reservation.authorization_may_exist = true;
                write_reservations = true;
            }
            reservations.push_back(std::move(reservation));
        }
    }
    if (write_attempt) attempt.updated_at = std::max(attempt.updated_at, now);
    if (write_session) session.updated_at = std::max(session.updated_at, now);

    const auto record_rejection = [&] {
        if (!negative_result) return;
        std::string outcome_error;
        if (!RecordProviderOutcome(attempt_id, ReliabilityOutcome::PROVIDER_FAILURE, now, std::nullopt, outcome_error)) {
            LogPrint(BCLog::WALLETDB, "Paymaster rejected outcome could not be saved: %s\n", outcome_error);
        }
    };
    if (exact_replay && !write_authorization && !write_attempt && !write_session &&
        !write_reservations && !protect_wallet && !client_fee_changed) {
        record_rejection();
        return true;
    }
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!exact_replay && !batch.WritePaymasterResult(result, have_existing)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (write_authorization &&
        !batch.WritePaymasterUserAuthorization(authorization, false)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (write_attempt && !batch.WritePaymasterAttempt(attempt)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (write_session && !batch.WritePaymasterSession(session)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (client_fee_changed && !batch.WritePaymasterClientFeeLedger(client_fee_ledger)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (write_reservations) {
        for (const InputReservation& reservation : reservations) {
            if (!batch.WritePaymasterReservation(reservation)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
        }
    }
    if (!CommitWithPaymasterAuthorizationProtection(m_wallet, batch, authorization_risk, error)) return false;
    record_rejection();
    return true;
}

namespace {
struct ProviderFirstClientSigning {
    CollaborativePSBTTemplate trusted_template;
    PartiallySignedTransaction provider_psbt;
    bool awaiting_response{false};
    int64_t deadline{0};
    ClientFeeLedger ledger;
    bool write_ledger{false};
    std::vector<InputReservation> reservations;
};

bool PrepareProviderFirstClientSigning(CWallet& wallet, WalletBatch& batch, const PaymentSession& session,
    const ProviderAttempt& attempt, int64_t now, ProviderFirstClientSigning& signing, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    if (session.provider_side || IsTerminal(session.state) || session.pending_phase != PendingPhase::NONE ||
        !session.final_txid.IsNull() || !session.recovery_txid.IsNull() ||
        attempt.state != AttemptState::QUOTED || !attempt.final_txid.IsNull() ||
        !attempt.final_transaction.empty() || !attempt.user_signed_psbt.empty() ||
        (session.state != SessionState::AUTHORIZED && session.state != SessionState::AWAITING_USER_SIGNATURE)) {
        error = "PAYMASTER_PROVIDER_FIRST_CLIENT_FINAL_STATE";
        return false;
    }
    if (!CheckPaymentRelayProfile(attempt.privacy_profile, CollaborativeSigningOrder::PROVIDER_FIRST, error)) return false;
    if (!wallet.GetBroadcastTransactions()) {
        error = "PAYMASTER_WALLET_BROADCAST_DISABLED";
        return false;
    }
    auto* node = wallet.chain().context();
    if (!node || !node->connman || !node->connman->GetNetworkActive() ||
        !node->chainman || !wallet.chain().isReadyToBroadcast()) {
        error = "PAYMASTER_FINAL_BROADCAST_DEFERRED";
        return false;
    }
    signing.deadline = std::min({attempt.quote_expires_at, attempt.client_manifest.expires_at,
        attempt.capacity_snapshot.expires_at, attempt.retry_until});
    if (now < attempt.updated_at || !IsPaymasterAuthorizationCurrent(signing.deadline, now)) {
        error = "PAYMASTER_CLIENT_AUTHORIZATION_EXPIRED";
        return false;
    }
    ProviderFirstSignatureResponse response;
    const auto status{batch.ReadPaymasterProviderFirstResponse(attempt.commit_key, response)};
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse quote;
    if (status == DatabaseReadStatus::NOT_FOUND) {
        ProviderFirstSignatureRequest approval;
        if (!LoadClientProviderFirstApproval(batch, session, attempt, approval, now, request, quote,
                                             signing.trusted_template, error)) return false;
        signing.awaiting_response = true;
        error = "PAYMASTER_PROVIDER_FIRST_RESPONSE_PENDING";
        return false;
    }
    if (status != DatabaseReadStatus::FOUND) {
        error = "PAYMASTER_PROVIDER_FIRST_RESPONSE_CONFLICT";
        return false;
    }
    if (!ValidateClientProviderFirstResponse(batch, session, attempt, response, now, request, quote,
            signing.trusted_template, error) ||
        !DecodeRawPSBT(signing.provider_psbt, MakeByteSpan(response.provider_psbt), error) ||
        !RequireNoClientAuthorizationEvidence(batch, session, error) ||
        !ValidateClientAuthorizationOwnership(wallet, attempt.client_manifest, error) ||
        !CheckPaymasterNewSignatureInputs(wallet, session.user_inputs, error, InputRole::USER_DD)) return false;

    PaymasterCapacityRequest capacity_request;
    PaymasterCapacityProof capacity_proof;
    try {
        SpanReader request_stream{::PROTOCOL_VERSION, attempt.capacity_request};
        SpanReader proof_stream{::PROTOCOL_VERSION, attempt.capacity_snapshot.capacity_proof};
        request_stream >> capacity_request;
        proof_stream >> capacity_proof;
        if (!request_stream.empty() || !proof_stream.empty()) {
            throw std::ios_base::failure("trailing client capacity authority data");
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_CAPACITY_SNAPSHOT_ENCODING";
        return false;
    }
    if (!ValidateCapacityProofAgainstChainstate(capacity_proof, capacity_request,
            attempt.provider_identity_key, *node->chainman, now, error)) return false;

    for (const COutPoint& input : session.user_inputs) {
        InputReservation reservation;
        if (batch.ReadPaymasterReservationWithStatus(input, reservation) != DatabaseReadStatus::FOUND ||
            reservation.session_id != session.session_id || reservation.request_id != session.request_id ||
            reservation.role != ReservationRole::USER_DD || reservation.authorization_may_exist) {
            error = "PAYMASTER_PROVIDER_FIRST_CLIENT_RESERVATION_CONFLICT";
            return false;
        }
        reservation.authorization_may_exist = true;
        signing.reservations.push_back(std::move(reservation));
    }
    const DDCents fee{attempt.client_manifest.service_fee};
    ClientSafetyPolicy policy;
    const bool have_policy{batch.ReadPaymasterClientSafetyPolicy(policy)};
    const auto ledger_status{batch.ReadPaymasterClientFeeLedgerWithStatus(signing.ledger)};
    const bool have_ledger{ledger_status == DatabaseReadStatus::FOUND};
    if ((!have_policy && batch.HasPaymasterClientSafetyPolicy()) ||
        (ledger_status != DatabaseReadStatus::NOT_FOUND && !have_ledger) || have_policy != have_ledger) {
        error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
        return false;
    }
    if (have_policy && !CheckClientServiceFee(policy, attempt.client_manifest.recipient_amount, fee, error)) return false;
    const auto reservation = std::find_if(signing.ledger.reservations.begin(), signing.ledger.reservations.end(),
        [&](const ClientFeeReservation& entry) { return entry.commit_key == attempt.commit_key; });
    if (reservation == signing.ledger.reservations.end() && fee.value == 0) return true;
    if (reservation == signing.ledger.reservations.end() || reservation->service_fee != fee ||
        reservation->state != BudgetReservationState::RESERVED) {
        error = "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING";
        return false;
    }
    signing.write_ledger = true;
    return SpendClientFee(signing.ledger, attempt.commit_key, now, error);
}
} // namespace

ClientProviderFirstStep PaymasterStore::GetClientProviderFirstStep(const PaymentSession& session,
    const ProviderAttempt& attempt, int64_t now) const
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderFirstClientSigning signing;
    std::string error;
    if (!PrepareProviderFirstClientSigning(m_wallet, batch, session, attempt, now, signing, error)) {
        return signing.awaiting_response ? ClientProviderFirstStep::AWAIT_RESPONSE : ClientProviderFirstStep::UNAVAILABLE;
    }
    return m_wallet.IsLocked() ? ClientProviderFirstStep::UNLOCK_TO_PUBLISH : ClientProviderFirstStep::PUBLISH;
}

bool PaymasterStore::CommitClientProviderFirstPayment(const std::string& request_id, const uint256& manifest_id,
    uint256& txid, std::string& error)
{
    error.clear();
    txid.SetNull();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    if (!batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        session.attempt_ids.empty() || !batch.ReadPaymasterAttempt(session.attempt_ids.back(), attempt) ||
        attempt.session_id != session.session_id || attempt.version != ProviderAttempt::PROVIDER_FIRST_VERSION) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }
    if (manifest_id.IsNull() || manifest_id != attempt.accepted_client_manifest_id) {
        error = "PAYMASTER_AUTHORIZATION_COMMITMENT_MISMATCH";
        return false;
    }
    if (!session.final_txid.IsNull() && session.final_txid == attempt.final_txid && !attempt.final_transaction.empty()) {
        // The execution path authenticates these persisted bytes again.
        txid = session.final_txid;
        return true;
    }
    bool restore_uncertain{false};
    if (!CheckClientRestoreUncertainty(session, restore_uncertain, error)) return false;
    if (restore_uncertain) {
        error = "PAYMASTER_CLIENT_RESTORE_AUTHORIZATION_UNCERTAIN";
        return false;
    }
    // Read-only preflight can report the need to unlock. Signing always
    // requires an unlocked wallet and repeats every check under the lock.
    if (m_wallet.IsLocked()) {
        error = "PAYMASTER_WALLET_LOCKED";
        return false;
    }
    LOCK(cs_main);
    const int64_t now{GetTime()};
    ProviderFirstClientSigning signing;
    if (!PrepareProviderFirstClientSigning(m_wallet, batch, session, attempt, now, signing, error)) return false;
    PartiallySignedTransaction final_psbt{signing.provider_psbt};
    if (!SignCollaborativePSBTForParty(m_wallet, final_psbt, signing.trusted_template, SigningParty::USER,
            CollaborativeSigningOrder::PROVIDER_FIRST, signing.deadline - 1, error)) return false;
    CMutableTransaction final_transaction;
    if (!FinalizeAndExtractPSBT(final_psbt, final_transaction) ||
        !ValidateProviderFirstFinalWitnesses(final_transaction, signing.trusted_template, signing.provider_psbt, error)) {
        if (error.empty()) error = "PAYMASTER_CLIENT_FINALIZATION_FAILED";
        return false;
    }
    if (!IsPaymasterAuthorizationCurrent(signing.deadline, GetTime())) {
        error = "PAYMASTER_CLIENT_AUTHORIZATION_EXPIRED";
        return false;
    }
    if (!ApplyState(session, SessionState::AUTHORIZED, StateRule::WORKFLOW) ||
        !ApplyState(session, SessionState::PENDING_PROVIDER, StateRule::WORKFLOW) ||
        !ApplyState(attempt, AttemptState::USER_SIGNED, StateRule::WORKFLOW) ||
        !ApplyState(attempt, AttemptState::PROVIDER_SIGNED, StateRule::PROVIDER_FINAL) ||
        !ApplyState(attempt, AttemptState::FINAL_COMMITTED, StateRule::WORKFLOW)) {
        error = "PAYMASTER_INVALID_CLIENT_FINAL_TRANSITION";
        return false;
    }
    attempt.user_signed_psbt = CanonicalBytes(final_psbt);
    attempt.final_transaction = CanonicalBytes(CTransaction{final_transaction});
    attempt.final_txid = CTransaction{final_transaction}.GetHash();
    attempt.updated_at = now;
    session.final_txid = attempt.final_txid;
    session.pending_phase = PendingPhase::PROVIDER_SIGNED_KNOWN;
    session.updated_at = now;
    const UserAuthorizationRecord authorization{UserAuthorizationRecord::CURRENT_VERSION,
        attempt.commit_key, attempt.attempt_id, Hash(attempt.user_signed_psbt), now, attempt.retry_until};
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterAttempt(attempt) || !batch.WritePaymasterSession(session) ||
        !batch.WritePaymasterUserAuthorization(authorization, false) ||
        (signing.write_ledger && !batch.WritePaymasterClientFeeLedger(signing.ledger))) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    for (const InputReservation& reservation : signing.reservations) {
        if (!batch.WritePaymasterReservation(reservation)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!CommitWithPaymasterAuthorizationProtection(m_wallet, batch, true, error)) return false;
    txid = session.final_txid;
    return true;
}

bool PaymasterStore::MarkClientFinalValidationFailureRecoverable(
    const std::string& request_id,
    const uint256& attempt_id,
    int64_t now,
    std::string& error)
{
    error.clear();
    if (!IsCanonicalRequestId(request_id) || attempt_id.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_FINAL_VALIDATION_FAILURE";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    if (!batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.version != ProviderAttempt::CURRENT_VERSION ||
        attempt.session_id != session.session_id ||
        std::find(session.attempt_ids.begin(), session.attempt_ids.end(),
                  attempt_id) == session.attempt_ids.end()) {
        error = "PAYMASTER_CLIENT_FINAL_FAILURE_BINDING_MISSING";
        return false;
    }

    // A stale validation failure racing with a valid final result, mempool
    // observation, confirmation or safe cancellation must never move either
    // durable state backwards. Attempts that never reached a user signature
    // likewise carry no authorization risk for this operation to record.
    const bool attempt_advanced =
        attempt.state == AttemptState::PROVIDER_SIGNED ||
        attempt.state == AttemptState::FINAL_COMMITTED ||
        attempt.state == AttemptState::BROADCAST ||
        attempt.state == AttemptState::STEMPOOL ||
        attempt.state == AttemptState::MEMPOOL;
    const bool session_advanced =
        session.state == SessionState::STEMPOOL ||
        session.state == SessionState::MEMPOOL ||
        session.state == SessionState::CONFIRMED ||
        session.state == SessionState::CANCELED_SAFE ||
        session.state == SessionState::CONFLICTED;
    if (attempt_advanced || session_advanced ||
        attempt.state == AttemptState::CANDIDATE ||
        attempt.state == AttemptState::QUOTED ||
        attempt.state == AttemptState::REJECTED ||
        attempt.state == AttemptState::QUOTE_EXPIRED ||
        attempt.state == AttemptState::CONFLICTED) {
        return true;
    }
    if (attempt.state != AttemptState::USER_SIGNED &&
        attempt.state != AttemptState::USER_PSBT_ACCEPTED &&
        attempt.state != AttemptState::AMBIGUOUS) {
        error = "PAYMASTER_INVALID_FINAL_VALIDATION_FAILURE_STATE";
        return false;
    }
    if (attempt.user_signed_psbt.empty() ||
        attempt.client_manifest.manifest_id.IsNull() ||
        attempt.accepted_client_manifest_id !=
            attempt.client_manifest.manifest_id ||
        attempt.client_manifest_accepted_at <= 0) {
        error = "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED";
        return false;
    }
    if (session.state != SessionState::AUTHORIZED &&
        session.state != SessionState::PENDING_PROVIDER) {
        error = "PAYMASTER_INVALID_FINAL_VALIDATION_FAILURE_STATE";
        return false;
    }

    std::vector<InputReservation> reservations;
    reservations.reserve(session.user_inputs.size());
    bool write_reservations{false};
    for (const COutPoint& outpoint : session.user_inputs) {
        InputReservation reservation;
        if (!batch.ReadPaymasterReservation(outpoint, reservation) ||
            reservation.request_id != request_id ||
            reservation.session_id != session.session_id ||
            reservation.role != ReservationRole::USER_DD) {
            error = "PAYMASTER_RESERVATION_MISSING";
            return false;
        }
        if (!reservation.authorization_may_exist) {
            reservation.authorization_may_exist = true;
            write_reservations = true;
        }
        reservations.push_back(std::move(reservation));
    }

    const bool protect_wallet = !m_wallet.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION);
    const bool write_attempt = attempt.state != AttemptState::AMBIGUOUS;
    const bool write_session =
        session.state != SessionState::PENDING_PROVIDER ||
        session.pending_phase != PendingPhase::PENDING_NETWORK;
    if (!write_attempt && !write_session && !write_reservations &&
        !protect_wallet) {
        return true;
    }
    if (write_attempt) {
        if (!ApplyState(attempt, AttemptState::AMBIGUOUS, StateRule::WORKFLOW)) {
            error = "PAYMASTER_INVALID_ATTEMPT_TRANSITION";
            return false;
        }
        attempt.updated_at = std::max(attempt.updated_at, now);
    }
    if (write_session) {
        if (!ApplyState(session, SessionState::PENDING_PROVIDER, StateRule::WORKFLOW)) {
            error = "PAYMASTER_INVALID_SESSION_TRANSITION";
            return false;
        }
        session.pending_phase = PendingPhase::PENDING_NETWORK;
        session.updated_at = std::max(session.updated_at, now);
    }

    if (!batch.TxnBegin()) {
        return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    }
    if ((write_attempt && !batch.WritePaymasterAttempt(attempt)) ||
        (write_session && !batch.WritePaymasterSession(session))) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (write_reservations) {
        for (const InputReservation& reservation : reservations) {
            if (!batch.WritePaymasterReservation(reservation)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
        }
    }
    return CommitWithPaymasterAuthorizationProtection(m_wallet, batch, true, error);
}

bool PaymasterStore::RecordClientFinalConflict(const std::string& request_id,
                                               const uint256& attempt_id,
                                               const uint256& expected_txid,
                                               const uint256& expected_wtxid,
                                               int64_t now,
                                               std::string& error)
{
    error.clear();
    if (!IsCanonicalRequestId(request_id) || attempt_id.IsNull() ||
        expected_txid.IsNull() || expected_wtxid.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_FINAL_CONFLICT";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    PaymasterResult result;
    if (!batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.version != ProviderAttempt::CURRENT_VERSION ||
        attempt.session_id != session.session_id ||
        std::find(session.attempt_ids.begin(), session.attempt_ids.end(), attempt_id) ==
            session.attempt_ids.end() ||
        attempt.final_txid != expected_txid ||
        session.final_txid != expected_txid ||
        !batch.ReadPaymasterResult(attempt.commit_key, result)) {
        error = batch.HasPaymasterResult(attempt.commit_key) ? "PAYMASTER_FINAL_CONFLICT_BINDING_MISMATCH" : "PAYMASTER_FINAL_RESULT_MISSING";
        return false;
    }

    ExactFinalArtifact artifact;
    if (!DecodeExactFinalArtifact(attempt.final_transaction, expected_txid,
                                  artifact, error)) {
        return false;
    }
    if (artifact.wtxid != expected_wtxid || !IsFinalResultStatus(result.status) ||
        result.provider_id != attempt.provider_id ||
        result.commit_key != attempt.commit_key || !result.txid ||
        *result.txid != expected_txid || !result.raw_transaction_hash ||
        *result.raw_transaction_hash != expected_wtxid ||
        !result.final_transaction ||
        SerializeResultTransaction(*result.final_transaction) != artifact.bytes) {
        error = "PAYMASTER_FINAL_CONFLICT_BINDING_MISMATCH";
        return false;
    }

    // A conflict is recoverable only while every authorized user input stays
    // bound to this session. Merely changing the state must never unlock or
    // replace these reservations.
    for (const COutPoint& outpoint : session.user_inputs) {
        InputReservation reservation;
        if (!batch.ReadPaymasterReservation(outpoint, reservation) ||
            reservation.request_id != request_id ||
            reservation.session_id != session.session_id ||
            reservation.role != ReservationRole::USER_DD ||
            !reservation.authorization_may_exist) {
            error = "PAYMASTER_RESERVATION_MISSING";
            return false;
        }
    }

    // These two states are proved by chain observation and must never be
    // overwritten by a stale post-store failure racing with reconciliation.
    if (session.state == SessionState::CONFIRMED ||
        session.state == SessionState::CANCELED_SAFE) {
        return true;
    }
    if ((session.state == SessionState::CONFLICTED) &&
        attempt.state == AttemptState::CONFLICTED) {
        return true;
    }
    if (IsTerminal(session.state) ||
        !CanTransition(session.state, SessionState::CONFLICTED) ||
        !CanTransition(attempt.state, AttemptState::CONFLICTED)) {
        error = "PAYMASTER_INVALID_FINAL_CONFLICT_TRANSITION";
        return false;
    }

    const bool write_attempt = attempt.state != AttemptState::CONFLICTED;
    const bool write_session = session.state != SessionState::CONFLICTED ||
                               session.pending_phase != PendingPhase::NONE;
    if (!ApplyState(attempt, AttemptState::CONFLICTED, StateRule::WORKFLOW) ||
        !ApplyState(session, SessionState::CONFLICTED, StateRule::WORKFLOW)) {
        error = "PAYMASTER_INVALID_FINAL_CONFLICT_TRANSITION";
        return false;
    }
    if (write_attempt) attempt.updated_at = std::max(attempt.updated_at, now);
    if (write_session) {
        session.pending_phase = PendingPhase::NONE;
        session.updated_at = std::max(session.updated_at, now);
    }

    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if ((write_attempt && !batch.WritePaymasterAttempt(attempt)) ||
        (write_session && !batch.WritePaymasterSession(session))) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool paymaster_store::internal::ReleaseRecoveryFeeForConfirmedPayment(
    const PaymentSession& session, const ProviderAttempt& payment,
    const AlternativeRecoveryRecord& recovery, ClientFeeLedger& ledger,
    int64_t now, bool& changed, std::string& error)
{
    AssertLockHeld(cs_main);
    if (!ValidateAlternativeRecoveryRecordShape(recovery, error)) return false;
    if (recovery.provider_side || session.provider_side ||
        recovery.request_id != session.request_id || recovery.session_id != session.session_id ||
        recovery.original_provider_id != payment.provider_id ||
        recovery.original_commit_key != payment.commit_key ||
        recovery.original_template_commitment != payment.template_commitment ||
        payment.client_manifest.request_id != session.request_id ||
        payment.client_manifest.session_id != session.session_id ||
        payment.client_manifest.user_dd_inputs != session.user_inputs ||
        (recovery.phase >= AlternativeRecoveryPhase::REQUEST_READY &&
         recovery.recovery_request.user_dd_inputs != session.user_inputs)) {
        error = "PAYMASTER_RECOVERY_OBSERVATION_BINDING_MISMATCH";
        return false;
    }
    if (recovery.phase < AlternativeRecoveryPhase::RESPONSE_VALIDATED) return true;

    const auto& key = recovery.recovery_response.recovery_commit_key;
    const auto fee = std::find_if(ledger.reservations.begin(), ledger.reservations.end(),
        [&](const ClientFeeReservation& entry) { return entry.commit_key == key; });
    // An unaccepted offer has no fee. Previously settled rows can age out.
    if (fee == ledger.reservations.end()) return true;
    if (recovery.accepted_recovery_authorization_commitment.IsNull() ||
        key == payment.commit_key || fee->service_fee != recovery.recovery_response.manifest.service_fee) {
        error = "PAYMASTER_CLIENT_FEE_RESERVATION_CONFLICT";
        return false;
    }
    if (fee->state != BudgetReservationState::RESERVED) return true;
    if (!ReleaseClientFee(ledger, key, now, error)) return false;
    changed = true;
    return true;
}

bool PaymasterStore::CompleteClientConfirmedPayment(
    const std::string& request_id, const uint256& attempt_id,
    int64_t now, bool& completed, std::string& error)
{
    completed = false;
    error.clear();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    if (now <= 0 || !batch.ReadPaymasterSession(request_id, session) ||
        session.provider_side || !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.session_id != session.session_id || session.attempt_ids.empty() ||
        session.attempt_ids.back() != attempt_id ||
        !attempt.final_transaction.empty() || !session.final_txid.IsNull()) {
        error = "PAYMASTER_CLIENT_OBSERVATION_BINDING_MISMATCH";
        return false;
    }
    const auto* wallet_tx = m_wallet.GetWalletTx(attempt.unsigned_txid);
    if (!wallet_tx) return true;
    const int wallet_depth = m_wallet.GetTxDepthInMainChain(*wallet_tx);
    if (wallet_depth <= 0) return true;
    if ((attempt.state != AttemptState::USER_SIGNED &&
         attempt.state != AttemptState::USER_PSBT_ACCEPTED &&
         attempt.state != AttemptState::AMBIGUOUS) ||
        (session.state != SessionState::AUTHORIZED &&
         session.state != SessionState::PENDING_PROVIDER &&
         (session.recovery_txid.IsNull() ||
          (session.state != SessionState::CANCELED_SAFE && session.state != SessionState::CONFLICTED))) ||
        attempt.client_manifest_accepted_at > session.updated_at ||
        !ValidateClientAuthorizationOwnership(m_wallet, attempt.client_manifest, error)) {
        if (error.empty()) error = "PAYMASTER_CLIENT_OBSERVATION_NOT_AUTHORIZED";
        return false;
    }
    // Validate the exact stored USER signature, manifest, quote, prevouts and
    // every final witness. An unsigned txid or terminal state is not a receipt.
    attempt.final_txid = wallet_tx->tx->GetHash();
    attempt.final_transaction = CanonicalBytes(*wallet_tx->tx);
    // The confirmed exact final is the evidence for adopting the provider
    // signature; observing it in the chain then moves it to MEMPOOL.
    if (!ApplyState(attempt, AttemptState::PROVIDER_SIGNED, StateRule::PROVIDER_FINAL) ||
        !ApplyState(attempt, AttemptState::MEMPOOL, StateRule::CHAIN_OBSERVATION)) {
        error = "PAYMASTER_CLIENT_OBSERVATION_NOT_AUTHORIZED";
        return false;
    }
    CMutableTransaction validated;
    if (!ValidateClientFinalForExecution(attempt, wallet_tx->tx->GetWitnessHash(),
                                         validated, error)) return false;
    ExactFinalArtifact artifact;
    ExactFinalObservation observation;
    // Keep the active block binding stable through fee/session settlement.
    // The exact wallet record remains necessary, but its cached depth alone
    // cannot authorize completion after a reorg.
    WAIT_LOCK(cs_main, chain_lock);
    if (!DecodeExactFinalArtifact(attempt.final_transaction, attempt.final_txid, artifact, error) ||
        !ObserveExactWalletArtifact(m_wallet, artifact, observation, error) ||
        observation.confirmation_depth <= 0) {
        if (error.empty()) error = "PAYMASTER_CLIENT_OBSERVATION_NOT_CONFIRMED";
        return false;
    }
    // The provider may have published without the payer collecting its
    // result. Correct provisional incoming change as soon as the exact
    // payment confirms. Only the existing safety depth permits settlement.
    const auto repair_history = [&] {
        REVERSE_LOCK(chain_lock);
        std::string history_error;
        if (!RecordValidatedClientSend(m_wallet, session, attempt, artifact.txid, history_error)) {
            m_wallet.WalletLogPrintf("Paymaster confirmed history update deferred: %s\n", history_error);
        }
    };
    if (wallet_depth < DEFAULT_REORG_SAFETY_DEPTH || observation.confirmation_depth < DEFAULT_REORG_SAFETY_DEPTH) {
        repair_history();
        return true;
    }
    ClientFeeLedger ledger;
    const auto ledger_status = batch.ReadPaymasterClientFeeLedgerWithStatus(ledger);
    if (ledger_status != DatabaseReadStatus::FOUND && ledger_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
        return false;
    }
    if (ledger_status == DatabaseReadStatus::NOT_FOUND && attempt.client_manifest.service_fee.value != 0) {
        error = "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING";
        return false;
    }
    bool write_ledger{false};
    if (ledger_status == DatabaseReadStatus::FOUND) {
        if (!RestoreClientRecoveryFeeReservations(batch, ledger, now, write_ledger, error, &session)) return false;
        const auto reservation = std::find_if(ledger.reservations.begin(), ledger.reservations.end(),
            [&](const ClientFeeReservation& entry) { return entry.commit_key == attempt.commit_key; });
        if (reservation != ledger.reservations.end()) {
            if (!SpendClientFee(ledger, attempt.commit_key, now, error)) return false;
            write_ledger = true;
        } else if (attempt.client_manifest.service_fee.value != 0) {
            error = "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING";
            return false;
        }
        // An alternative recovery spends the same user inputs. With the
        // original at safety depth it can no longer confirm: release its fee.
        uint256 recovery_id;
        const auto index_status = batch.ReadPaymasterAlternativeRecoveryRequestWithStatus(request_id, recovery_id);
        if (index_status == DatabaseReadStatus::FOUND) {
            AlternativeRecoveryRecord recovery;
            if (batch.ReadPaymasterAlternativeRecoveryWithStatus(recovery_id, recovery) != DatabaseReadStatus::FOUND) {
                error = "PAYMASTER_RECOVERY_DATABASE_READ";
                return false;
            }
            if (!ReleaseRecoveryFeeForConfirmedPayment(session, attempt, recovery, ledger,
                    now, write_ledger, error)) return false;
        } else if (index_status != DatabaseReadStatus::NOT_FOUND) {
            error = "PAYMASTER_ALTERNATIVE_RECOVERY_INDEX_DATABASE_READ";
            return false;
        }
    }
    attempt.updated_at = std::max(attempt.updated_at, now);
    session.final_txid = attempt.final_txid;
    if (!ApplyState(session, SessionState::CONFIRMED, StateRule::CHAIN_OBSERVATION)) {
        error = "PAYMASTER_INVALID_SESSION_TRANSITION";
        return false;
    }
    session.pending_phase = PendingPhase::NONE;
    session.updated_at = std::max(session.updated_at, now);
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterAttempt(attempt) || !batch.WritePaymasterSession(session) ||
        (write_ledger && !batch.WritePaymasterClientFeeLedger(ledger)))
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!CommitWithPaymasterAuthorizationProtection(m_wallet, batch, true, error)) return false;
    completed = true;
    repair_history();
    std::string outcome_error;
    if (!RecordProviderOutcome(attempt_id, ReliabilityOutcome::SUCCESS, now, std::nullopt, outcome_error)) {
        LogPrint(BCLog::WALLETDB, "Paymaster confirmed outcome could not be saved: %s\n", outcome_error);
    }
    return true;
}

bool PaymasterStore::GetProviderResult(const uint256& commit_key,
                                       PaymasterResult& result) const
{
    return GetProviderResultWithStatus(commit_key, result) == DatabaseReadStatus::FOUND;
}

DatabaseReadStatus PaymasterStore::GetProviderResultWithStatus(
    const uint256& commit_key, PaymasterResult& result) const
{
    LOCK(m_wallet.cs_wallet);
    return WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterResultWithStatus(commit_key, result);
}

} // namespace wallet
