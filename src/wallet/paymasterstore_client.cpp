// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Client sessions, reservations, Capacity snapshots, and fallback state. */

#include <wallet/paymasterstore.h>
#include <wallet/paymasterstore_internal.h>

#include <chainparams.h>
#include <digidollar/digidollar.h>
#include <digidollar/validation.h>
#include <hash.h>
#include <node/context.h>
#include <paymaster/client.h>
#include <paymaster/protocol.h>
#include <paymaster/psbt.h>
#include <paymaster/validation.h>
#include <paymaster/wire.h>
#include <random.h>
#include <streams.h>
#include <tinyformat.h>
#include <util/time.h>
#include <version.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterpsbt.h>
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

CreatePaymasterSessionResult PaymasterStore::CreateOrJoinSession(
    const std::string& request_id,
    const uint256& canonical_request_hash,
    DigiDollar::Paymaster::FeeMode requested_mode,
    int64_t now,
    DigiDollar::Paymaster::PaymentSession& session,
    std::string& error,
    const DigiDollar::Paymaster::ClientPaymentOrder* order)
{
    using namespace DigiDollar::Paymaster;
    error.clear();
    if (!IsCanonicalRequestId(request_id) || canonical_request_hash.IsNull()) {
        error = "PAYMASTER_INVALID_REQUEST";
        return CreatePaymasterSessionResult::CONFLICT;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    const auto session_status = batch.ReadPaymasterSessionWithStatus(request_id, session);
    if (session_status == DatabaseReadStatus::FOUND) {
        if (session.canonical_request_hash != canonical_request_hash || session.fee_mode_requested != requested_mode) {
            error = "PAYMASTER_REQUEST_ID_CONFLICT";
            return CreatePaymasterSessionResult::CONFLICT;
        }
        // Never invent a selection constraint for an existing legacy order.
        // Missing metadata remains unknown; exact signed replay is independent
        // of it, while choosing a new provider requires a current saved order.
        if (order && session.requested_amount.value > 0 && !IsTerminal(session.state)) {
            ClientPaymentOrder bound = *order;
            bound.session_id = session.session_id;
            if (!ValidateClientPaymentOrder(bound, session, nullptr, Params().GenesisBlock().GetHash(), error))
                return CreatePaymasterSessionResult::CONFLICT;
            ClientPaymentOrder saved;
            const auto order_status = batch.ReadPaymasterClientOrderWithStatus(request_id, saved);
            if ((order_status != DatabaseReadStatus::FOUND && order_status != DatabaseReadStatus::NOT_FOUND) ||
                (order_status == DatabaseReadStatus::FOUND && saved.version >= 2 &&
                 (saved.preferred_provider != bound.preferred_provider || saved.preferred_offer != bound.preferred_offer))) {
                error = "PAYMASTER_REQUEST_ID_CONFLICT";
                return CreatePaymasterSessionResult::CONFLICT;
            }
        }
        return CreatePaymasterSessionResult::JOINED;
    }
    if (session_status != DatabaseReadStatus::NOT_FOUND) {
        error = PersistedVersionError(
            "PaymentSession", session.version,
            PaymentSession::CURRENT_VERSION,
            "PAYMASTER_INVALID_PERSISTED_SESSION");
        return CreatePaymasterSessionResult::DATABASE_ERROR;
    }

    IdempotencyTombstone tombstone;
    const auto tombstone_status = batch.ReadPaymasterTombstoneWithStatus(request_id, tombstone);
    if (tombstone_status == DatabaseReadStatus::FOUND) {
        if (tombstone.canonical_request_hash != canonical_request_hash) {
            error = "PAYMASTER_REQUEST_ID_CONFLICT";
            return CreatePaymasterSessionResult::CONFLICT;
        }
        RestoreSessionFromTombstone(session, tombstone);
        return CreatePaymasterSessionResult::FINAL_TOMBSTONE;
    }
    if (tombstone_status != DatabaseReadStatus::NOT_FOUND) {
        error = PersistedVersionError(
            "IdempotencyTombstone", tombstone.version,
            IdempotencyTombstone::CURRENT_VERSION,
            "PAYMASTER_INVALID_PERSISTED_TOMBSTONE");
        return CreatePaymasterSessionResult::DATABASE_ERROR;
    }

    // Creation times are stored in whole seconds. A new session at or before
    // the restore horizon would be indistinguishable from a backup that
    // predates a signature. Leave no session, successor link or input hold.
    int64_t restored_at{0};
    if (!GetClientRestoredAt(restored_at, error)) return CreatePaymasterSessionResult::DATABASE_ERROR;
    if (restored_at > 0 && now <= restored_at) {
        error = "PAYMASTER_CLIENT_RESTORE_CLOCK_NOT_ADVANCED";
        return CreatePaymasterSessionResult::CONFLICT;
    }

    session = {};
    session.request_id = request_id;
    do {
        session.session_id = GetRandHash();
    } while (session.session_id.IsNull());
    session.canonical_request_hash = canonical_request_hash;
    session.fee_mode_requested = requested_mode;
    session.fee_mode_used = requested_mode;
    session.created_at = now;
    session.updated_at = now;
    std::optional<ClientPaymentOrder> bound_order;
    if (order) {
        bound_order = *order;
        bound_order->session_id = session.session_id;
        session.requested_amount = order->requested_amount;
        session.subtract_paymaster_fee_from_amount = order->subtract_fee;
        session.send_all_spendable_dd = order->send_all;
        if (!ValidateClientPaymentOrder(*bound_order, session, nullptr, Params().GenesisBlock().GetHash(), error))
            return CreatePaymasterSessionResult::CONFLICT;
        if (!order->previous_session_id.IsNull()) {
            PaymentSession previous;
            ProviderAttempt previous_attempt;
            ClientPaymentOrder previous_order;
            bool restore_uncertain{false};
            bool still_reserved{false};
            if (!GetSessionBySessionId(order->previous_session_id, previous) || previous.provider_side ||
                previous.state != SessionState::FAILED || previous.pending_phase != PendingPhase::NONE ||
                previous.attempt_ids.empty() ||
                !CheckClientRestoreUncertainty(previous, restore_uncertain, error) || restore_uncertain ||
                !RequireNoClientAuthorizationEvidence(batch, previous, error) ||
                !ClientSessionHasLiveReservations(previous, still_reserved, error) || still_reserved ||
                batch.ReadPaymasterAttemptWithStatus(previous.attempt_ids.back(), previous_attempt) != DatabaseReadStatus::FOUND ||
                previous_attempt.session_id != previous.session_id ||
                previous_attempt.SigningOrder() != CollaborativeSigningOrder::PROVIDER_FIRST ||
                previous_attempt.provider_id == order->preferred_provider ||
                batch.ReadPaymasterClientOrderWithStatus(previous.request_id, previous_order) != DatabaseReadStatus::FOUND ||
                !ValidateClientPaymentOrder(previous_order, previous, nullptr, Params().GenesisBlock().GetHash(), error) ||
                previous_order.SigningOrder() != CollaborativeSigningOrder::PROVIDER_FIRST ||
                previous_order.recipient_script != order->recipient_script || previous_order.batch_recipients != order->batch_recipients ||
                previous_order.privacy != order->privacy) {
                if (error.empty()) error = "PAYMASTER_REPLACEMENT_REQUIRES_CLOSED_ORDER_AND_NEW_PROVIDER";
                return CreatePaymasterSessionResult::CONFLICT;
            }
            DDCents previous_payment{previous_order.requested_amount};
            if (previous_order.subtract_fee) {
                PaymasterQuoteRequest request;
                PaymasterQuoteResponse quote;
                CollaborativePSBTTemplate trusted;
                if (!LoadAttemptAuthorizationArtifacts(previous_attempt, request, quote, trusted, error) ||
                    !ValidateClientAuthorizationManifest(previous_attempt.client_manifest, request.intent, quote.quote,
                                                         previous_attempt.capacity_snapshot, trusted, error)) {
                    if (error.empty()) error = "PAYMASTER_REPLACEMENT_RECIPIENT_AMOUNT_UNKNOWN";
                    return CreatePaymasterSessionResult::CONFLICT;
                }
                previous_payment = request.intent.recipient_amount;
            }
            if (previous_payment != order->requested_amount) {
                error = "PAYMASTER_REPLACEMENT_RECIPIENT_AMOUNT_MISMATCH";
                return CreatePaymasterSessionResult::CONFLICT;
            }
        }
    }

    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return CreatePaymasterSessionResult::DATABASE_ERROR;
    }
    if (!batch.WritePaymasterSession(session, false) ||
        !batch.WritePaymasterSessionId(session.session_id, request_id, false) ||
        (bound_order && !batch.WritePaymasterClientOrder(*bound_order))) {
        Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        return CreatePaymasterSessionResult::DATABASE_ERROR;
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return CreatePaymasterSessionResult::DATABASE_ERROR;
    }
    return CreatePaymasterSessionResult::CREATED;
}

DatabaseReadStatus PaymasterStore::GetClientPaymentOrderWithStatus(
    const std::string& request_id, ClientPaymentOrder& order) const
{
    LOCK(m_wallet.cs_wallet);
    return WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterClientOrderWithStatus(request_id, order);
}

