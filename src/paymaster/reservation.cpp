// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Closed state-transition rules for durable client sessions and attempts.
 * Workflow rules never leave a terminal state and repeated transitions are
 * idempotent, preventing delayed network results from reopening or rewriting
 * authority. Only CHAIN_OBSERVATION moves a terminal state, between chain
 * observation states, when a reorganization disconnects the transaction.
 */

#include <paymaster/reservation.h>

#include <limits>

namespace DigiDollar::Paymaster {
namespace {

bool IsKnownState(SessionState state)
{
    switch (state) {
    case SessionState::CREATED:
    case SessionState::INPUTS_RESERVED:
    case SessionState::AWAITING_WALLET_UNLOCK:
    case SessionState::AWAITING_USER_SIGNATURE:
    case SessionState::AUTHORIZED:
    case SessionState::DGB_COMMITTING:
    case SessionState::STEMPOOL:
    case SessionState::MEMPOOL:
    case SessionState::CONFIRMED:
    case SessionState::PENDING_PROVIDER:
    case SessionState::FAILED:
    case SessionState::CANCELED_SAFE:
    case SessionState::CONFLICTED:
        return true;
    }
    return false;
}

bool IsKnownState(AttemptState state)
{
    switch (state) {
    case AttemptState::CANDIDATE:
    case AttemptState::QUOTED:
    case AttemptState::USER_SIGNED:
    case AttemptState::USER_PSBT_ACCEPTED:
    case AttemptState::PROVIDER_SIGNED:
    case AttemptState::FINAL_COMMITTED:
    case AttemptState::BROADCAST:
    case AttemptState::STEMPOOL:
    case AttemptState::MEMPOOL:
    case AttemptState::REJECTED:
    case AttemptState::QUOTE_EXPIRED:
    case AttemptState::AMBIGUOUS:
    case AttemptState::CONFLICTED:
        return true;
    }
    return false;
}

} // namespace

bool IsTerminal(SessionState state)
{
    return state == SessionState::CONFIRMED || state == SessionState::FAILED ||
           state == SessionState::CANCELED_SAFE || state == SessionState::CONFLICTED;
}

bool CanTransition(SessionState from, SessionState to)
{
    if (!IsKnownState(from) || !IsKnownState(to)) return false;
    if (from == to) return true; // idempotent replay
    if (IsTerminal(from)) return false;
    if (to == SessionState::CONFLICTED) return true;

    switch (from) {
    case SessionState::CREATED:
        return to == SessionState::INPUTS_RESERVED || to == SessionState::FAILED;
    case SessionState::INPUTS_RESERVED:
        return to == SessionState::AWAITING_WALLET_UNLOCK ||
               to == SessionState::AWAITING_USER_SIGNATURE ||
               to == SessionState::AUTHORIZED || to == SessionState::FAILED;
    case SessionState::AWAITING_WALLET_UNLOCK:
        return to == SessionState::AWAITING_USER_SIGNATURE || to == SessionState::AUTHORIZED;
    case SessionState::AWAITING_USER_SIGNATURE:
        return to == SessionState::AWAITING_WALLET_UNLOCK ||
               to == SessionState::AUTHORIZED || to == SessionState::FAILED;
    case SessionState::AUTHORIZED:
        return to == SessionState::DGB_COMMITTING || to == SessionState::PENDING_PROVIDER;
    case SessionState::DGB_COMMITTING:
        return to == SessionState::STEMPOOL || to == SessionState::MEMPOOL ||
               to == SessionState::PENDING_PROVIDER;
    case SessionState::STEMPOOL:
        return to == SessionState::MEMPOOL || to == SessionState::CONFIRMED ||
               to == SessionState::PENDING_PROVIDER;
    case SessionState::MEMPOOL:
        return to == SessionState::CONFIRMED || to == SessionState::PENDING_PROVIDER;
    case SessionState::PENDING_PROVIDER:
        return to == SessionState::STEMPOOL || to == SessionState::MEMPOOL ||
               to == SessionState::CONFIRMED || to == SessionState::CANCELED_SAFE;
    case SessionState::CONFIRMED:
    case SessionState::FAILED:
    case SessionState::CANCELED_SAFE:
    case SessionState::CONFLICTED:
        return false;
    }
    return false;
}

bool CanTransition(AttemptState from, AttemptState to)
{
    if (!IsKnownState(from) || !IsKnownState(to)) return false;
    if (from == to) return true;
    if (to == AttemptState::CONFLICTED) return true;
    if (from == AttemptState::REJECTED || from == AttemptState::QUOTE_EXPIRED ||
        from == AttemptState::CONFLICTED) return false;
    // Once an exact fully signed transaction has become durable, a negative
    // provider result or a retry ambiguity cannot revoke that authorization.
    // Network-observation states may still advance normally (or be reconciled
    // by the store), but must never regress to a state that permits releasing
    // the bound inputs or budget.
    if ((from == AttemptState::FINAL_COMMITTED ||
         from == AttemptState::BROADCAST ||
         from == AttemptState::STEMPOOL ||
         from == AttemptState::MEMPOOL) &&
        (to == AttemptState::REJECTED || to == AttemptState::AMBIGUOUS)) {
        return false;
    }
    if (to == AttemptState::REJECTED || to == AttemptState::AMBIGUOUS) return true;

    switch (from) {
    case AttemptState::CANDIDATE: return to == AttemptState::QUOTED;
    case AttemptState::QUOTED: return to == AttemptState::USER_SIGNED || to == AttemptState::QUOTE_EXPIRED;
    case AttemptState::USER_SIGNED: return to == AttemptState::USER_PSBT_ACCEPTED;
    case AttemptState::USER_PSBT_ACCEPTED: return to == AttemptState::PROVIDER_SIGNED;
    case AttemptState::PROVIDER_SIGNED: return to == AttemptState::FINAL_COMMITTED;
    case AttemptState::FINAL_COMMITTED: return to == AttemptState::BROADCAST;
    case AttemptState::BROADCAST: return to == AttemptState::STEMPOOL || to == AttemptState::MEMPOOL;
    case AttemptState::STEMPOOL: return to == AttemptState::MEMPOOL;
    case AttemptState::MEMPOOL:
    case AttemptState::AMBIGUOUS:
    case AttemptState::REJECTED:
    case AttemptState::QUOTE_EXPIRED:
    case AttemptState::CONFLICTED:
        return false;
    }
    return false;
}

bool CanAdoptProviderFinal(AttemptState from)
{
    return from == AttemptState::USER_SIGNED ||
           from == AttemptState::USER_PSBT_ACCEPTED ||
           from == AttemptState::AMBIGUOUS;
}

namespace {

/** No user signature has been sent; the order may still change provider. */
bool IsBeforeProviderPending(SessionState state)
{
    return state == SessionState::CREATED ||
           state == SessionState::INPUTS_RESERVED ||
           state == SessionState::AWAITING_WALLET_UNLOCK ||
           state == SessionState::AWAITING_USER_SIGNATURE ||
           state == SessionState::AUTHORIZED;
}

bool IsSessionObservationTarget(SessionState state)
{
    return state == SessionState::STEMPOOL || state == SessionState::MEMPOOL ||
           state == SessionState::CONFIRMED || state == SessionState::PENDING_PROVIDER ||
           state == SessionState::CANCELED_SAFE || state == SessionState::CONFLICTED;
}

bool IsAttemptObservationTarget(AttemptState state)
{
    return state == AttemptState::BROADCAST || state == AttemptState::STEMPOOL ||
           state == AttemptState::MEMPOOL || state == AttemptState::CONFLICTED;
}

} // namespace

bool CanApplyChainObservation(SessionState from, SessionState to)
{
    if (!IsKnownState(from) || !IsKnownState(to)) return false;
    const bool may_hold_final = from == SessionState::AUTHORIZED ||
                                from == SessionState::DGB_COMMITTING ||
                                IsSessionObservationTarget(from);
    return may_hold_final && (from == to || IsSessionObservationTarget(to));
}

bool CanApplyChainObservation(AttemptState from, AttemptState to)
{
    if (!IsKnownState(from) || !IsKnownState(to)) return false;
    const bool holds_final = from == AttemptState::PROVIDER_SIGNED ||
                             from == AttemptState::FINAL_COMMITTED ||
                             IsAttemptObservationTarget(from);
    return holds_final && (from == to || IsAttemptObservationTarget(to));
}

bool CanCloseUnsigned(ClosureSide side, AttemptState from, AttemptState to)
{
    if (side != ClosureSide::CLIENT && side != ClosureSide::PROVIDER) return false;
    if (to != AttemptState::REJECTED && to != AttemptState::QUOTE_EXPIRED) return false;
    if (from == AttemptState::REJECTED) return to == AttemptState::REJECTED;
    if (from == AttemptState::QUOTE_EXPIRED) return true;
    if (from == AttemptState::QUOTED) return true;
    if (side == ClosureSide::CLIENT) {
        return from == AttemptState::CANDIDATE && to == AttemptState::REJECTED;
    }
    return from == AttemptState::USER_SIGNED || from == AttemptState::USER_PSBT_ACCEPTED;
}

bool CanCloseUnsigned(ClosureSide side, SessionState from)
{
    switch (side) {
    case ClosureSide::CLIENT:
        return IsBeforeProviderPending(from);
    case ClosureSide::PROVIDER:
        return IsBeforeProviderPending(from) || from == SessionState::PENDING_PROVIDER;
    }
    return false;
}

bool CanReturnUnsignedToReservation(SessionState from)
{
    return from != SessionState::CREATED && IsBeforeProviderPending(from);
}

bool StateRuleAllows(StateRule rule, SessionState from, SessionState to)
{
    if (!IsKnownState(from) || !IsKnownState(to)) return false;
    if (from == to) return true;
    switch (rule) {
    case StateRule::WORKFLOW: return CanTransition(from, to);
    case StateRule::PROVIDER_FINAL: return false;
    case StateRule::CHAIN_OBSERVATION: return CanApplyChainObservation(from, to);
    case StateRule::CLIENT_UNSIGNED_CLOSURE:
        return to == SessionState::FAILED && CanCloseUnsigned(ClosureSide::CLIENT, from);
    case StateRule::PROVIDER_UNSIGNED_CLOSURE:
        return to == SessionState::FAILED && CanCloseUnsigned(ClosureSide::PROVIDER, from);
    case StateRule::RETURN_TO_RESERVATION:
        return to == SessionState::INPUTS_RESERVED && CanReturnUnsignedToReservation(from);
    case StateRule::CLIENT_LOCAL_SIGNATURE_CLOSURE:
        return from == SessionState::PENDING_PROVIDER && to == SessionState::FAILED;
    case StateRule::PROVIDER_FIRST_CONFLICT:
        return from == SessionState::INPUTS_RESERVED && to == SessionState::CONFLICTED;
    case StateRule::PROVIDER_FIRST_CONFIRMED:
        return from == SessionState::INPUTS_RESERVED && to == SessionState::CONFIRMED;
    }
    return false;
}

bool StateRuleAllows(StateRule rule, AttemptState from, AttemptState to)
{
    if (!IsKnownState(from) || !IsKnownState(to)) return false;
    if (from == to) return true;
    switch (rule) {
    case StateRule::WORKFLOW: return CanTransition(from, to);
    case StateRule::PROVIDER_FINAL: return to == AttemptState::PROVIDER_SIGNED && CanAdoptProviderFinal(from);
    case StateRule::CHAIN_OBSERVATION: return CanApplyChainObservation(from, to);
    case StateRule::CLIENT_UNSIGNED_CLOSURE: return CanCloseUnsigned(ClosureSide::CLIENT, from, to);
    case StateRule::PROVIDER_UNSIGNED_CLOSURE: return CanCloseUnsigned(ClosureSide::PROVIDER, from, to);
    case StateRule::RETURN_TO_RESERVATION: return false;
    case StateRule::CLIENT_LOCAL_SIGNATURE_CLOSURE:
        return from == AttemptState::USER_SIGNED && to == AttemptState::REJECTED;
    case StateRule::PROVIDER_FIRST_CONFLICT:
        return from == AttemptState::QUOTED && to == AttemptState::CONFLICTED;
    case StateRule::PROVIDER_FIRST_CONFIRMED:
        return from == AttemptState::QUOTED && to == AttemptState::MEMPOOL;
    }
    return false;
}

bool ApplyState(PaymentSession& session, SessionState to, StateRule rule)
{
    if ((rule == StateRule::PROVIDER_FIRST_CONFLICT || rule == StateRule::PROVIDER_FIRST_CONFIRMED) &&
        !session.provider_side) return false;
    if (rule == StateRule::CLIENT_LOCAL_SIGNATURE_CLOSURE &&
        (session.provider_side || session.pending_phase != PendingPhase::CLIENT_SIGNATURE_LOCAL)) return false;
    if (!StateRuleAllows(rule, session.state, to)) return false;
    session.state = to;
    return true;
}

bool ApplyState(ProviderAttempt& attempt, AttemptState to, StateRule rule)
{
    if ((rule == StateRule::PROVIDER_FIRST_CONFLICT || rule == StateRule::PROVIDER_FIRST_CONFIRMED) &&
        attempt.version != ProviderAttempt::PROVIDER_FIRST_VERSION) return false;
    if (!StateRuleAllows(rule, attempt.state, to)) return false;
    attempt.state = to;
    return true;
}

StateRule UnsignedClosureRule(const PaymentSession& session)
{
    return session.provider_side ? StateRule::PROVIDER_UNSIGNED_CLOSURE : StateRule::CLIENT_UNSIGNED_CLOSURE;
}

void RestoreSessionFromTombstone(PaymentSession& session, const IdempotencyTombstone& tombstone)
{
    session.request_id = tombstone.request_id;
    session.session_id = tombstone.session_id;
    session.canonical_request_hash = tombstone.canonical_request_hash;
    session.fee_mode_requested = tombstone.fee_mode_requested;
    session.fee_mode_used = tombstone.fee_mode_used;
    session.requested_amount = tombstone.requested_amount;
    session.subtract_paymaster_fee_from_amount = tombstone.subtract_paymaster_fee_from_amount;
    session.send_all_spendable_dd = tombstone.send_all_spendable_dd;
    session.state = tombstone.final_state;
    if (tombstone.final_state == SessionState::CANCELED_SAFE) {
        session.recovery_txid = tombstone.final_txid;
    } else {
        session.final_txid = tombstone.final_txid;
    }
}

std::optional<SessionState> ParseSessionStateName(std::string_view name)
{
    for (const SessionState state : {SessionState::CREATED, SessionState::INPUTS_RESERVED,
             SessionState::AWAITING_WALLET_UNLOCK, SessionState::AWAITING_USER_SIGNATURE,
             SessionState::AUTHORIZED, SessionState::DGB_COMMITTING, SessionState::STEMPOOL,
             SessionState::MEMPOOL, SessionState::CONFIRMED, SessionState::PENDING_PROVIDER,
             SessionState::FAILED, SessionState::CANCELED_SAFE, SessionState::CONFLICTED}) {
        if (SessionStateName(state) == name) return state;
    }
    return std::nullopt;
}

std::optional<int64_t> ClientRecoverySuggestedAt(SessionState state, int64_t created_at)
{
    if (state == SessionState::FAILED || state == SessionState::CONFLICTED) return 0;
    if ((state == SessionState::AUTHORIZED || state == SessionState::PENDING_PROVIDER) &&
        created_at > 0 && created_at <= std::numeric_limits<int64_t>::max() - CLIENT_ACTIVE_SEND_SECONDS) {
        return created_at + CLIENT_ACTIVE_SEND_SECONDS;
    }
    return std::nullopt;
}

std::string_view SessionStateName(SessionState state)
{
    switch (state) {
    case SessionState::CREATED: return "CREATED";
    case SessionState::INPUTS_RESERVED: return "INPUTS_RESERVED";
    case SessionState::AWAITING_WALLET_UNLOCK: return "AWAITING_WALLET_UNLOCK";
    case SessionState::AWAITING_USER_SIGNATURE: return "AWAITING_USER_SIGNATURE";
    case SessionState::AUTHORIZED: return "AUTHORIZED";
    case SessionState::DGB_COMMITTING: return "DGB_COMMITTING";
    case SessionState::STEMPOOL: return "STEMPOOL";
    case SessionState::MEMPOOL: return "MEMPOOL";
    case SessionState::CONFIRMED: return "CONFIRMED";
    case SessionState::PENDING_PROVIDER: return "PENDING_PROVIDER";
    case SessionState::FAILED: return "FAILED";
    case SessionState::CANCELED_SAFE: return "CANCELED_SAFE";
    case SessionState::CONFLICTED: return "CONFLICTED";
    }
    return "UNKNOWN";
}

std::string_view PendingPhaseName(PendingPhase phase)
{
    switch (phase) {
    case PendingPhase::NONE: return "NONE";
    case PendingPhase::USER_SIGNATURE_SENT: return "USER_SIGNATURE_SENT";
    case PendingPhase::PROVIDER_SIGNED_KNOWN: return "PROVIDER_SIGNED_KNOWN";
    case PendingPhase::PENDING_NETWORK: return "PENDING_NETWORK";
    case PendingPhase::CANCEL_MEMPOOL: return "CANCEL_MEMPOOL";
    case PendingPhase::CLIENT_SIGNATURE_LOCAL: return "CLIENT_SIGNATURE_LOCAL";
    }
    return "UNKNOWN";
}

std::string_view AttemptStateName(AttemptState state)
{
    switch (state) {
    case AttemptState::CANDIDATE: return "CANDIDATE";
    case AttemptState::QUOTED: return "QUOTED";
    case AttemptState::USER_SIGNED: return "USER_SIGNED";
    case AttemptState::USER_PSBT_ACCEPTED: return "USER_PSBT_ACCEPTED";
    case AttemptState::PROVIDER_SIGNED: return "PROVIDER_SIGNED";
    case AttemptState::FINAL_COMMITTED: return "FINAL_COMMITTED";
    case AttemptState::BROADCAST: return "BROADCAST";
    case AttemptState::STEMPOOL: return "STEMPOOL";
    case AttemptState::MEMPOOL: return "MEMPOOL";
    case AttemptState::REJECTED: return "REJECTED";
    case AttemptState::QUOTE_EXPIRED: return "QUOTE_EXPIRED";
    case AttemptState::AMBIGUOUS: return "AMBIGUOUS";
    case AttemptState::CONFLICTED: return "CONFLICTED";
    }
    return "UNKNOWN";
}

} // namespace DigiDollar::Paymaster
