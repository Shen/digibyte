// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#include <wallet/paymasterclientview.h>
#include <wallet/paymasterapplication_internal.h>

#include <limits>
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
#include <streams.h>
#include <version.h>
#include <wallet/coincontrol.h>
#include <wallet/context.h>
#include <wallet/digidollarwallet.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterprovider.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/paymasterstore.h>
#include <wallet/paymasterstore_internal.h>
#include <wallet/spend.h>
#include <util/chaintype.h>
#include <util/overflow.h>
#include <util/strencodings.h>
#include <util/time.h>
#include <validation.h>
#include <algorithm>
#include <exception>
#include <initializer_list>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string_view>

namespace wallet::paymaster_app {
using namespace DigiDollar::Paymaster;
bool FindClientSession(const ClientSessionLookup& lookup, PaymasterStore& store, PaymentSession& session)
{
    DatabaseReadStatus status;
    if (const auto* request_id = std::get_if<std::string>(&lookup)) {
        if (!IsCanonicalRequestId(*request_id))
            throw ApplicationError(ErrorKind::INVALID_INPUT, "request_id must be a canonical lowercase UUID");
        status = store.GetSessionByRequestIdWithStatus(*request_id, session);
    } else {
        status = store.GetSessionBySessionIdWithStatus(std::get<uint256>(lookup), session);
    }
    if (status == DatabaseReadStatus::FOUND) return true;
    if (status == DatabaseReadStatus::NOT_FOUND) return false;
    throw ApplicationError(ErrorKind::WALLET, status == DatabaseReadStatus::UNSUPPORTED_VERSION
        ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_SESSION_READ_FAILED");
}

bool ClientSessionAbsenceProvable(const PaymasterStore& store)
{
    int64_t restored_at{0};
    std::string error;
    return store.GetClientRestoredAt(restored_at, error) && restored_at == 0;
}

void ThrowClientSessionNotFound(const PaymasterStore& store)
{
    throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_NOT_FOUND",
        "PAYMASTER_SESSION_NOT_FOUND: Paymaster session not found", ErrorDisposition::RECONCILE,
        ClientSessionAbsenceProvable(store));
}

std::optional<ClientPaymentOrder> LoadClientPaymentOrder(
    const PaymasterStore& store, const PaymentSession& session, std::string& error)
{
    error.clear();
    if (session.provider_side) return std::nullopt;
    ClientPaymentOrder order;
    const auto status = store.GetClientPaymentOrderWithStatus(session.request_id, order);
    if (status != DatabaseReadStatus::FOUND) {
        error = status == DatabaseReadStatus::NOT_FOUND ? "PAYMASTER_CLIENT_ORDER_UNAVAILABLE" :
            status == DatabaseReadStatus::UNSUPPORTED_VERSION ? "PAYMASTER_CLIENT_ORDER_VERSION_UNSUPPORTED" :
            "PAYMASTER_CLIENT_ORDER_DATABASE_READ";
        return std::nullopt;
    }
    std::optional<PaymentIntent> intent;
    if (!session.attempt_ids.empty()) {
        ProviderAttempt attempt;
        if (!store.GetAttempt(session.attempt_ids.back(), attempt) ||
            attempt.attempt_id != session.attempt_ids.back() || attempt.session_id != session.session_id) {
            error = "PAYMASTER_CLIENT_ORDER_ATTEMPT_MISMATCH";
            return std::nullopt;
        }
        intent.emplace();
        if (!DeserializePaymasterBytes(attempt.unsigned_intent, "CLIENT_ORDER_INTENT", *intent, error) ||
            SerializePaymentIntent(*intent) != attempt.unsigned_intent) {
            error = "PAYMASTER_CLIENT_ORDER_INTENT_INVALID";
            return std::nullopt;
        }
    }
    if (!ValidateClientPaymentOrder(order, session, intent ? &*intent : nullptr,
            Params().GenesisBlock().GetHash(), error)) return std::nullopt;
    return order;
}

bool IsUnsignedAttempt(const ProviderAttempt& attempt)
{
    return (attempt.state == AttemptState::CANDIDATE ||
            attempt.state == AttemptState::QUOTED ||
            attempt.state == AttemptState::REJECTED ||
            attempt.state == AttemptState::QUOTE_EXPIRED) &&
           attempt.user_signed_psbt.empty() &&
           attempt.final_transaction.empty() && attempt.final_txid.IsNull() &&
           attempt.provider_signed_at == 0 &&
           attempt.provider_signed_result.empty();
}

bool ValidateClientOrderBinding(const PaymentSession& session, const ProviderAttempt& attempt,
                                const PaymentIntent& intent)
{
    return !session.provider_side && !session.session_id.IsNull() &&
           attempt.session_id == session.session_id && !attempt.attempt_id.IsNull() &&
           std::find(session.attempt_ids.begin(), session.attempt_ids.end(), attempt.attempt_id) != session.attempt_ids.end() &&
           intent.request_id == session.request_id &&
           intent.session_id == session.session_id &&
           intent.canonical_request_hash == session.canonical_request_hash &&
           intent.requested_fee_mode == session.fee_mode_requested &&
           intent.provider_id == attempt.provider_id &&
           intent.privacy_profile == attempt.privacy_profile &&
           intent.user_dd_inputs == session.user_inputs;
}

bool ClientOrderMatchesRequest(const PaymentSession& session, const ProviderAttempt& attempt,
                               const PaymentIntent& intent, const PaymasterQuote& quote,
                               const ClientOrderRequest& request)
{
    if (!ValidateClientOrderBinding(session, attempt, intent) ||
        intent.request_id != request.request_id ||
        intent.requested_fee_mode != request.mode ||
        intent.privacy_profile != request.privacy ||
        intent.selection_mode != request.selection ||
        intent.recipient_script != request.recipient_script ||
        intent.batch_recipients != request.batch_recipients ||
        quote.service_fee.value > request.fee_cap ||
        (request.inputs && *request.inputs != session.user_inputs) ||
        (request.provider_id && attempt.provider_id != *request.provider_id) ||
        (request.offer_id && intent.offer_id != *request.offer_id)) {
        return false;
    }
    if (request.recipient_payment) {
        if (intent.recipient_amount.value != *request.recipient_payment) return false;
    } else if (request.subtract_fee) {
        if (intent.recipient_amount.value > std::numeric_limits<int64_t>::max() - quote.service_fee.value ||
            intent.recipient_amount.value + quote.service_fee.value != request.requested_amount) return false;
    } else if (intent.recipient_amount.value != request.requested_amount) {
        return false;
    }
    // Sessions written before the requested amount was recorded carry only
    // plain payments of exactly the requested amount.
    if (session.requested_amount.value == 0) {
        return !request.subtract_fee && !request.send_all &&
               intent.recipient_amount.value == request.requested_amount;
    }
    return session.requested_amount.value == request.requested_amount &&
           session.subtract_paymaster_fee_from_amount == request.subtract_fee &&
           session.send_all_spendable_dd == request.send_all;
}

bool LoadClientIntentDisplayBinding(const PaymentSession& session,
                                    const ProviderAttempt& attempt,
                                    std::string& recipient_address,
                                    std::string& error,
                                    PaymentIntent* display_intent)
{
    if (!session.attempt_ids.empty() &&
        attempt.attempt_id == session.attempt_ids.back() &&
        !session.final_txid.IsNull() &&
        attempt.final_txid != session.final_txid) {
        error = "PAYMASTER_FINAL_SESSION_BINDING_MISMATCH";
        return false;
    }
    PaymentIntent intent;
    try {
        SpanReader stream{::PROTOCOL_VERSION, attempt.unsigned_intent};
        stream >> intent;
        if (!stream.empty() ||
            SerializePaymentIntent(intent) != attempt.unsigned_intent) {
            throw std::ios_base::failure(
                "non-canonical persisted payment intent");
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_PERSISTED_INTENT_CORRUPT";
        return false;
    }

    if (!PaymentIntentMatchesSigningOrder(intent, attempt.SigningOrder()) ||
        intent.genesis_hash != Params().GenesisBlock().GetHash() ||
        attempt.provider_id.IsNull() ||
        !attempt.provider_identity_key.IsFullyValid() ||
        GetPaymasterId(attempt.provider_identity_key) != attempt.provider_id ||
        !ValidateClientOrderBinding(session, attempt, intent) ||
        intent.client_nonce != attempt.client_nonce ||
        intent.sponsorship_authorization_hash !=
            attempt.sponsorship_capability_hash ||
        (intent.funding_model != FundingModel::USER_PAID &&
         intent.funding_model != FundingModel::SPONSORED) ||
        (intent.sponsorship_scope != SponsorshipScope::PUBLIC &&
         intent.sponsorship_scope != SponsorshipScope::RESTRICTED) ||
        (intent.requested_fee_mode != FeeMode::PAYMASTER &&
         intent.requested_fee_mode != FeeMode::AUTO) ||
        (intent.privacy_profile != PrivacyProfile::STANDARD &&
         intent.privacy_profile != PrivacyProfile::HIGH) ||
        (intent.selection_mode != SelectionMode::LOWEST_TOTAL_COST &&
         intent.selection_mode != SelectionMode::PRIVACY_WEIGHTED) ||
        intent.offer_id.IsNull() || intent.policy_hash.IsNull() ||
        intent.user_dd_inputs.empty() ||
        intent.user_dd_inputs.size() > MAX_PAYMENT_INTENT_INPUTS ||
        !intent.user_input_proofs.empty() ||
        intent.recipient_amount.value < 100 ||
        intent.recipient_amount.value > MAX_DD_OUTPUT_CENTS ||
        attempt.created_at <= 0 || intent.expires_at <= attempt.created_at ||
        TimeDeltaExceeds(intent.expires_at, attempt.created_at,
                         MAX_DIRECT_MESSAGE_TTL_SECONDS)) {
        error = "PAYMASTER_PERSISTED_INTENT_BINDING_MISMATCH";
        return false;
    }
    std::set<COutPoint> unique_inputs;
    if (std::any_of(intent.user_dd_inputs.begin(), intent.user_dd_inputs.end(),
                    [&](const COutPoint& input) {
                        return input.IsNull() ||
                            !unique_inputs.insert(input).second;
                    })) {
        error = "PAYMASTER_PERSISTED_INTENT_BINDING_MISMATCH";
        return false;
    }
    std::string sponsorship_error;
    if (!ValidateSponsorshipBinding(
            intent.funding_model, intent.sponsorship_scope,
            /*fee_rate_bps=*/0, DDCents{0},
            intent.sponsorship_authorization_hash, sponsorship_error, intent.UsesMerchantVoucher())) {
        error = sponsorship_error.empty()
            ? "PAYMASTER_PERSISTED_INTENT_BINDING_MISMATCH"
            : sponsorship_error;
        return false;
    }

    const ClientAuthorizationManifest& manifest = attempt.client_manifest;
    if (manifest.manifest_id.IsNull()) {
        // A candidate may legitimately be waiting for its first quote. Quoted
        // or signed work must retain its manifest even after rejection/expiry.
        if (!IsUnsignedAttempt(attempt) || attempt.state == AttemptState::QUOTED ||
            !attempt.signed_quote.empty() || !attempt.unsigned_transaction.empty() ||
            !attempt.unsigned_psbt.empty() || !attempt.accepted_client_manifest_id.IsNull() ||
            attempt.client_manifest_accepted_at != 0) {
            error = "PAYMASTER_CLIENT_AUTH_MANIFEST_REQUIRED";
            return false;
        }
    }
    if (!manifest.manifest_id.IsNull() &&
        (manifest.version != ClientAuthorizationManifest::CURRENT_VERSION ||
         GetClientAuthorizationManifestId(manifest) != manifest.manifest_id ||
         manifest.request_id != intent.request_id ||
         manifest.session_id != intent.session_id ||
         manifest.provider_id != intent.provider_id ||
         manifest.offer_id != intent.offer_id ||
         manifest.policy_hash != intent.policy_hash ||
         manifest.user_dd_inputs != intent.user_dd_inputs ||
         manifest.recipient_script != intent.recipient_script ||
         manifest.recipient_amount != intent.recipient_amount ||
         manifest.canonical_request_hash != intent.canonical_request_hash ||
         manifest.requested_fee_mode != intent.requested_fee_mode ||
         manifest.privacy_profile != intent.privacy_profile)) {
        error = "PAYMASTER_PERSISTED_MANIFEST_BINDING_MISMATCH";
        return false;
    }
    if (!manifest.manifest_id.IsNull()) {
        if (!paymaster_store::internal::ValidateAttemptAuthorizationManifest(
                attempt, /*provider_side=*/false, error)) {
            return false;
        }
        if (session.requested_amount.value > 0 &&
            (manifest.requested_amount != session.requested_amount ||
             manifest.subtract_paymaster_fee_from_amount != session.subtract_paymaster_fee_from_amount ||
             manifest.send_all_spendable_dd != session.send_all_spendable_dd)) {
            error = "PAYMASTER_PERSISTED_MANIFEST_BINDING_MISMATCH";
            return false;
        }
    }

    if (intent.IsSponsoredBatch() && !ValidateIntentRecipients(intent, error)) return false;
    const auto address = DigiDollarAddressForScript(intent.recipient_script);
    if ((!intent.IsSponsoredBatch() && !address) ||
        (!intent.user_dd_change_script.empty() &&
         !DigiDollarAddressForScript(intent.user_dd_change_script))) {
        error = "PAYMASTER_PERSISTED_RECIPIENT_INVALID";
        return false;
    }
    recipient_address = address.value_or(std::string{});
    if (display_intent) *display_intent = std::move(intent);
    return true;
}

bool LoadClientSessionView(PaymasterStore& store,
                           const PaymentSession& session,
                           int64_t now,
                           ClientSessionView& view,
                           std::string& error, bool summary_only)
{
    view = {};
    view.observed_at = now;
    error.clear();
    if (session.provider_side) {
        error = "PAYMASTER_CLIENT_SESSION_REQUIRED";
        return false;
    }
    if (session.created_at == 0) {
        if (!store.IsPrunedClientSession(session, error)) return false;
        // This proves order closure, not a current payment receipt. Financial
        // details and live confirmation evidence were deliberately pruned.
        view.artifact = "pruned_session";
        view.allowed_actions = {"refresh", "dismiss"};
        return true;
    }

    std::vector<ProviderAttempt> attempts;
    attempts.reserve(session.attempt_ids.size());
    for (const uint256& attempt_id : session.attempt_ids) {
        ProviderAttempt attempt;
        if (!store.GetAttempt(attempt_id, attempt) ||
            attempt.attempt_id != attempt_id ||
            attempt.session_id != session.session_id) {
            error = "PAYMASTER_SESSION_ATTEMPT_DATABASE_READ";
            return false;
        }
        if (!IsUnsignedAttempt(attempt)) view.authorization_may_exist = true;
        attempts.push_back(std::move(attempt));
    }
    if (!attempts.empty()) view.attempt = attempts.back();

    for (const ProviderAttempt& attempt : attempts) {
        std::string recipient_address;
        if (!LoadClientIntentDisplayBinding(
                session, attempt, recipient_address, error)) {
            return false;
        }
        if (view.recipient_address &&
            *view.recipient_address != recipient_address) {
            error = "PAYMASTER_SESSION_RECIPIENT_CONFLICT";
            return false;
        }
        view.recipient_address = std::move(recipient_address);
    }
    if (view.recipient_address && view.recipient_address->empty()) view.recipient_address.reset();

    if (view.attempt && !view.attempt->commit_key.IsNull()) {
        PaymasterResult provider_result;
        const DatabaseReadStatus status = store.GetProviderResultWithStatus(
            view.attempt->commit_key, provider_result);
        if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
            error = status == DatabaseReadStatus::UNSUPPORTED_VERSION
                ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_RESULT_DATABASE_READ";
            return false;
        }
        if (status == DatabaseReadStatus::FOUND) {
            if (!ValidatePaymasterResult(
                    provider_result, Params().GenesisBlock().GetHash(),
                    view.attempt->provider_id,
                    view.attempt->commit_key,
                    view.attempt->provider_identity_key, 1, error)) {
                if (error.empty()) {
                    error = "PAYMASTER_PERSISTED_RESULT_CORRUPT";
                }
                return false;
            }
            view.provider_result = std::move(provider_result);
        }
    }

    bool has_live_reservations{false};
    if (!store.ClientSessionHasLiveReservations(
            session, has_live_reservations, error, summary_only)) {
        return false;
    }
    if (has_live_reservations) view.authorization_may_exist = true;

    AlternativeRecoveryRecord recovery;
    const DatabaseReadStatus recovery_status =
        store.GetAlternativeRecoveryWithStatus(session.request_id, recovery);
    if (recovery_status != DatabaseReadStatus::FOUND && recovery_status != DatabaseReadStatus::NOT_FOUND) {
        error = recovery_status == DatabaseReadStatus::UNSUPPORTED_VERSION
            ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_RECOVERY_DATABASE_READ";
        return false;
    }
    if (recovery_status == DatabaseReadStatus::FOUND) {
        if (recovery.session_id != session.session_id) {
            error = "PAYMASTER_RECOVERY_SESSION_CONFLICT";
            return false;
        }
        view.recovery = std::move(recovery);
        view.artifact = "alternative_recovery";
        view.authorization_may_exist = true;
    } else if (view.attempt &&
               (!view.attempt->final_transaction.empty() ||
                !view.attempt->final_txid.IsNull())) {
        // The client-side attempt is the durable authority for a received
        // provider result. ProviderCommitRecord belongs to the provider
        // wallet and is therefore not required for this classification.
        if (view.attempt->final_transaction.empty() ||
            view.attempt->final_txid.IsNull()) {
            error = "PAYMASTER_PERSISTED_FINAL_ARTIFACT_CORRUPT";
            return false;
        }
        try {
            CMutableTransaction decoded;
            SpanReader stream{::PROTOCOL_VERSION,
                              view.attempt->final_transaction};
            stream >> decoded;
            if (!stream.empty() ||
                SerializeTransaction(decoded) !=
                    view.attempt->final_transaction ||
                CTransaction{decoded}.GetHash() !=
                    view.attempt->final_txid) {
                error = "PAYMASTER_PERSISTED_FINAL_ARTIFACT_CORRUPT";
                return false;
            }
            const bool final_result_status =
                view.provider_result &&
                (view.provider_result->status ==
                     PaymasterResultStatus::FINAL_COMMITTED ||
                 view.provider_result->status ==
                     PaymasterResultStatus::BROADCAST_ATTEMPTED);
            view.has_retriable_final =
                final_result_status && view.provider_result->txid &&
                *view.provider_result->txid ==
                    view.attempt->final_txid &&
                view.provider_result->raw_transaction_hash &&
                *view.provider_result->raw_transaction_hash ==
                    CTransaction{decoded}.GetWitnessHash() &&
                view.provider_result->final_transaction &&
                SerializeTransaction(
                    *view.provider_result->final_transaction) ==
                    view.attempt->final_transaction;
            if (view.attempt->SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST) {
                CMutableTransaction validated;
                const bool conflicted = view.attempt->state == AttemptState::CONFLICTED;
                const auto validate = conflicted ? ValidateClientFinalForObservation : ValidateClientFinalForExecution;
                if (!validate(*view.attempt, CTransaction{decoded}.GetWitnessHash(), validated, error)) return false;
                view.has_retriable_final = !conflicted;
            }
        } catch (const std::ios_base::failure&) {
            error = "PAYMASTER_PERSISTED_FINAL_ARTIFACT_CORRUPT";
            return false;
        }
        view.artifact = "final_transaction";
        view.authorization_may_exist = true;
    } else if (view.attempt && !view.attempt->user_signed_psbt.empty()) {
        view.artifact = "user_psbt";
        view.authorization_may_exist = true;
    }

    const bool early_session =
        session.state == SessionState::CREATED ||
        session.state == SessionState::INPUTS_RESERVED ||
        session.state == SessionState::AWAITING_WALLET_UNLOCK ||
        session.state == SessionState::AWAITING_USER_SIGNATURE ||
        session.state == SessionState::AUTHORIZED;
    // An empty draft can resume preparation without granting payment authority.
    // Bound unsigned work must pass the same firewall as signing and release.
    ClientAuthorizationState authorization{ClientAuthorizationState::NONE};
    if (view.artifact == "none" && early_session && !view.recovery &&
        (!session.attempt_ids.empty() || !session.user_inputs.empty())) {
        if (summary_only) {
            if (!store.CheckClientSessionSummaryEvidence(session, error)) return false;
        } else if (view.attempt) {
            if (!store.GetClientAuthorizationState(session, *view.attempt, now, authorization, error)) return false;
        } else if (!store.ValidateUnsignedClientSession(session, error)) return false;
    }

    // A restored backup can predate a signature the user gave afterwards, so
    // local records cannot prove that a session still open at the restore
    // stayed unsigned. A session already closed in the backup could not be
    // signed later. Same-input recovery still defeats any such signature.
    bool restore_uncertain{false};
    if (!store.CheckClientRestoreUncertainty(session, restore_uncertain, error)) return false;
    if (restore_uncertain) view.authorization_may_exist = true;
    const bool local_cancelable = !summary_only && view.artifact == "user_psbt" &&
        session.pending_phase == PendingPhase::CLIENT_SIGNATURE_LOCAL &&
        store.CanAbandonLocalClientSignature(session.request_id);
    view.allowed_actions.push_back("refresh");
    if (!summary_only && !IsTerminal(session.state) && !view.recovery) {
        if (Params().GetChainType() == ChainType::REGTEST && !session.final_txid.IsNull() && !restore_uncertain) {
            ClientFeeReplacementReview review;
            std::string review_error;
            if (store.GetClientFeeReplacementReview(session.session_id, now, review, review_error)) {
                view.allowed_actions.push_back("replacement_status");
            }
        }
        if (view.artifact == "none" && early_session && !restore_uncertain) {
            // A closed attempt can only resume by selecting a successor.
            // Missing selection metadata must not hide a live exact retry
            // or prevent safe cancellation of a historical order.
            // Until the expiry worker runs, the quote can still say QUOTED.
            // Its longer signed retry window cannot extend unsigned work.
            const bool closed = authorization == ClientAuthorizationState::CLOSED_UNSIGNED ||
                (view.attempt && view.attempt->state == AttemptState::QUOTED &&
                 !IsPaymasterAuthorizationCurrent(std::min(view.attempt->quote_expires_at,
                                                           view.attempt->capacity_snapshot.expires_at), now));
            const bool can_close = view.attempt && session.state != SessionState::CREATED &&
                view.attempt->SigningOrder() == CollaborativeSigningOrder::USER_FIRST &&
                (view.attempt->state == AttemptState::CANDIDATE || view.attempt->state == AttemptState::QUOTED);
            bool another_provider{false};
            if (closed || can_close) {
                std::string order_error;
                const auto order = LoadClientPaymentOrder(store, session, order_error);
                another_provider = order && CanSelectAnotherProvider(*order, session, now);
            }
            if (!closed || another_provider) view.allowed_actions.push_back("resume");
            if (can_close && another_provider) view.allowed_actions.push_back("fallback");
        }
        if (local_cancelable ||
            (view.artifact == "none" && early_session && !restore_uncertain &&
             std::all_of(attempts.begin(), attempts.end(), IsUnsignedAttempt))) {
            view.allowed_actions.push_back("abandon_unsigned");
        }
        if (view.attempt && view.attempt->SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST) {
            if (view.has_retriable_final) {
                view.allowed_actions.push_back("publish");
            } else if (!restore_uncertain && authorization == ClientAuthorizationState::ACCEPTED_UNSIGNED) {
                switch (store.GetClientProviderFirstStep(session, *view.attempt, now)) {
                case ClientProviderFirstStep::AWAIT_RESPONSE:
                    view.allowed_actions.push_back("resume_provider_signature");
                    break;
                case ClientProviderFirstStep::UNLOCK_TO_PUBLISH:
                    view.allowed_actions.push_back("unlock_to_publish");
                    break;
                case ClientProviderFirstStep::PUBLISH:
                    view.allowed_actions.push_back("publish");
                    break;
                case ClientProviderFirstStep::UNAVAILABLE:
                    break;
                }
            }
        }
        if (view.attempt && view.artifact == "user_psbt" &&
            (view.attempt->retry_until <= 0 || now <= view.attempt->retry_until)) {
            view.allowed_actions.push_back("retry_same");
        } else if (view.has_retriable_final) {
            view.allowed_actions.push_back("retry_same");
        }
    }

    const bool resumable_recovery =
        view.recovery && !view.recovery->expired &&
        !IsTerminal(session.state);
    const bool recoverable_original =
        !view.recovery && view.attempt &&
        session.state == SessionState::PENDING_PROVIDER &&
        !view.attempt->commit_key.IsNull() &&
        !view.attempt->template_commitment.IsNull() &&
        ((view.attempt->state >= AttemptState::USER_SIGNED &&
          view.attempt->state <= AttemptState::MEMPOOL) ||
         view.attempt->state == AttemptState::AMBIGUOUS);
    if (!summary_only && !local_cancelable && (resumable_recovery || recoverable_original)) {
        bool replacement_authorized{false};
        if (recoverable_original &&
            !store.ClientHasFeeReplacement(view.attempt->commit_key, replacement_authorized, error)) return false;
        if (!replacement_authorized) view.allowed_actions.push_back("cancel_to_self");
    }

    view.requires_attention =
        restore_uncertain || session.state == SessionState::CONFLICTED ||
        (session.state == SessionState::FAILED &&
         view.authorization_may_exist) ||
        (view.artifact == "final_transaction" &&
         !view.has_retriable_final) ||
        (view.recovery && !IsTerminal(session.state));

    // Unsigned closure is proven here, not reconstructed from display fields.
    // Recheck the indexed authorization evidence with point reads; evidence
    // that contradicts the session record demands attention, not closure.
    // A recovery needs a signed original attempt, so the unsigned attempts
    // above already exclude one; the full recovery scan stays with release.
    if (!summary_only && session.state == SessionState::FAILED &&
        session.pending_phase == PendingPhase::NONE &&
        session.final_txid.IsNull() && session.recovery_txid.IsNull() &&
        !view.authorization_may_exist && !view.requires_attention &&
        view.artifact == "none" && !view.recovery && !view.provider_result &&
        std::all_of(attempts.begin(), attempts.end(), IsUnsignedAttempt) &&
        view.allowed_actions == std::vector<std::string>{"refresh"}) {
        if (store.CheckClientSessionSummaryEvidence(session, error)) {
            view.unsigned_closed = true;
        } else if (error == "PAYMASTER_UNSIGNED_CLIENT_AUTHORIZATION_MAY_EXIST") {
            error.clear();
            view.authorization_may_exist = true;
            view.requires_attention = true;
        } else {
            return false;
        }
    }
    return true;
}

ClientRecoveryResult CaptureClientSession(PaymasterStore& store, const PaymentSession& session, std::string_view action)
{
    ClientRecoveryResult result;
    std::string error;
    if (!LoadClientSessionView(store, session, GetTime(), result.view, error)) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    result.action = action;
    result.session = CaptureSessionPayment(session, &store);
    if (result.view.recipient_address && !result.session.to_address) result.session.to_address = result.view.recipient_address;
    return result;
}

ClientSessionPage ListClientSessionPage(CWallet& wallet, bool active_only,
    size_t limit, const std::string& after)
{
    if (limit == 0 || limit > 100 || (!after.empty() && !IsCanonicalRequestId(after)))
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_SESSION_PAGE_INVALID");
    LOCK(wallet.cs_wallet);
    PaymasterStore store{wallet};
    ClientSessionPage result;
    std::vector<PaymentSession> sessions;
    std::string error;
    if (!store.ListClientSessionsPage(after, limit, sessions, result.next, error))
        throw ApplicationError(ErrorKind::WALLET, error);
    for (auto& session : sessions) {
        if (active_only && (session.state == SessionState::CONFIRMED || session.state == SessionState::CANCELED_SAFE)) continue;
        ClientSessionView view;
        if (!LoadClientSessionView(store, session, GetTime(), view, error, /*summary_only=*/true))
            throw ApplicationError(ErrorKind::WALLET, error);
        if (active_only && !IsActiveClientSession(session, view)) continue;
        result.entries.push_back({std::move(session), std::move(view)});
    }
    return result;
}

bool IsActiveClientSession(const PaymentSession& session,
                           const ClientSessionView& view)
{
    if (session.state == SessionState::CONFIRMED ||
        session.state == SessionState::CANCELED_SAFE) {
        return false;
    }
    if (session.state == SessionState::FAILED &&
        !view.authorization_may_exist) {
        return false;
    }
    return true;
}

} // namespace wallet::paymaster_app