bool PaymasterStore::BindClientPaymentOrder(
    const std::string& request_id,
    DDCents requested_amount,
    bool subtract_paymaster_fee_from_amount,
    bool send_all_spendable_dd,
    std::string& error)
{
    error.clear();
    if (!IsCanonicalRequestId(request_id) || requested_amount.value <= 0 ||
        requested_amount.value > MAX_DD_OUTPUT_CENTS ||
        (send_all_spendable_dd && !subtract_paymaster_fee_from_amount)) {
        error = "PAYMASTER_INVALID_CLIENT_PAYMENT_ORDER";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    if (!batch.ReadPaymasterSession(request_id, session)) {
        error = batch.HasPaymasterSession(request_id)
                    ? PersistedVersionError(
                          "PaymentSession", session.version,
                          PaymentSession::CURRENT_VERSION,
                          "PAYMASTER_INVALID_PERSISTED_SESSION")
                    : "PAYMASTER_SESSION_NOT_FOUND";
        return false;
    }
    if (session.provider_side) {
        error = "PAYMASTER_SESSION_NOT_FOUND";
        return false;
    }
    const bool already_bound = session.requested_amount.value != 0;
    if (already_bound) {
        if (session.requested_amount != requested_amount ||
            session.subtract_paymaster_fee_from_amount !=
                subtract_paymaster_fee_from_amount ||
            session.send_all_spendable_dd != send_all_spendable_dd) {
            error = "PAYMASTER_PERSISTED_CLIENT_ORDER_CONFLICT";
            return false;
        }
        return true;
    }
    // Current sessions bind the local payment order before any attempt is
    // created. Never reconstruct missing authority after an attempt exists.
    if (!session.attempt_ids.empty()) {
        error = "PAYMASTER_PERSISTED_CLIENT_ORDER_CONFLICT";
        return false;
    }
    session.requested_amount = requested_amount;
    session.subtract_paymaster_fee_from_amount =
        subtract_paymaster_fee_from_amount;
    session.send_all_spendable_dd = send_all_spendable_dd;
    session.updated_at = std::max(session.updated_at, GetTime());
    if (!batch.WritePaymasterSession(session)) {
        error = "PAYMASTER_DATABASE_WRITE";
        return false;
    }
    return true;
}

bool PaymasterStore::GetSessionByRequestId(const std::string& request_id, PaymentSession& session) const
{
    return GetSessionByRequestIdWithStatus(request_id, session) == DatabaseReadStatus::FOUND;
}

DatabaseReadStatus PaymasterStore::GetSessionByRequestIdWithStatus(
    const std::string& request_id, PaymentSession& session) const
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    // Callers may pass session.request_id while reloading that same session.
    const std::string key{request_id};
    const DatabaseReadStatus session_status =
        batch.ReadPaymasterSessionWithStatus(key, session);
    if (session_status != DatabaseReadStatus::NOT_FOUND) return session_status;
    IdempotencyTombstone tombstone;
    const auto tombstone_status = batch.ReadPaymasterTombstoneWithStatus(key, tombstone);
    if (tombstone_status != DatabaseReadStatus::FOUND) return tombstone_status;
    session = {};
    RestoreSessionFromTombstone(session, tombstone);
    return DatabaseReadStatus::FOUND;
}

bool PaymasterStore::IsPrunedClientSession(const PaymentSession& session, std::string& error) const
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession live;
    IdempotencyTombstone tombstone;
    if (session.provider_side || session.created_at != 0 || session.updated_at != 0 ||
        session.canonical_request_hash.IsNull() ||
        !session.attempt_ids.empty() || !session.user_inputs.empty() ||
        batch.ReadPaymasterSessionWithStatus(session.request_id, live) != DatabaseReadStatus::NOT_FOUND ||
        batch.ReadPaymasterTombstoneWithStatus(session.request_id, tombstone) != DatabaseReadStatus::FOUND ||
        tombstone.session_id != session.session_id ||
        tombstone.canonical_request_hash != session.canonical_request_hash ||
        tombstone.fee_mode_requested != session.fee_mode_requested ||
        tombstone.fee_mode_used != session.fee_mode_used ||
        tombstone.requested_amount != session.requested_amount ||
        tombstone.subtract_paymaster_fee_from_amount != session.subtract_paymaster_fee_from_amount ||
        tombstone.send_all_spendable_dd != session.send_all_spendable_dd ||
        session.pending_phase != PendingPhase::NONE ||
        tombstone.final_state != session.state ||
        tombstone.final_txid != (session.state == SessionState::CANCELED_SAFE ? session.recovery_txid : session.final_txid)) {
        error = "PAYMASTER_PRUNED_SESSION_BINDING_MISMATCH";
        return false;
    }
    error.clear();
    return true;
}

bool PaymasterStore::GetSessionBySessionId(const uint256& session_id, PaymentSession& session) const
{
    return GetSessionBySessionIdWithStatus(session_id, session) == DatabaseReadStatus::FOUND;
}

DatabaseReadStatus PaymasterStore::GetSessionBySessionIdWithStatus(
    const uint256& session_id, PaymentSession& session) const
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    std::string request_id;
    const auto index_status = batch.ReadPaymasterSessionIdWithStatus(session_id, request_id);
    if (index_status != DatabaseReadStatus::FOUND) return index_status;
    const auto session_status = GetSessionByRequestIdWithStatus(request_id, session);
    // An index pointing to a missing or different session is damaged state,
    // never evidence that the requested payment was not created.
    if (session_status == DatabaseReadStatus::NOT_FOUND ||
        (session_status == DatabaseReadStatus::FOUND && session.session_id != session_id)) {
        return DatabaseReadStatus::READ_ERROR;
    }
    return session_status;
}

bool PaymasterStore::ListClientSessions(
    std::vector<PaymentSession>& sessions,
    std::string& error) const
{
    sessions.clear();
    error.clear();
    LOCK(m_wallet.cs_wallet);
    if (!WalletBatch{m_wallet.GetDatabase()}.ListPaymasterSessions(sessions)) {
        error = "PAYMASTER_SESSION_DATABASE_READ";
        return false;
    }
    sessions.erase(
        std::remove_if(sessions.begin(), sessions.end(),
                       [](const PaymentSession& session) {
                           return session.provider_side;
                       }),
        sessions.end());
    return true;
}

bool PaymasterStore::ListClientSessionsPage(const std::string& after, size_t maximum_rows,
    std::vector<PaymentSession>& sessions, std::string& next, std::string& error) const
{
    LOCK(m_wallet.cs_wallet);
    error.clear();
    if (!WalletBatch{m_wallet.GetDatabase()}.ListPaymasterSessionsPage(after, maximum_rows,
            8192 * maximum_rows, sessions, next)) {
        error = "PAYMASTER_SESSION_DATABASE_READ";
        return false;
    }
    sessions.erase(std::remove_if(sessions.begin(), sessions.end(),
        [](const auto& session) { return session.provider_side; }), sessions.end());
    return true;
}

bool PaymasterStore::ValidateUnsignedClientSession(
    const PaymentSession& session, std::string& error) const
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession current;
    if (batch.ReadPaymasterSessionWithStatus(session.request_id, current) != DatabaseReadStatus::FOUND ||
        CanonicalBytes(current) != CanonicalBytes(session)) {
        error = "PAYMASTER_ATTEMPT_SESSION_CONFLICT";
        return false;
    }
    return RequireNoClientAuthorizationEvidence(batch, current, error);
}

bool PaymasterStore::CheckClientSessionSummaryEvidence(const PaymentSession& session, std::string& error) const
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession current;
    if (batch.ReadPaymasterSessionWithStatus(session.request_id, current) != DatabaseReadStatus::FOUND ||
        CanonicalBytes(current) != CanonicalBytes(session)) {
        error = "PAYMASTER_ATTEMPT_SESSION_CONFLICT";
        return false;
    }
    return CheckIndexedClientAuthorizationEvidence(batch, current, error);
}

bool PaymasterStore::GetClientRestoredAt(int64_t& restored_at, std::string& error) const
{
    return ReadPaymasterClientRestoredAt(m_wallet.GetDatabase(), restored_at, error);
}

bool PaymasterStore::CheckClientRestoreUncertainty(const PaymentSession& session, bool& uncertain, std::string& error) const
{
    int64_t restored_at{0};
    if (!GetClientRestoredAt(restored_at, error)) return false;
    uncertain = restored_at > 0 && session.created_at <= restored_at &&
        !(IsTerminal(session.state) && session.updated_at < restored_at);
    return true;
}

bool PaymasterStore::GetClientAuthorizationState(
    const PaymentSession& session, const ProviderAttempt& attempt, int64_t now,
    ClientAuthorizationState& state, std::string& error) const
{
    LOCK(m_wallet.cs_wallet);
    error.clear();
    state = ClientAuthorizationState::NONE;
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession current;
    ProviderAttempt saved;
    if (session.provider_side ||
        batch.ReadPaymasterSessionWithStatus(session.request_id, current) != DatabaseReadStatus::FOUND ||
        CanonicalBytes(current) != CanonicalBytes(session) ||
        batch.ReadPaymasterAttemptWithStatus(attempt.attempt_id, saved) != DatabaseReadStatus::FOUND ||
        CanonicalBytes(saved) != CanonicalBytes(attempt) || attempt.session_id != session.session_id ||
        std::find(session.attempt_ids.begin(), session.attempt_ids.end(), attempt.attempt_id) == session.attempt_ids.end()) {
        error = "PAYMASTER_ATTEMPT_SESSION_CONFLICT";
        return false;
    }
    const bool accepted = !attempt.accepted_client_manifest_id.IsNull() || attempt.client_manifest_accepted_at != 0;
    const bool signed_artifact = !attempt.user_signed_psbt.empty() || !attempt.final_transaction.empty() ||
        !attempt.final_txid.IsNull() || attempt.provider_signed_at != 0 || !attempt.provider_signed_result.empty() ||
        (attempt.state >= AttemptState::USER_SIGNED && attempt.state <= AttemptState::MEMPOOL) ||
        attempt.state == AttemptState::AMBIGUOUS || attempt.state == AttemptState::CONFLICTED;
    if (accepted || signed_artifact) {
        PaymasterQuoteRequest request;
        PaymasterQuoteResponse response;
        CollaborativePSBTTemplate trusted;
        if (!HasAcceptedClientManifest(attempt, now) || attempt.client_manifest_accepted_at > session.updated_at ||
            !DecodePaymasterAuthorizationArtifacts(attempt, request, response, trusted, error) ||
            !ValidateClientAuthorizationManifest(attempt.client_manifest, request.intent, response.quote,
                attempt.capacity_snapshot, trusted, error)) {
            if (error.empty()) error = "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED";
            return false;
        }
    }
    if (signed_artifact) {
        state = !attempt.final_transaction.empty() ? ClientAuthorizationState::FINAL : ClientAuthorizationState::SIGNED;
        return true;
    }
    // State labels and accepted terms cannot hide independent user/recovery
    // authority. Every unsigned classification uses the same complete proof.
    if (!RequireNoClientAuthorizationEvidence(batch, current, error)) return false;
    const bool expired_unsigned = accepted && attempt.state == AttemptState::QUOTED &&
        !IsPaymasterAuthorizationCurrent(attempt.client_manifest.expires_at, now);
    if (attempt.state == AttemptState::REJECTED || attempt.state == AttemptState::QUOTE_EXPIRED || expired_unsigned) {
        if (accepted) {
            ClientFeeLedger fees;
            const auto status = batch.ReadPaymasterClientFeeLedgerWithStatus(fees);
            const auto fee = std::find_if(fees.reservations.begin(), fees.reservations.end(),
                [&](const auto& entry) { return entry.commit_key == attempt.commit_key; });
            if ((status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) ||
                (status == DatabaseReadStatus::FOUND &&
                 (fee == fees.reservations.end() || fee->service_fee != attempt.client_manifest.service_fee ||
                  (fee->state != BudgetReservationState::RELEASED &&
                   !((attempt.state == AttemptState::QUOTE_EXPIRED || expired_unsigned) && fee->state == BudgetReservationState::RESERVED)))) ||
                (status == DatabaseReadStatus::NOT_FOUND && attempt.client_manifest.service_fee.value != 0)) {
                error = "PAYMASTER_CLIENT_FEE_PREAUTHORIZATION_MISSING";
                return false;
            }
        }
        state = ClientAuthorizationState::CLOSED_UNSIGNED;
        return true;
    }
    if (attempt.state != AttemptState::CANDIDATE && attempt.state != AttemptState::QUOTED) {
        error = "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED";
        return false;
    }
    if (accepted) state = ClientAuthorizationState::ACCEPTED_UNSIGNED;
    return true;
}

bool PaymasterStore::ClientSessionHasLiveReservations(
    const PaymentSession& session,
    bool& has_live_reservations,
    std::string& error, bool summary_only) const
{
    has_live_reservations = false;
    error.clear();
    if (session.provider_side || !IsCanonicalRequestId(session.request_id) ||
        session.session_id.IsNull()) {
        error = "PAYMASTER_CLIENT_SESSION_REQUIRED";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    // AbandonUnsignedClientSession preserves historical input bindings after
    // atomically releasing them. A later request may legitimately reserve the
    // same unspent inputs. Prove the old request is unsigned and terminal before
    // treating another validated owner's reservation as unrelated history.
    const auto released_unsigned_session = [&] {
        if ((session.state != SessionState::FAILED &&
             session.state != SessionState::CANCELED_SAFE &&
             session.state != SessionState::CONFLICTED) ||
            !session.final_txid.IsNull() || !session.recovery_txid.IsNull()) {
            return false;
        }
        // Terminal failed/canceled/conflicted sessions are durable history. A
        // stale pending-phase bit can survive a restart or a cancelled RPC flow
        // without indicating any active authorization risk; it must not keep an
        // otherwise released reservation pinned forever.
        std::string release_error;
        return RequireNoClientAuthorizationEvidence(batch, session, release_error);
    };
    bool release_checked{false};
    bool released_unsigned{false};
    for (const COutPoint& outpoint : session.user_inputs) {
        InputReservation reservation;
        const DatabaseReadStatus status =
            batch.ReadPaymasterReservationWithStatus(outpoint, reservation);
        if (status == DatabaseReadStatus::NOT_FOUND) continue;
        if (status != DatabaseReadStatus::FOUND) {
            error = "PAYMASTER_RESERVATION_DATABASE_READ";
            return false;
        }
        if (reservation.outpoint != outpoint || reservation.role != ReservationRole::USER_DD) {
            error = "PAYMASTER_RESERVATION_SESSION_CONFLICT";
            return false;
        }
        if (reservation.request_id == session.request_id && reservation.session_id == session.session_id) {
            has_live_reservations = true;
            continue;
        }
        if (summary_only) {
            // A list page cannot perform the global proof needed to dismiss
            // reused inputs as harmless history. Keep this entry visible for
            // detailed inspection; this observation grants no release action.
            has_live_reservations = true;
            continue;
        }
        if (!release_checked) {
            release_checked = true;
            released_unsigned = released_unsigned_session();
        }
        PaymentSession owner;
        std::string indexed_owner;
        if (!released_unsigned || reservation.request_id == session.request_id || reservation.session_id == session.session_id ||
            batch.ReadPaymasterSessionWithStatus(reservation.request_id, owner) != DatabaseReadStatus::FOUND ||
            owner.provider_side || owner.request_id != reservation.request_id || owner.session_id != reservation.session_id ||
            std::find(owner.user_inputs.begin(), owner.user_inputs.end(), outpoint) == owner.user_inputs.end() ||
            batch.ReadPaymasterSessionIdWithStatus(owner.session_id, indexed_owner) != DatabaseReadStatus::FOUND || indexed_owner != owner.request_id) {
            error = "PAYMASTER_RESERVATION_SESSION_CONFLICT";
            return false;
        }
        // Terminal owners can still hold reservations until reconciliation at
        // the safety depth. Their validated ownership is unrelated to this
        // released unsigned history; never erase, unlock or reassign the input.
    }
    return true;
}

bool PaymasterStore::TransitionSession(const std::string& request_id, SessionState state,
                                       PendingPhase phase, const uint256& final_txid,
                                       int64_t now, std::string& error)
{
    error.clear();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    if (!batch.ReadPaymasterSession(request_id, session)) {
        error = "PAYMASTER_SESSION_NOT_FOUND";
        return false;
    }
    // Applied to the local copy; nothing persists unless every check passes.
    if (!ApplyState(session, state, StateRule::WORKFLOW)) {
        error = "PAYMASTER_INVALID_SESSION_TRANSITION";
        return false;
    }
    if (phase == PendingPhase::CLIENT_SIGNATURE_LOCAL ||
        (state == SessionState::PENDING_PROVIDER) != (phase != PendingPhase::NONE)) {
        error = "PAYMASTER_INVALID_PENDING_PHASE";
        return false;
    }
    if (!session.final_txid.IsNull() && !final_txid.IsNull() && session.final_txid != final_txid) {
        error = "PAYMASTER_FINAL_TX_CONFLICT";
        return false;
    }

    const bool authorization_risk = HasAuthorizationRisk(state);
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    session.pending_phase = phase;
    session.updated_at = now;
    if (!final_txid.IsNull()) session.final_txid = final_txid;
    if (!batch.WritePaymasterSession(session)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (authorization_risk && !session.provider_side) {
        for (const auto& outpoint : session.user_inputs) {
            InputReservation reservation;
            if (!batch.ReadPaymasterReservation(outpoint, reservation)) {
                return Abort(batch, error, "PAYMASTER_RESERVATION_MISSING");
            }
            reservation.authorization_may_exist = true;
            if (!batch.WritePaymasterReservation(reservation)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
        }
    }
    return CommitWithPaymasterAuthorizationProtection(m_wallet, batch, authorization_risk, error);
}

bool PaymasterStore::PreparePaymentIntent(const std::string& request_id,
                                          ProviderAttempt attempt,
                                          int64_t now,
                                          std::string& error)
{
    error.clear();
    PaymentIntent intent;
    if (!DecodeUnsignedIntent(attempt.unsigned_intent, intent, now, attempt.SigningOrder(), error)) return false;
    if (!ProviderAttempt::SupportsVersion(attempt.version) || attempt.attempt_id.IsNull() ||
        attempt.provider_id != intent.provider_id || attempt.state != AttemptState::CANDIDATE ||
        attempt.created_at <= 0 || attempt.created_at > now ||
        attempt.updated_at != attempt.created_at || attempt.client_nonce != intent.client_nonce ||
        !attempt.intent_hash.IsNull() || !attempt.commit_key.IsNull() ||
        !attempt.quote_id.IsNull() || !attempt.unsigned_txid.IsNull() ||
        !attempt.template_commitment.IsNull() || !attempt.capacity_request.empty() ||
        !attempt.capacity_snapshot.snapshot_id.IsNull() || !attempt.quote_request.empty() ||
        !attempt.client_manifest.manifest_id.IsNull() ||
        !attempt.provider_manifest.manifest_id.IsNull() ||
        !attempt.accepted_client_manifest_id.IsNull() ||
        attempt.client_manifest_accepted_at != 0 ||
        attempt.provider_signed_at != 0 ||
        !attempt.provider_signed_result.empty() ||
        !attempt.capacity_proof_claim_candidate.empty() ||
        !attempt.quote_response_claim_candidate.empty() ||
        !attempt.signed_quote.empty() || !attempt.unsigned_transaction.empty() ||
        !attempt.unsigned_psbt.empty() || !attempt.input_roles.empty() ||
        !attempt.user_signed_psbt.empty() || !attempt.final_transaction.empty() ||
        !attempt.final_txid.IsNull() || attempt.quote_expires_at != 0 || attempt.retry_until != 0) {
        error = "PAYMASTER_INVALID_INTENT_ATTEMPT";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    if (!batch.ReadPaymasterSession(request_id, session)) {
        error = "PAYMASTER_SESSION_NOT_FOUND";
        return false;
    }
    if (session.provider_side ||
        intent.request_id != request_id || intent.session_id != session.session_id ||
        intent.canonical_request_hash != session.canonical_request_hash ||
        intent.requested_fee_mode != session.fee_mode_requested ||
        intent.privacy_profile != attempt.privacy_profile ||
        (!attempt.session_id.IsNull() && attempt.session_id != session.session_id)) {
        error = "PAYMASTER_INTENT_SESSION_CONFLICT";
        return false;
    }
    // A wallet can also have been backed up between creation and reservation.
    bool uncertain{false};
    if (!CheckClientRestoreUncertainty(session, uncertain, error)) return false;
    if (uncertain) {
        error = "PAYMASTER_CLIENT_RESTORE_AUTHORIZATION_UNCERTAIN";
        return false;
    }
    attempt.session_id = session.session_id;
    ClientPaymentOrder order;
    const auto status{batch.ReadPaymasterClientOrderWithStatus(request_id, order)};
    if ((status == DatabaseReadStatus::FOUND &&
         (order.SigningOrder() != attempt.SigningOrder() ||
          !ValidateClientPaymentOrder(order, session, &intent, Params().GenesisBlock().GetHash(), error))) ||
        (status != DatabaseReadStatus::FOUND &&
         (status != DatabaseReadStatus::NOT_FOUND || attempt.version == ProviderAttempt::PROVIDER_FIRST_VERSION))) {
        if (error.empty()) error = "PAYMASTER_PERSISTED_CLIENT_ORDER_CONFLICT";
        return false;
    }

    ProviderAttempt existing_attempt;
    if (batch.ReadPaymasterAttempt(attempt.attempt_id, existing_attempt)) {
        if (existing_attempt.version == attempt.version && existing_attempt.session_id == attempt.session_id &&
            existing_attempt.provider_id == attempt.provider_id &&
            existing_attempt.client_nonce == attempt.client_nonce &&
            existing_attempt.unsigned_intent == attempt.unsigned_intent &&
            session.user_inputs == intent.user_dd_inputs &&
            session.fee_mode_used == FeeMode::PAYMASTER) {
            return true;
        }
        error = "PAYMASTER_ATTEMPT_ID_CONFLICT";
        return false;
    }
    const bool initial_reservation = session.state == SessionState::CREATED &&
                                     session.attempt_ids.empty();
    bool reuse_reservation = session.state == SessionState::INPUTS_RESERVED &&
                             session.user_inputs == intent.user_dd_inputs &&
                             session.fee_mode_used == FeeMode::PAYMASTER;
    if (reuse_reservation && !session.attempt_ids.empty()) {
        if (status == DatabaseReadStatus::FOUND && !CanSelectAnotherProvider(order, session, now)) {
            error = "PAYMASTER_CLIENT_SELECTION_REVIEW_REQUIRED";
            return false;
        }
        ProviderAttempt previous;
        reuse_reservation = batch.ReadPaymasterAttempt(session.attempt_ids.back(), previous) &&
                            (previous.state == AttemptState::REJECTED ||
                             previous.state == AttemptState::QUOTE_EXPIRED) &&
                            previous.user_signed_psbt.empty() &&
                            previous.final_transaction.empty() &&
                            previous.final_txid.IsNull();
    }
    if (!initial_reservation && !reuse_reservation) {
        error = "PAYMASTER_SESSION_INPUT_CONFLICT";
        return false;
    }

    std::vector<InputReservation> reservations;
    for (const COutPoint& outpoint : intent.user_dd_inputs) {
        InputReservation occupied;
        const bool is_occupied = batch.ReadPaymasterReservation(outpoint, occupied);
        const bool ours = is_occupied && occupied.session_id == session.session_id &&
                          occupied.role == ReservationRole::USER_DD;
        if ((is_occupied && !ours) || m_wallet.IsManuallyLockedCoin(outpoint) ||
            (!ours && IsPaymasterInputReserved(m_wallet, outpoint))) {
            error = "PAYMASTER_INPUT_ALREADY_RESERVED";
            return false;
        }
        if (!ours) {
            reservations.push_back({InputReservation::CURRENT_VERSION, outpoint, request_id,
                                    session.session_id, ReservationRole::USER_DD, false, now});
        }
    }

    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    for (const InputReservation& reservation : reservations) {
        if (!batch.WritePaymasterReservation(reservation, false) ||
            !batch.WritePaymasterLockedUTXO(reservation.outpoint)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
    }
    if (!batch.WritePaymasterAttempt(attempt, false)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (initial_reservation) session.user_inputs = intent.user_dd_inputs;
    session.attempt_ids.push_back(attempt.attempt_id);
    session.fee_mode_used = FeeMode::PAYMASTER;
    if (!ApplyState(session, SessionState::INPUTS_RESERVED, StateRule::WORKFLOW)) {
        return Abort(batch, error, "PAYMASTER_INVALID_SESSION_TRANSITION");
    }
    session.updated_at = now;
    if (!batch.WritePaymasterSession(session)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    for (const InputReservation& reservation : reservations)
        m_wallet.LockPaymasterCoin(reservation.outpoint);
    return true;
}

bool PaymasterStore::PrepareCapacityRequest(
    const std::string& request_id,
    const uint256& attempt_id,
    const std::vector<unsigned char>& capacity_request,
    int64_t now,
    std::string& error)
{
    error.clear();
    if (attempt_id.IsNull() || capacity_request.empty() ||
        capacity_request.size() > MAX_DIRECT_MESSAGE_BYTES || now <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_REQUEST";
        return false;
    }
    PaymasterCapacityRequest decoded;
    try {
        CDataStream stream{capacity_request, SER_NETWORK, ::PROTOCOL_VERSION};
        stream >> decoded;
        if (!stream.empty()) throw std::ios_base::failure("trailing capacity request");
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_CAPACITY_REQUEST_ENCODING";
        return false;
    }
    CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
    canonical << decoded;
    const auto canonical_bytes = MakeUCharSpan(canonical);
    if (!std::equal(canonical_bytes.begin(), canonical_bytes.end(),
                    capacity_request.begin(), capacity_request.end()) ||
        !ValidateCapacityRequestEnvelope(decoded, decoded.genesis_hash, now,
                                         SigningOrderForDirectVersion(decoded.version), error)) {
        if (error.empty()) error = "PAYMASTER_CAPACITY_REQUEST_NONCANONICAL";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    if (!batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.session_id != session.session_id) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }
    PaymentIntent intent;
    std::string intent_error;
    if (!DecodeUnsignedIntent(attempt.unsigned_intent, intent, attempt.created_at, attempt.SigningOrder(),
                              intent_error)) {
        error = "PAYMASTER_PERSISTED_INTENT_CORRUPT";
        return false;
    }
    if (attempt.state != AttemptState::CANDIDATE || !attempt.quote_request.empty() ||
        !DirectVersionMatchesSigningOrder(decoded.version, attempt.SigningOrder()) ||
        !attempt.user_signed_psbt.empty() || !attempt.final_transaction.empty() ||
        !attempt.capacity_snapshot.snapshot_id.IsNull() ||
        decoded.request_id != request_id || decoded.session_id != session.session_id ||
        decoded.provider_id != attempt.provider_id ||
        decoded.client_nonce != attempt.client_nonce ||
        decoded.genesis_hash != intent.genesis_hash ||
        decoded.funding_model != intent.funding_model ||
        (intent.funding_model == FundingModel::SPONSORED &&
         decoded.requires_carrier) ||
        decoded.expires_at > intent.expires_at) {
        error = "PAYMASTER_CAPACITY_REQUEST_BINDING_MISMATCH";
        return false;
    }
    if (!attempt.capacity_request.empty()) {
        if (attempt.capacity_request == capacity_request) return true;
        error = "PAYMASTER_CAPACITY_REQUEST_CONFLICT";
        return false;
    }
    attempt.capacity_request = capacity_request;
    attempt.updated_at = std::max(attempt.updated_at, now);
    session.updated_at = std::max(session.updated_at, now);
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterAttempt(attempt) || !batch.WritePaymasterSession(session)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool PaymasterStore::CommitValidatedCapacitySnapshot(
    const std::string& request_id,
    const uint256& attempt_id,
    ValidatedCapacitySnapshot snapshot,
    int64_t now,
    std::string& error)
{
    error.clear();
    if (attempt_id.IsNull() || snapshot.version != ValidatedCapacitySnapshot::CURRENT_VERSION ||
        snapshot.snapshot_id.IsNull() || snapshot.resource_commitment.IsNull() ||
        snapshot.capacity_proof.empty() || snapshot.validated_at != now || now <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_SNAPSHOT";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    if (!batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.session_id != session.session_id || attempt.capacity_request.empty()) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }
    PaymasterCapacityRequest capacity_request;
    PaymasterCapacityProof proof;
    try {
        CDataStream request_stream{attempt.capacity_request, SER_NETWORK, ::PROTOCOL_VERSION};
        CDataStream proof_stream{snapshot.capacity_proof, SER_NETWORK, ::PROTOCOL_VERSION};
        request_stream >> capacity_request;
        proof_stream >> proof;
        if (!request_stream.empty() || !proof_stream.empty()) {
            throw std::ios_base::failure("trailing capacity data");
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_CAPACITY_SNAPSHOT_ENCODING";
        return false;
    }
    CDataStream canonical_proof{SER_NETWORK, ::PROTOCOL_VERSION};
    canonical_proof << proof;
    const auto proof_bytes = MakeUCharSpan(canonical_proof);
    if (!std::equal(proof_bytes.begin(), proof_bytes.end(),
                    snapshot.capacity_proof.begin(), snapshot.capacity_proof.end()) ||
        !ValidateCapacityProofEnvelope(proof, capacity_request, now, attempt.SigningOrder(), error) ||
        !attempt.provider_identity_key.IsFullyValid() ||
        GetPaymasterId(attempt.provider_identity_key) != proof.provider_id ||
        !attempt.provider_identity_key.VerifySchnorr(
            GetCapacityProofSignatureHash(proof), proof.identity_signature)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CAPACITY_SNAPSHOT";
        return false;
    }
    snapshot.session_id = session.session_id;
    snapshot.attempt_id = attempt.attempt_id;
    if (snapshot.snapshot_id != proof.snapshot_id ||
        snapshot.resource_commitment != GetCapacityResourceCommitment(proof) ||
        snapshot.provider_id != proof.provider_id ||
        snapshot.provider_id != attempt.provider_id ||
        snapshot.client_nonce != proof.client_nonce ||
        snapshot.client_nonce != attempt.client_nonce ||
        snapshot.funding_model != proof.funding_model ||
        snapshot.funding_model != capacity_request.funding_model ||
        snapshot.requires_carrier != proof.requires_carrier ||
        snapshot.requires_carrier != capacity_request.requires_carrier ||
        snapshot.request_hash != Hash(attempt.capacity_request) ||
        snapshot.created_at != proof.created_at || snapshot.expires_at != proof.expires_at ||
        snapshot.expires_at <= now) {
        error = "PAYMASTER_CAPACITY_SNAPSHOT_BINDING_MISMATCH";
        return false;
    }
    PaymasterCapacityRequest authoritative_request;
    if (!attempt.capacity_proof_claim_candidate.empty() &&
        (!ValidatePersistedCapacityRequestAuthority(
             session, attempt, authoritative_request, error) ||
         !ValidatePersistedCapacityClaimCandidate(
             attempt.capacity_proof_claim_candidate, authoritative_request,
             attempt.provider_identity_key,
             "PAYMASTER_PERSISTED_CAPACITY_CLAIM_CANDIDATE_CORRUPT",
             error))) {
        return false;
    }
    if (!attempt.capacity_snapshot.snapshot_id.IsNull()) {
        if (SameCapacitySnapshot(attempt.capacity_snapshot, snapshot)) return true;
        std::string evidence_error;
        if (RecordCapacityEquivocationLocked(
                batch, capacity_request, attempt.provider_identity_key,
                attempt.capacity_snapshot.capacity_proof,
                snapshot.capacity_proof, snapshot.request_hash, now,
                evidence_error)) {
            error = std::move(evidence_error);
            return false;
        }
        if (!evidence_error.empty()) {
            error = std::move(evidence_error);
            return false;
        }
        error = "PAYMASTER_CAPACITY_EQUIVOCATION";
        return false;
    }

    if (attempt.capacity_proof_claim_candidate.empty()) {
        error = "PAYMASTER_CAPACITY_CLAIM_CANDIDATE_MISSING";
        return false;
    }
    CapacitySnapshotMutation capacity_mutation;
    if (!PrepareCapacitySnapshotMutation(batch, capacity_request, attempt.provider_identity_key,
            attempt.capacity_proof_claim_candidate, snapshot, proof, now, capacity_mutation, error)) return false;

    attempt.capacity_snapshot = snapshot;
    attempt.updated_at = std::max(attempt.updated_at, now);
    session.updated_at = std::max(session.updated_at, now);
    if (!BeginCapacitySnapshotMutation(batch, snapshot, capacity_mutation, error)) return false;
    if (!batch.WritePaymasterAttempt(attempt) || !batch.WritePaymasterSession(session)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool PaymasterStore::RecordCapacityEquivocation(
    const uint256& attempt_id,
    const std::vector<unsigned char>& conflicting_capacity_proof,
    int64_t observed_at,
    std::string& error)
{
    error.clear();
    if (attempt_id.IsNull() || conflicting_capacity_proof.empty() ||
        observed_at <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderAttempt attempt;
    std::string request_id;
    PaymentSession session;
    if (!batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        !batch.ReadPaymasterSessionId(attempt.session_id, request_id) ||
        !batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        std::find(session.attempt_ids.begin(), session.attempt_ids.end(),
                  attempt_id) == session.attempt_ids.end() ||
        attempt.capacity_snapshot.capacity_proof.empty()) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }

    PaymasterCapacityRequest request;
    if (!ValidatePersistedCapacityRequestAuthority(
            session, attempt, request, error)) {
        return false;
    }
    PaymasterCapacityProof persisted_proof;
    if (!VerifyCapacityEvidenceArtifact(
            attempt.capacity_snapshot.capacity_proof, request,
            attempt.provider_identity_key, persisted_proof)) {
        error = "PAYMASTER_PERSISTED_CAPACITY_SNAPSHOT_CORRUPT";
        return false;
    }
    if (!RecordCapacityEquivocationLocked(
            batch, request, attempt.provider_identity_key,
            attempt.capacity_snapshot.capacity_proof,
            conflicting_capacity_proof, Hash(attempt.capacity_request),
            observed_at, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION";
        return false;
    }
    error.clear();
    return true;
}

bool PaymasterStore::RecordPendingCapacityEquivocation(
    const uint256& attempt_id,
    const std::vector<unsigned char>& first_capacity_proof,
    const std::vector<unsigned char>& conflicting_capacity_proof,
    int64_t observed_at,
    std::string& error)
{
    error.clear();
    if (attempt_id.IsNull() || first_capacity_proof.empty() ||
        conflicting_capacity_proof.empty() || observed_at <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderAttempt attempt;
    std::string request_id;
    PaymentSession session;
    const ValidatedCapacitySnapshot empty_snapshot;
    if (!batch.ReadPaymasterAttempt(attempt_id, attempt)) {
        error = batch.HasPaymasterAttempt(attempt_id)
                    ? PersistedVersionError(
                          "ProviderAttempt", attempt.version,
                          ProviderAttempt::CURRENT_VERSION,
                          "PAYMASTER_INVALID_PERSISTED_ATTEMPT")
                    : "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }
    if (attempt.attempt_id != attempt_id ||
        !batch.ReadPaymasterSessionId(attempt.session_id, request_id) ||
        !batch.ReadPaymasterSession(request_id, session) ||
        session.provider_side || session.request_id != request_id ||
        attempt.session_id != session.session_id ||
        std::count(session.attempt_ids.begin(), session.attempt_ids.end(),
                   attempt_id) != 1 ||
        !SameCapacitySnapshot(attempt.capacity_snapshot, empty_snapshot)) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }

    PaymasterCapacityRequest request;
    if (!ValidatePersistedCapacityRequestAuthority(
            session, attempt, request, error)) {
        return false;
    }
    if (!RecordCapacityEquivocationLocked(
            batch, request, attempt.provider_identity_key,
            first_capacity_proof, conflicting_capacity_proof,
            Hash(attempt.capacity_request), observed_at, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION";
        return false;
    }
    error.clear();
    return true;
}

bool PaymasterStore::StageCapacityProofClaimCandidate(
    const uint256& attempt_id,
    const std::vector<unsigned char>& capacity_proof,
    int64_t observed_at,
    bool& equivocation,
    std::string& error)
{
    error.clear();
    equivocation = false;
    if (attempt_id.IsNull() || capacity_proof.empty() ||
        capacity_proof.size() > MAX_EQUIVOCATION_ARTIFACT_BYTES ||
        observed_at <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderAttempt attempt;
    PaymentSession session;
    std::string request_id;
    const ValidatedCapacitySnapshot empty_snapshot;
    if (!batch.ReadPaymasterAttempt(attempt_id, attempt)) {
        error = batch.HasPaymasterAttempt(attempt_id)
                    ? PersistedVersionError(
                          "ProviderAttempt", attempt.version,
                          ProviderAttempt::CURRENT_VERSION,
                          "PAYMASTER_INVALID_PERSISTED_ATTEMPT")
                    : "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }
    if (attempt.attempt_id != attempt_id ||
        !batch.ReadPaymasterSessionId(attempt.session_id, request_id) ||
        !batch.ReadPaymasterSession(request_id, session) ||
        session.provider_side || attempt.session_id != session.session_id ||
        std::count(session.attempt_ids.begin(), session.attempt_ids.end(),
                   attempt_id) != 1 ||
        !SameCapacitySnapshot(attempt.capacity_snapshot, empty_snapshot)) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }

    PaymasterCapacityRequest request;
    PaymasterCapacityProof proof;
    std::string validation_error;
    if (!ValidatePersistedCapacityRequestAuthority(
            session, attempt, request, error)) {
        return false;
    }
    if (!attempt.capacity_proof_claim_candidate.empty() &&
        !ValidatePersistedCapacityClaimCandidate(
            attempt.capacity_proof_claim_candidate, request,
            attempt.provider_identity_key,
            "PAYMASTER_PERSISTED_CAPACITY_CLAIM_CANDIDATE_CORRUPT",
            error)) {
        return false;
    }
    if (!DecodeCanonicalCapacityProof(capacity_proof, proof) ||
        !ValidateCapacityProofEnvelope(
            proof, request, proof.created_at, attempt.SigningOrder(), validation_error) ||
        !attempt.provider_identity_key.VerifySchnorr(
            GetCapacityProofSignatureHash(proof), proof.identity_signature)) {
        error = "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
        return false;
    }

    if (!attempt.capacity_proof_claim_candidate.empty()) {
        if (attempt.capacity_proof_claim_candidate == capacity_proof) {
            return true;
        }
        if (!RecordCapacityEquivocationLocked(
                batch, request, attempt.provider_identity_key,
                attempt.capacity_proof_claim_candidate, capacity_proof,
                Hash(attempt.capacity_request), observed_at, error)) {
            if (error.empty()) {
                error = "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
            }
            return false;
        }
        equivocation = true;
        error.clear();
        return true;
    }

    if (!ValidateCapacityRequestEnvelope(
            request, request.genesis_hash, observed_at, attempt.SigningOrder(), validation_error) ||
        !ValidateCapacityProofEnvelope(
            proof, request, observed_at, attempt.SigningOrder(), validation_error)) {
        error = "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
        return false;
    }

    attempt.capacity_proof_claim_candidate = capacity_proof;
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterAttempt(attempt)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool PaymasterStore::RecordAlternativeRecoveryCapacityEquivocation(
    const uint256& recovery_id,
    const std::vector<unsigned char>& conflicting_capacity_proof,
    int64_t observed_at,
    std::string& error)
{
    error.clear();
    if (recovery_id.IsNull() || conflicting_capacity_proof.empty() ||
        observed_at <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    AlternativeRecoveryRecord recovery;
    if (!batch.ReadPaymasterAlternativeRecovery(recovery_id, recovery) ||
        recovery.provider_side || recovery.recovery_id != recovery_id ||
        recovery.capacity_snapshot.capacity_proof.empty()) {
        error = "PAYMASTER_ALTERNATIVE_RECOVERY_NOT_FOUND";
        return false;
    }
    if (!ValidatePersistedRecoveryCapacityRequestAuthority(recovery,
                                                           error)) {
        return false;
    }
    PaymasterCapacityProof persisted_proof;
    if (!VerifyCapacityEvidenceArtifact(
            recovery.capacity_snapshot.capacity_proof,
            recovery.capacity_request,
            recovery.recovery_provider_identity_key, persisted_proof)) {
        error = "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_SNAPSHOT_CORRUPT";
        return false;
    }
    const std::vector<unsigned char> request_bytes =
        CanonicalBytes(recovery.capacity_request);
    if (!RecordCapacityEquivocationLocked(
            batch, recovery.capacity_request,
            recovery.recovery_provider_identity_key,
            recovery.capacity_snapshot.capacity_proof,
            conflicting_capacity_proof, Hash(request_bytes), observed_at,
            error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION";
        return false;
    }
    error.clear();
    return true;
}

bool PaymasterStore::RecordPendingAlternativeRecoveryCapacityEquivocation(
    const uint256& recovery_id,
    const std::vector<unsigned char>& first_capacity_proof,
    const std::vector<unsigned char>& conflicting_capacity_proof,
    int64_t observed_at,
    std::string& error)
{
    error.clear();
    if (recovery_id.IsNull() || first_capacity_proof.empty() ||
        conflicting_capacity_proof.empty() || observed_at <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    AlternativeRecoveryRecord recovery;
    if (!batch.ReadPaymasterAlternativeRecovery(recovery_id, recovery) ||
        recovery.provider_side || recovery.recovery_id != recovery_id ||
        recovery.phase != AlternativeRecoveryPhase::CAPACITY_PENDING ||
        !recovery.capacity_snapshot.capacity_proof.empty()) {
        error = "PAYMASTER_ALTERNATIVE_RECOVERY_NOT_FOUND";
        return false;
    }
    if (!ValidatePersistedRecoveryCapacityRequestAuthority(recovery,
                                                           error)) {
        return false;
    }
    const std::vector<unsigned char> request_bytes =
        CanonicalBytes(recovery.capacity_request);
    if (!RecordCapacityEquivocationLocked(
            batch, recovery.capacity_request,
            recovery.recovery_provider_identity_key, first_capacity_proof,
            conflicting_capacity_proof, Hash(request_bytes), observed_at,
            error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION";
        return false;
    }
    error.clear();
    return true;
}

bool PaymasterStore::StageAlternativeRecoveryCapacityProofClaimCandidate(
    const uint256& recovery_id,
    const std::vector<unsigned char>& capacity_proof,
    int64_t observed_at,
    bool& equivocation,
    std::string& error)
{
    error.clear();
    equivocation = false;
    if (recovery_id.IsNull() || capacity_proof.empty() ||
        capacity_proof.size() > MAX_EQUIVOCATION_ARTIFACT_BYTES ||
        observed_at <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    AlternativeRecoveryRecord recovery;
    if (!batch.ReadPaymasterAlternativeRecovery(recovery_id, recovery) ||
        recovery.provider_side || recovery.recovery_id != recovery_id ||
        recovery.phase != AlternativeRecoveryPhase::CAPACITY_PENDING ||
        !recovery.capacity_snapshot.capacity_proof.empty()) {
        error = "PAYMASTER_ALTERNATIVE_RECOVERY_NOT_FOUND";
        return false;
    }

    PaymasterCapacityProof proof;
    std::string validation_error;
    if (!ValidatePersistedRecoveryCapacityRequestAuthority(recovery,
                                                           error)) {
        return false;
    }
    if (!recovery.capacity_proof_claim_candidate.empty() &&
        !ValidatePersistedCapacityClaimCandidate(
            recovery.capacity_proof_claim_candidate,
            recovery.capacity_request,
            recovery.recovery_provider_identity_key,
            "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_CLAIM_CANDIDATE_CORRUPT",
            error)) {
        return false;
    }
    if (!DecodeCanonicalCapacityProof(capacity_proof, proof) ||
        !ValidateCapacityProofEnvelope(
            proof, recovery.capacity_request, proof.created_at,
            validation_error) ||
        !recovery.recovery_provider_identity_key.VerifySchnorr(
            GetCapacityProofSignatureHash(proof),
            proof.identity_signature)) {
        error = "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
        return false;
    }

    if (!recovery.capacity_proof_claim_candidate.empty()) {
        if (recovery.capacity_proof_claim_candidate == capacity_proof) {
            return true;
        }
        const std::vector<unsigned char> request_bytes =
            CanonicalBytes(recovery.capacity_request);
        if (!RecordCapacityEquivocationLocked(
                batch, recovery.capacity_request,
                recovery.recovery_provider_identity_key,
                recovery.capacity_proof_claim_candidate, capacity_proof,
                Hash(request_bytes), observed_at, error)) {
            if (error.empty()) {
                error = "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
            }
            return false;
        }
        equivocation = true;
        error.clear();
        return true;
    }

    if (!ValidateCapacityRequestEnvelope(
            recovery.capacity_request,
            recovery.capacity_request.genesis_hash, observed_at,
            validation_error) ||
        !ValidateCapacityProofEnvelope(
            proof, recovery.capacity_request, observed_at,
            validation_error)) {
        error = "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
        return false;
    }

    recovery.version = AlternativeRecoveryRecord::CURRENT_VERSION;
    recovery.capacity_proof_claim_candidate = capacity_proof;
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterAlternativeRecovery(recovery)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool PaymasterStore::GetProviderCapacityProof(
    const PaymasterCapacityRequest& request,
    int64_t now,
    PaymasterCapacityProof& proof,
    std::string& error) const
{
    return GetProviderCapacityProofWithStatus(request, now, proof, error) == ProviderCapacityProofStatus::FOUND;
}

ProviderCapacityProofStatus PaymasterStore::GetProviderCapacityProofWithStatus(
    const PaymasterCapacityRequest& request,
    int64_t now,
    PaymasterCapacityProof& proof,
    std::string& error) const
{
    error.clear();
    proof = {};
    if (now <= 0 || request.created_at <= 0 ||
        !ValidateCapacityRequestEnvelope(request, request.genesis_hash, request.created_at,
                                         SigningOrderForDirectVersion(request.version),
                                         error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CAPACITY_REQUEST";
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    const uint256 request_hash{Hash(CanonicalBytes(request))};
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderIdentityRecord identity;
    if (batch.ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND) {
        error = "PAYMASTER_CAPACITY_IDENTITY_MISSING";
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    PaymasterCapacityRequest persisted_request;
    PaymasterCapacityProof candidate;
    uint256 persisted_request_hash;
    const auto status = ReadProviderCapacityRequestForContinuationWithStatus(
        batch, identity, request.genesis_hash, request.provider_id,
        request.request_id, request.session_id, request.client_nonce, now,
        persisted_request, candidate, persisted_request_hash, error);
    if (status == ProviderCapacityProofStatus::NOT_FOUND) {
        std::vector<unsigned char> encoded;
        ProviderCapacityReleaseRecord release;
        if (batch.ReadPaymasterCapacityResponseWithStatus(request_hash, encoded) != DatabaseReadStatus::NOT_FOUND ||
            batch.ReadPaymasterCapacityReleaseWithStatus(request_hash, release) != DatabaseReadStatus::NOT_FOUND) {
            error = "PAYMASTER_CAPACITY_RESPONSE_INDEX_MISMATCH";
            return ProviderCapacityProofStatus::READ_ERROR;
        }
    }
    if (status != ProviderCapacityProofStatus::FOUND) return status;
    if (persisted_request_hash != request_hash || CanonicalBytes(persisted_request) != CanonicalBytes(request)) {
        error = "PAYMASTER_CAPACITY_CONTINUATION_MISMATCH";
        return ProviderCapacityProofStatus::REQUEST_MISMATCH;
    }
    proof = std::move(candidate);
    return ProviderCapacityProofStatus::FOUND;
}

bool PaymasterStore::FinalizePaymentIntent(const std::string& request_id,
                                           const uint256& attempt_id,
                                           const std::vector<unsigned char>& quote_request,
                                           int64_t now,
                                           std::string& error)
{
    error.clear();
    if (quote_request.empty() || quote_request.size() > MAX_DIRECT_MESSAGE_BYTES) {
        error = "PAYMASTER_QUOTE_REQUEST_ENCODING";
        return false;
    }
    PaymasterQuoteRequest request;
    try {
        CDataStream stream{quote_request, SER_NETWORK, ::PROTOCOL_VERSION};
        stream >> request;
        if (!stream.empty()) {
            error = "PAYMASTER_QUOTE_REQUEST_ENCODING";
            return false;
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_QUOTE_REQUEST_ENCODING";
        return false;
    }
    CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
    canonical << request;
    const auto canonical_bytes = MakeUCharSpan(canonical);
    if (!std::equal(canonical_bytes.begin(), canonical_bytes.end(),
                    quote_request.begin(), quote_request.end()) ||
        !ValidateRedactedQuoteRequestEnvelope(request, request.intent.genesis_hash, now,
                                              SigningOrderForDirectVersion(request.version), error)) {
        if (error.empty()) error = "PAYMASTER_QUOTE_REQUEST_NONCANONICAL";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    if (!batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.session_id != session.session_id) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }
    PaymentIntent draft;
    std::string draft_error;
    if (!DecodeUnsignedIntent(attempt.unsigned_intent, draft, attempt.created_at, attempt.SigningOrder(), draft_error)) {
        error = "PAYMASTER_PERSISTED_INTENT_CORRUPT";
        return false;
    }
    if (attempt.capacity_request.empty() || attempt.capacity_snapshot.snapshot_id.IsNull() ||
        attempt.capacity_snapshot.request_hash != Hash(attempt.capacity_request) ||
        attempt.capacity_snapshot.provider_id != attempt.provider_id ||
        attempt.capacity_snapshot.client_nonce != attempt.client_nonce ||
        attempt.capacity_snapshot.expires_at <= now) {
        error = "PAYMASTER_CAPACITY_PROOF_REQUIRED";
        return false;
    }
    if (!QuoteVersionMatchesSigningOrder(request.version, request.intent, attempt.SigningOrder()) ||
        request.intent.request_id != request_id || request.intent.session_id != session.session_id ||
        request.intent.canonical_request_hash != session.canonical_request_hash ||
        request.intent.requested_fee_mode != session.fee_mode_requested ||
        request.intent.privacy_profile != attempt.privacy_profile ||
        request.intent.provider_id != attempt.provider_id ||
        request.intent.client_nonce != attempt.client_nonce ||
        attempt.sponsorship_capability_hash != request.intent.sponsorship_authorization_hash ||
        GetPaymentIntentCoreHash(request.intent) != GetPaymentIntentCoreHash(draft) ||
        session.user_inputs != request.intent.user_dd_inputs ||
        (session.state != SessionState::INPUTS_RESERVED &&
         session.state != SessionState::AWAITING_WALLET_UNLOCK &&
         session.state != SessionState::AWAITING_USER_SIGNATURE)) {
        error = "PAYMASTER_SIGNED_INTENT_CONFLICT";
        return false;
    }
    const uint256 intent_hash = GetPaymentIntentHash(request.intent);
    if (!attempt.quote_request.empty()) {
        if (attempt.quote_request == quote_request && attempt.intent_hash == intent_hash) return true;
        error = "PAYMASTER_QUOTE_REQUEST_CONFLICT";
        return false;
    }
    if (!attempt.intent_hash.IsNull()) {
        error = "PAYMASTER_INTENT_CONFLICT";
        return false;
    }
    attempt.quote_request = quote_request;
    attempt.intent_hash = intent_hash;
    attempt.updated_at = std::max(attempt.updated_at, now);
    if (!batch.WritePaymasterAttempt(attempt)) {
        error = "PAYMASTER_DATABASE_WRITE";
        return false;
    }
    return true;
}

bool PaymasterStore::AbandonClientAttemptForFallback(const std::string& request_id,
                                                     const uint256& attempt_id,
                                                     int64_t now,
                                                     std::string& error)
{
    error.clear();
    if (attempt_id.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_FALLBACK";
        return false;
    }
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    if (!batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        session.attempt_ids.empty() || session.attempt_ids.back() != attempt_id ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.session_id != session.session_id) {
        error = "PAYMASTER_ATTEMPT_NOT_FOUND";
        return false;
    }
    if (attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST) {
        error = "PAYMASTER_PROVIDER_FIRST_REQUIRES_NEW_ORDER";
        return false;
    }
    bool restore_uncertain{false};
    if (!CheckClientRestoreUncertainty(session, restore_uncertain, error)) return false;
    if (restore_uncertain) {
        error = "PAYMASTER_CLIENT_RESTORE_AUTHORIZATION_UNCERTAIN";
        return false;
    }
    if (attempt.state == AttemptState::REJECTED &&
        session.state == SessionState::INPUTS_RESERVED) {
        return RequireNoClientAuthorizationEvidence(batch, session, error);
    }
    if ((attempt.state != AttemptState::CANDIDATE &&
         attempt.state != AttemptState::QUOTED &&
         attempt.state != AttemptState::QUOTE_EXPIRED) ||
        !attempt.user_signed_psbt.empty() || !attempt.final_transaction.empty() ||
        !attempt.final_txid.IsNull() ||
        (session.state != SessionState::INPUTS_RESERVED &&
         session.state != SessionState::AWAITING_WALLET_UNLOCK &&
         session.state != SessionState::AWAITING_USER_SIGNATURE &&
         session.state != SessionState::AUTHORIZED)) {
        error = "PAYMASTER_FALLBACK_AUTHORIZATION_MAY_EXIST";
        return false;
    }
    if (!RequireNoClientAuthorizationEvidence(batch, session, error)) return false;
    for (const COutPoint& outpoint : session.user_inputs) {
        InputReservation reservation;
        if (!batch.ReadPaymasterReservation(outpoint, reservation) ||
            reservation.session_id != session.session_id ||
            reservation.role != ReservationRole::USER_DD) {
            error = "PAYMASTER_RESERVATION_MISSING";
            return false;
        }
        if (reservation.authorization_may_exist) {
            error = "PAYMASTER_FALLBACK_AUTHORIZATION_MAY_EXIST";
            return false;
        }
    }

    ClientFeeLedger client_fee_ledger;
    bool client_fee_changed{false};
    if (!attempt.accepted_client_manifest_id.IsNull()) {
        ClientSafetyPolicy client_policy;
        const bool have_client_policy =
            batch.ReadPaymasterClientSafetyPolicy(client_policy);
        const bool have_client_ledger =
            batch.ReadPaymasterClientFeeLedger(client_fee_ledger);
        if ((!have_client_policy &&
             batch.HasPaymasterClientSafetyPolicy()) ||
            (!have_client_ledger && batch.HasPaymasterClientFeeLedger()) ||
            have_client_policy != have_client_ledger) {
            error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
            return false;
        }
        PaymasterQuoteResponse quote_response;
        try {
            SpanReader stream{::PROTOCOL_VERSION, attempt.signed_quote};
            stream >> quote_response;
            if (!stream.empty()) {
                throw std::ios_base::failure(
                    "trailing paymaster quote data");
            }
        } catch (const std::ios_base::failure&) {
            error = "PAYMASTER_QUOTE_ENCODING";
            return false;
        }
        if (have_client_ledger) {
            const auto reservation = std::find_if(
                client_fee_ledger.reservations.begin(),
                client_fee_ledger.reservations.end(),
                [&](const ClientFeeReservation& entry) {
                    return entry.commit_key == attempt.commit_key;
                });
            if (reservation == client_fee_ledger.reservations.end() ||
                reservation->service_fee !=
                    quote_response.quote.service_fee ||
                reservation->state != BudgetReservationState::RESERVED ||
                !ReleaseClientFee(client_fee_ledger,
                                  attempt.commit_key, now, error)) {
                if (error.empty()) {
                    error =
                        "PAYMASTER_CLIENT_FEE_PREAUTHORIZATION_MISSING";
                }
                return false;
            }
            client_fee_changed = true;
        } else if (quote_response.quote.service_fee.value != 0) {
            error = "PAYMASTER_CLIENT_FEE_PREAUTHORIZATION_MISSING";
            return false;
        }
    }

    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!ApplyState(attempt, AttemptState::REJECTED, StateRule::CLIENT_UNSIGNED_CLOSURE)) {
        return Abort(batch, error, "PAYMASTER_INVALID_ATTEMPT_TRANSITION");
    }
    attempt.updated_at = std::max(attempt.updated_at, now);
    if (!batch.WritePaymasterAttempt(attempt)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!ApplyState(session, SessionState::INPUTS_RESERVED, StateRule::RETURN_TO_RESERVATION)) {
        return Abort(batch, error, "PAYMASTER_INVALID_SESSION_TRANSITION");
    }
    session.pending_phase = PendingPhase::NONE;
    session.updated_at = std::max(session.updated_at, now);
    if (!batch.WritePaymasterSession(session)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (client_fee_changed &&
        !batch.WritePaymasterClientFeeLedger(client_fee_ledger)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

namespace {

bool ReadBoundClientSignature(WalletBatch& batch, const std::string& request_id,
                              const ProviderAttempt& attempt, PaymentSession& session)
{
    ProviderAttempt current;
    return !attempt.user_signed_psbt.empty() &&
           batch.ReadPaymasterSession(request_id, session) &&
           !session.provider_side && session.session_id == attempt.session_id &&
           !session.attempt_ids.empty() && session.attempt_ids.back() == attempt.attempt_id &&
           batch.ReadPaymasterAttempt(attempt.attempt_id, current) &&
           current.session_id == session.session_id && current.commit_key == attempt.commit_key &&
           current.user_signed_psbt == attempt.user_signed_psbt;
}

bool ProveLocalClientSignature(WalletBatch& batch, const PaymentSession& session,
                               uint256& attempt_id, std::string& error)
{
    ProviderAttempt attempt;
    if (session.provider_side || session.state != SessionState::PENDING_PROVIDER ||
        session.pending_phase != PendingPhase::CLIENT_SIGNATURE_LOCAL ||
        session.attempt_ids.empty() || session.user_inputs.empty() ||
        !batch.ReadPaymasterAttempt(session.attempt_ids.back(), attempt) ||
        attempt.session_id != session.session_id || attempt.state != AttemptState::USER_SIGNED ||
        attempt.user_signed_psbt.empty() || attempt.commit_key.IsNull() ||
        attempt.client_manifest.user_dd_inputs != session.user_inputs) {
        error = "PAYMASTER_LOCAL_CLIENT_SIGNATURE_NOT_PROVEN";
        return false;
    }
    attempt_id = attempt.attempt_id;
    return RequireNoClientAuthorizationEvidence(batch, session, error, attempt_id);
}

} // namespace

bool PaymasterStore::MarkClientSignatureExposed(const std::string& request_id,
    const ProviderAttempt& attempt, std::string& error)
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    if (!ReadBoundClientSignature(batch, request_id, attempt, session) || IsTerminal(session.state)) {
        error = "PAYMASTER_ORIGINAL_SUBMIT_STATE_CHANGED";
        return false;
    }
    if (session.pending_phase != PendingPhase::CLIENT_SIGNATURE_LOCAL) return true;
    if (session.state != SessionState::PENDING_PROVIDER || attempt.state != AttemptState::USER_SIGNED) {
        error = "PAYMASTER_INVALID_LOCAL_CLIENT_SIGNATURE";
        return false;
    }
    AlternativeRecoveryRecord recovery;
    const auto recovery_status = GetAlternativeRecoveryWithStatus(request_id, recovery);
    if (recovery_status != DatabaseReadStatus::NOT_FOUND) {
        error = recovery_status == DatabaseReadStatus::FOUND ? "PAYMASTER_ORIGINAL_SUBMIT_RECOVERY_ACTIVE"
                                                            : "PAYMASTER_RECOVERY_DATABASE_READ";
        return false;
    }
    // A successful write is required even if delivery will later fail.
    session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
    if (!batch.WritePaymasterSession(session)) {
        error = "PAYMASTER_CLIENT_SIGNATURE_EXPOSURE_WRITE";
        return false;
    }
    return true;
}

std::optional<std::vector<unsigned char>> PaymasterStore::GetExposedClientSignature(
    const std::string& request_id, const ProviderAttempt& attempt) const
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    if (!ReadBoundClientSignature(batch, request_id, attempt, session) ||
        session.pending_phase == PendingPhase::CLIENT_SIGNATURE_LOCAL) return std::nullopt;
    return attempt.user_signed_psbt;
}

bool PaymasterStore::CanAbandonLocalClientSignature(const std::string& request_id) const
{
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    uint256 local_signature_attempt;
    bool restore_uncertain{false};
    std::string error;
    return batch.ReadPaymasterSession(request_id, session) &&
           CheckClientRestoreUncertainty(session, restore_uncertain, error) && !restore_uncertain &&
           ProveLocalClientSignature(batch, session, local_signature_attempt, error);
}

bool PaymasterStore::AbandonUnsignedClientSession(const std::string& request_id,
                                                  int64_t now,
                                                  std::string& error)
{
    error.clear();
    if (!IsCanonicalRequestId(request_id) || now <= 0) {
        error = "PAYMASTER_INVALID_UNSIGNED_ABANDON";
        return false;
    }

    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    if (!batch.ReadPaymasterSession(request_id, session) ||
        session.provider_side) {
        error = "PAYMASTER_SESSION_NOT_FOUND";
        return false;
    }
    bool restore_uncertain{false};
    if (!CheckClientRestoreUncertainty(session, restore_uncertain, error)) return false;
    if (restore_uncertain) {
        error = "PAYMASTER_CLIENT_RESTORE_AUTHORIZATION_UNCERTAIN";
        return false;
    }
    if (session.state == SessionState::FAILED) {
        if (!RequireNoClientAuthorizationEvidence(batch, session, error)) return false;
        for (const COutPoint& outpoint : session.user_inputs) {
            InputReservation reservation;
            const DatabaseReadStatus status =
                batch.ReadPaymasterReservationWithStatus(outpoint, reservation);
            if (status == DatabaseReadStatus::FOUND) {
                error = "PAYMASTER_FAILED_SESSION_STILL_RESERVED";
                return false;
            }
            if (status != DatabaseReadStatus::NOT_FOUND) {
                error = PersistedReadError(
                    status, "InputReservation", reservation,
                    "PAYMASTER_RESERVATION_NOT_FOUND",
                    "PAYMASTER_INVALID_PERSISTED_RESERVATION");
                return false;
            }
        }
        // Historical input bindings do not own a later manual coin lock.
        return true;
    }

    uint256 local_signature_attempt;
    const bool closing_local_signature = session.pending_phase == PendingPhase::CLIENT_SIGNATURE_LOCAL;
    if (closing_local_signature) {
        if (!ProveLocalClientSignature(batch, session, local_signature_attempt, error)) return false;
    } else {
        if (!CanCloseUnsigned(ClosureSide::CLIENT, session.state) || session.pending_phase != PendingPhase::NONE ||
            !session.final_txid.IsNull() || !session.recovery_txid.IsNull()) {
            error = "PAYMASTER_UNSIGNED_ABANDON_AUTHORIZATION_MAY_EXIST";
            return false;
        }
        if (!RequireNoClientAuthorizationEvidence(batch, session, error)) return false;
    }

    std::vector<ProviderAttempt> attempts;
    attempts.reserve(session.attempt_ids.size());
    for (const uint256& attempt_id : session.attempt_ids) {
        ProviderAttempt attempt;
        if (!batch.ReadPaymasterAttempt(attempt_id, attempt) ||
            attempt.session_id != session.session_id) {
            error = "PAYMASTER_ATTEMPT_SESSION_CONFLICT";
            return false;
        }
        attempts.push_back(std::move(attempt));
    }

    for (const COutPoint& outpoint : session.user_inputs) {
        InputReservation reservation;
        if (!batch.ReadPaymasterReservation(outpoint, reservation) ||
            reservation.session_id != session.session_id ||
            reservation.request_id != request_id ||
            reservation.role != ReservationRole::USER_DD ||
            reservation.authorization_may_exist != closing_local_signature) {
            error = "PAYMASTER_RESERVATION_NOT_CANCELABLE";
            return false;
        }
    }

    ClientSafetyPolicy client_policy;
    ClientFeeLedger client_fee_ledger;
    const bool have_client_policy =
        batch.ReadPaymasterClientSafetyPolicy(client_policy);
    const bool have_client_ledger =
        batch.ReadPaymasterClientFeeLedger(client_fee_ledger);
    if ((!have_client_policy && batch.HasPaymasterClientSafetyPolicy()) ||
        (!have_client_ledger && batch.HasPaymasterClientFeeLedger()) ||
        have_client_policy != have_client_ledger) {
        error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
        return false;
    }

    bool client_fee_changed{false};
    for (const ProviderAttempt& attempt : attempts) {
        if (attempt.commit_key.IsNull()) continue;
        if (!have_client_ledger) {
            if (!attempt.accepted_client_manifest_id.IsNull()) {
                PaymasterQuoteResponse response;
                try {
                    SpanReader stream{::PROTOCOL_VERSION,
                                      attempt.signed_quote};
                    stream >> response;
                    if (!stream.empty()) {
                        throw std::ios_base::failure(
                            "trailing paymaster quote data");
                    }
                } catch (const std::ios_base::failure&) {
                    error = "PAYMASTER_QUOTE_ENCODING";
                    return false;
                }
                if (response.quote.service_fee.value != 0) {
                    error = "PAYMASTER_CLIENT_FEE_PREAUTHORIZATION_MISSING";
                    return false;
                }
            }
            continue;
        }
        const auto reservation = std::find_if(
            client_fee_ledger.reservations.begin(),
            client_fee_ledger.reservations.end(),
            [&](const ClientFeeReservation& entry) {
                return entry.commit_key == attempt.commit_key;
            });
        if (reservation == client_fee_ledger.reservations.end()) {
            if (!attempt.accepted_client_manifest_id.IsNull()) {
                error = "PAYMASTER_CLIENT_FEE_PREAUTHORIZATION_MISSING";
                return false;
            }
            continue;
        }
        if (reservation->state == BudgetReservationState::SPENT) {
            error = "PAYMASTER_UNSIGNED_ABANDON_AUTHORIZATION_MAY_EXIST";
            return false;
        }
        if (reservation->state == BudgetReservationState::RESERVED) {
            if (!ReleaseClientFee(client_fee_ledger, attempt.commit_key,
                                  now, error)) {
                return false;
            }
            client_fee_changed = true;
        }
    }

    if (!batch.TxnBegin()) {
        return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    }
    for (ProviderAttempt& attempt : attempts) {
        const bool local_signature = attempt.attempt_id == local_signature_attempt;
        const StateRule closure_rule = local_signature ? StateRule::CLIENT_LOCAL_SIGNATURE_CLOSURE
                                                      : StateRule::CLIENT_UNSIGNED_CLOSURE;
        if (attempt.state != AttemptState::QUOTE_EXPIRED &&
            !ApplyState(attempt, AttemptState::REJECTED, closure_rule)) {
            return Abort(batch, error, "PAYMASTER_INVALID_ATTEMPT_TRANSITION");
        }
        if (local_signature) attempt.user_signed_psbt.clear();
        attempt.updated_at = std::max(attempt.updated_at, now);
        if (!batch.WritePaymasterAttempt(attempt)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
    }
    const StateRule closure_rule = closing_local_signature
        ? StateRule::CLIENT_LOCAL_SIGNATURE_CLOSURE : StateRule::CLIENT_UNSIGNED_CLOSURE;
    if (!ApplyState(session, SessionState::FAILED, closure_rule)) {
        return Abort(batch, error, "PAYMASTER_INVALID_SESSION_TRANSITION");
    }
    session.pending_phase = PendingPhase::NONE;
    session.updated_at = std::max(session.updated_at, now);
    if (!batch.WritePaymasterSession(session) ||
        (client_fee_changed &&
         !batch.WritePaymasterClientFeeLedger(client_fee_ledger))) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    for (const COutPoint& outpoint : session.user_inputs) {
        if (!batch.ErasePaymasterReservation(outpoint) ||
            !batch.ErasePaymasterLockedUTXO(outpoint)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    for (const COutPoint& outpoint : session.user_inputs) {
        m_wallet.UnlockPaymasterCoin(outpoint);
    }
    return true;
}

} // namespace wallet
