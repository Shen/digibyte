// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Reservation expiry, authorization-risk, and release invariants. */

#include <boost/test/unit_test.hpp>

#include <paymaster/reservation.h>
#include <streams.h>
#include <version.h>

#include <array>
#include <set>
#include <utility>
#include <vector>

using namespace DigiDollar::Paymaster;

BOOST_AUTO_TEST_SUITE(paymaster_reservation_tests)

namespace {

constexpr std::array SESSION_STATES{
    SessionState::CREATED,
    SessionState::INPUTS_RESERVED,
    SessionState::AWAITING_WALLET_UNLOCK,
    SessionState::AWAITING_USER_SIGNATURE,
    SessionState::AUTHORIZED,
    SessionState::DGB_COMMITTING,
    SessionState::STEMPOOL,
    SessionState::MEMPOOL,
    SessionState::CONFIRMED,
    SessionState::PENDING_PROVIDER,
    SessionState::FAILED,
    SessionState::CANCELED_SAFE,
    SessionState::CONFLICTED,
};

constexpr std::array ATTEMPT_STATES{
    AttemptState::CANDIDATE,
    AttemptState::QUOTED,
    AttemptState::USER_SIGNED,
    AttemptState::USER_PSBT_ACCEPTED,
    AttemptState::PROVIDER_SIGNED,
    AttemptState::FINAL_COMMITTED,
    AttemptState::BROADCAST,
    AttemptState::STEMPOOL,
    AttemptState::MEMPOOL,
    AttemptState::REJECTED,
    AttemptState::QUOTE_EXPIRED,
    AttemptState::AMBIGUOUS,
    AttemptState::CONFLICTED,
};

bool ExpectedSessionTransition(SessionState from, SessionState to)
{
    if (from == to) return true;
    if (from == SessionState::CONFIRMED || from == SessionState::FAILED ||
        from == SessionState::CANCELED_SAFE ||
        from == SessionState::CONFLICTED) {
        return false;
    }
    if (to == SessionState::CONFLICTED) return true;
    switch (from) {
    case SessionState::CREATED:
        return to == SessionState::INPUTS_RESERVED ||
               to == SessionState::FAILED;
    case SessionState::INPUTS_RESERVED:
        return to == SessionState::AWAITING_WALLET_UNLOCK ||
               to == SessionState::AWAITING_USER_SIGNATURE ||
               to == SessionState::AUTHORIZED ||
               to == SessionState::FAILED;
    case SessionState::AWAITING_WALLET_UNLOCK:
        return to == SessionState::AWAITING_USER_SIGNATURE ||
               to == SessionState::AUTHORIZED;
    case SessionState::AWAITING_USER_SIGNATURE:
        return to == SessionState::AWAITING_WALLET_UNLOCK ||
               to == SessionState::AUTHORIZED ||
               to == SessionState::FAILED;
    case SessionState::AUTHORIZED:
        return to == SessionState::DGB_COMMITTING ||
               to == SessionState::PENDING_PROVIDER;
    case SessionState::DGB_COMMITTING:
        return to == SessionState::STEMPOOL ||
               to == SessionState::MEMPOOL ||
               to == SessionState::PENDING_PROVIDER;
    case SessionState::STEMPOOL:
        return to == SessionState::MEMPOOL ||
               to == SessionState::CONFIRMED ||
               to == SessionState::PENDING_PROVIDER;
    case SessionState::MEMPOOL:
        return to == SessionState::CONFIRMED ||
               to == SessionState::PENDING_PROVIDER;
    case SessionState::PENDING_PROVIDER:
        return to == SessionState::STEMPOOL ||
               to == SessionState::MEMPOOL ||
               to == SessionState::CONFIRMED ||
               to == SessionState::CANCELED_SAFE;
    case SessionState::CONFIRMED:
    case SessionState::FAILED:
    case SessionState::CANCELED_SAFE:
    case SessionState::CONFLICTED:
        return false;
    }
    return false;
}

bool ExpectedAttemptTransition(AttemptState from, AttemptState to)
{
    if (from == to) return true;
    if (to == AttemptState::CONFLICTED) return true;
    if (from == AttemptState::REJECTED ||
        from == AttemptState::QUOTE_EXPIRED ||
        from == AttemptState::CONFLICTED) {
        return false;
    }
    if ((from == AttemptState::FINAL_COMMITTED ||
         from == AttemptState::BROADCAST ||
         from == AttemptState::STEMPOOL ||
         from == AttemptState::MEMPOOL) &&
        (to == AttemptState::REJECTED ||
         to == AttemptState::AMBIGUOUS)) {
        return false;
    }
    if (to == AttemptState::REJECTED || to == AttemptState::AMBIGUOUS) {
        return true;
    }
    switch (from) {
    case AttemptState::CANDIDATE:
        return to == AttemptState::QUOTED;
    case AttemptState::QUOTED:
        return to == AttemptState::USER_SIGNED ||
               to == AttemptState::QUOTE_EXPIRED;
    case AttemptState::USER_SIGNED:
        return to == AttemptState::USER_PSBT_ACCEPTED;
    case AttemptState::USER_PSBT_ACCEPTED:
        return to == AttemptState::PROVIDER_SIGNED;
    case AttemptState::PROVIDER_SIGNED:
        return to == AttemptState::FINAL_COMMITTED;
    case AttemptState::FINAL_COMMITTED:
        return to == AttemptState::BROADCAST;
    case AttemptState::BROADCAST:
        return to == AttemptState::STEMPOOL || to == AttemptState::MEMPOOL;
    case AttemptState::STEMPOOL:
        return to == AttemptState::MEMPOOL;
    case AttemptState::MEMPOOL:
    case AttemptState::REJECTED:
    case AttemptState::QUOTE_EXPIRED:
    case AttemptState::AMBIGUOUS:
    case AttemptState::CONFLICTED:
        return false;
    }
    return false;
}

} // namespace

BOOST_AUTO_TEST_CASE(state_transition_matrices_reject_unknown_values)
{
    for (const SessionState from : SESSION_STATES) {
        for (const SessionState to : SESSION_STATES) {
            BOOST_CHECK_EQUAL(CanTransition(from, to),
                              ExpectedSessionTransition(from, to));
        }
    }
    const auto unknown_session = static_cast<SessionState>(0xff);
    BOOST_CHECK(!CanTransition(unknown_session, unknown_session));
    for (const SessionState state : SESSION_STATES) {
        BOOST_CHECK(!CanTransition(unknown_session, state));
        BOOST_CHECK(!CanTransition(state, unknown_session));
    }

    for (const AttemptState from : ATTEMPT_STATES) {
        for (const AttemptState to : ATTEMPT_STATES) {
            BOOST_CHECK_EQUAL(CanTransition(from, to),
                              ExpectedAttemptTransition(from, to));
        }
    }
    const auto unknown_attempt = static_cast<AttemptState>(0xff);
    BOOST_CHECK(!CanTransition(unknown_attempt, unknown_attempt));
    for (const AttemptState state : ATTEMPT_STATES) {
        BOOST_CHECK(!CanTransition(unknown_attempt, state));
        BOOST_CHECK(!CanTransition(state, unknown_attempt));
    }
}

BOOST_AUTO_TEST_CASE(session_does_not_release_ambiguous_authorization)
{
    BOOST_CHECK(CanTransition(SessionState::AUTHORIZED, SessionState::PENDING_PROVIDER));
    BOOST_CHECK(!CanTransition(SessionState::PENDING_PROVIDER, SessionState::FAILED));
    BOOST_CHECK(!CanTransition(SessionState::PENDING_PROVIDER, SessionState::INPUTS_RESERVED));
}

BOOST_AUTO_TEST_CASE(relocking_before_user_signature_pauses_same_session)
{
    BOOST_CHECK(CanTransition(SessionState::AWAITING_USER_SIGNATURE,
                              SessionState::AWAITING_WALLET_UNLOCK));
    BOOST_CHECK(CanTransition(SessionState::AWAITING_WALLET_UNLOCK,
                              SessionState::AWAITING_USER_SIGNATURE));
}

BOOST_AUTO_TEST_CASE(mempool_and_stempool_are_not_terminal)
{
    BOOST_CHECK(!IsTerminal(SessionState::STEMPOOL));
    BOOST_CHECK(!IsTerminal(SessionState::MEMPOOL));
    BOOST_CHECK(CanTransition(SessionState::MEMPOOL, SessionState::PENDING_PROVIDER));
    BOOST_CHECK(CanTransition(SessionState::MEMPOOL, SessionState::CONFIRMED));
}

BOOST_AUTO_TEST_CASE(terminal_sessions_are_immutable_except_idempotent_replay)
{
    BOOST_CHECK(CanTransition(SessionState::CONFIRMED, SessionState::CONFIRMED));
    BOOST_CHECK(!CanTransition(SessionState::CONFIRMED, SessionState::MEMPOOL));
    BOOST_CHECK(!CanTransition(SessionState::CANCELED_SAFE, SessionState::CONFIRMED));
}

BOOST_AUTO_TEST_CASE(provider_signs_and_commits_in_order)
{
    BOOST_CHECK(CanTransition(AttemptState::USER_PSBT_ACCEPTED, AttemptState::PROVIDER_SIGNED));
    BOOST_CHECK(CanTransition(AttemptState::PROVIDER_SIGNED, AttemptState::FINAL_COMMITTED));
    BOOST_CHECK(!CanTransition(AttemptState::USER_SIGNED, AttemptState::PROVIDER_SIGNED));
    BOOST_CHECK_EQUAL(AttemptStateName(AttemptState::USER_PSBT_ACCEPTED), "USER_PSBT_ACCEPTED");
}

BOOST_AUTO_TEST_CASE(only_provider_final_evidence_skips_acceptance)
{
    // The ordinary workflow never skips the acceptance step or leaves an
    // ambiguous attempt. A validated provider final is separate, named
    // evidence, and the client store adopts PROVIDER_SIGNED only through it.
    BOOST_CHECK(!CanTransition(AttemptState::AMBIGUOUS, AttemptState::PROVIDER_SIGNED));
    for (const AttemptState state : {AttemptState::USER_SIGNED,
                                     AttemptState::USER_PSBT_ACCEPTED,
                                     AttemptState::AMBIGUOUS}) {
        BOOST_CHECK(CanAdoptProviderFinal(state));
    }
    for (const AttemptState state : {AttemptState::CANDIDATE, AttemptState::QUOTED,
                                     AttemptState::QUOTE_EXPIRED, AttemptState::REJECTED,
                                     AttemptState::CONFLICTED, AttemptState::PROVIDER_SIGNED,
                                     AttemptState::FINAL_COMMITTED, AttemptState::BROADCAST,
                                     AttemptState::STEMPOOL, AttemptState::MEMPOOL}) {
        BOOST_CHECK(!CanAdoptProviderFinal(state));
    }
}

BOOST_AUTO_TEST_CASE(chain_observation_moves_only_among_final_states)
{
    // The node reports where an exact final is. Observation may skip workflow
    // steps and, after a reorganization, leave an observed terminal state,
    // but it never yields a state that releases inputs or reopens signing.
    const std::set<SessionState> session_sources{
        SessionState::AUTHORIZED, SessionState::DGB_COMMITTING, SessionState::STEMPOOL,
        SessionState::MEMPOOL, SessionState::CONFIRMED, SessionState::PENDING_PROVIDER,
        SessionState::CANCELED_SAFE, SessionState::CONFLICTED};
    const std::set<SessionState> session_targets{
        SessionState::STEMPOOL, SessionState::MEMPOOL, SessionState::CONFIRMED,
        SessionState::PENDING_PROVIDER, SessionState::CANCELED_SAFE, SessionState::CONFLICTED};
    for (const SessionState from : SESSION_STATES) {
        for (const SessionState to : SESSION_STATES) {
            const bool expected = session_sources.count(from) > 0 &&
                                  (from == to || session_targets.count(to) > 0);
            BOOST_CHECK_MESSAGE(CanApplyChainObservation(from, to) == expected,
                                SessionStateName(from) << " -> " << SessionStateName(to));
        }
    }
    BOOST_CHECK(!CanTransition(SessionState::CONFIRMED, SessionState::MEMPOOL));
    BOOST_CHECK(CanApplyChainObservation(SessionState::CONFIRMED, SessionState::MEMPOOL));
    BOOST_CHECK(CanApplyChainObservation(SessionState::CANCELED_SAFE, SessionState::CONFIRMED));
    BOOST_CHECK(CanApplyChainObservation(SessionState::AUTHORIZED, SessionState::CONFIRMED));
    BOOST_CHECK(!CanApplyChainObservation(SessionState::PENDING_PROVIDER, SessionState::FAILED));
    BOOST_CHECK(!CanApplyChainObservation(SessionState::CONFIRMED, SessionState::INPUTS_RESERVED));
    BOOST_CHECK(!CanApplyChainObservation(SessionState::FAILED, SessionState::CONFIRMED));
    BOOST_CHECK(!CanApplyChainObservation(SessionState::INPUTS_RESERVED, SessionState::MEMPOOL));

    const std::set<AttemptState> attempt_sources{
        AttemptState::PROVIDER_SIGNED, AttemptState::FINAL_COMMITTED, AttemptState::BROADCAST,
        AttemptState::STEMPOOL, AttemptState::MEMPOOL, AttemptState::CONFLICTED};
    const std::set<AttemptState> attempt_targets{
        AttemptState::BROADCAST, AttemptState::STEMPOOL, AttemptState::MEMPOOL,
        AttemptState::CONFLICTED};
    for (const AttemptState from : ATTEMPT_STATES) {
        for (const AttemptState to : ATTEMPT_STATES) {
            const bool expected = attempt_sources.count(from) > 0 &&
                                  (from == to || attempt_targets.count(to) > 0);
            BOOST_CHECK_MESSAGE(CanApplyChainObservation(from, to) == expected,
                                AttemptStateName(from) << " -> " << AttemptStateName(to));
        }
    }
    // A forward skip and a reorganization demotion that the workflow refuses.
    BOOST_CHECK(!CanTransition(AttemptState::FINAL_COMMITTED, AttemptState::MEMPOOL));
    BOOST_CHECK(CanApplyChainObservation(AttemptState::FINAL_COMMITTED, AttemptState::MEMPOOL));
    BOOST_CHECK(!CanTransition(AttemptState::MEMPOOL, AttemptState::BROADCAST));
    BOOST_CHECK(CanApplyChainObservation(AttemptState::MEMPOOL, AttemptState::BROADCAST));
    BOOST_CHECK(CanApplyChainObservation(AttemptState::CONFLICTED, AttemptState::MEMPOOL));
    BOOST_CHECK(!CanApplyChainObservation(AttemptState::MEMPOOL, AttemptState::REJECTED));
    BOOST_CHECK(!CanApplyChainObservation(AttemptState::MEMPOOL, AttemptState::AMBIGUOUS));
    // A client that sees its own confirmed final first adopts it as
    // provider-signed evidence, then observes it; neither rule alone skips both.
    for (const AttemptState state : {AttemptState::USER_SIGNED,
                                     AttemptState::USER_PSBT_ACCEPTED,
                                     AttemptState::AMBIGUOUS}) {
        BOOST_CHECK(CanAdoptProviderFinal(state));
        BOOST_CHECK(!CanApplyChainObservation(state, AttemptState::MEMPOOL));
    }
    BOOST_CHECK(CanApplyChainObservation(AttemptState::PROVIDER_SIGNED, AttemptState::MEMPOOL));

    const auto unknown_session = static_cast<SessionState>(0xff);
    const auto unknown_attempt = static_cast<AttemptState>(0xff);
    BOOST_CHECK(!CanApplyChainObservation(unknown_session, unknown_session));
    BOOST_CHECK(!CanApplyChainObservation(unknown_attempt, unknown_attempt));
    for (const SessionState state : SESSION_STATES) {
        BOOST_CHECK(!CanApplyChainObservation(unknown_session, state));
        BOOST_CHECK(!CanApplyChainObservation(state, unknown_session));
    }
    for (const AttemptState state : ATTEMPT_STATES) {
        BOOST_CHECK(!CanApplyChainObservation(unknown_attempt, state));
        BOOST_CHECK(!CanApplyChainObservation(state, unknown_attempt));
    }
}

BOOST_AUTO_TEST_CASE(unsigned_closure_releases_only_the_side_that_never_signed)
{
    using AttemptPair = std::pair<AttemptState, AttemptState>;
    const std::set<AttemptPair> closed{
        {AttemptState::REJECTED, AttemptState::REJECTED},
        {AttemptState::QUOTE_EXPIRED, AttemptState::QUOTE_EXPIRED},
        {AttemptState::QUOTE_EXPIRED, AttemptState::REJECTED},
        {AttemptState::QUOTED, AttemptState::REJECTED},
        {AttemptState::QUOTED, AttemptState::QUOTE_EXPIRED}};
    std::set<AttemptPair> client{closed};
    client.insert({AttemptState::CANDIDATE, AttemptState::REJECTED});
    std::set<AttemptPair> provider{closed};
    for (const AttemptState signed_by_user : {AttemptState::USER_SIGNED,
                                              AttemptState::USER_PSBT_ACCEPTED}) {
        provider.insert({signed_by_user, AttemptState::REJECTED});
        provider.insert({signed_by_user, AttemptState::QUOTE_EXPIRED});
    }
    for (const AttemptState from : ATTEMPT_STATES) {
        for (const AttemptState to : ATTEMPT_STATES) {
            BOOST_CHECK_MESSAGE(CanCloseUnsigned(ClosureSide::CLIENT, from, to) ==
                                    (client.count({from, to}) > 0),
                                "client " << AttemptStateName(from) << " -> " << AttemptStateName(to));
            BOOST_CHECK_MESSAGE(CanCloseUnsigned(ClosureSide::PROVIDER, from, to) ==
                                    (provider.count({from, to}) > 0),
                                "provider " << AttemptStateName(from) << " -> " << AttemptStateName(to));
        }
    }
    // The provider closes an attempt the user signed but it never did; the
    // client never releases its inputs after its own signature.
    BOOST_CHECK(!CanTransition(AttemptState::USER_PSBT_ACCEPTED, AttemptState::QUOTE_EXPIRED));
    BOOST_CHECK(CanCloseUnsigned(ClosureSide::PROVIDER, AttemptState::USER_PSBT_ACCEPTED,
                                 AttemptState::QUOTE_EXPIRED));
    BOOST_CHECK(CanTransition(AttemptState::USER_SIGNED, AttemptState::REJECTED));
    BOOST_CHECK(!CanCloseUnsigned(ClosureSide::CLIENT, AttemptState::USER_SIGNED,
                                  AttemptState::REJECTED));

    const std::set<SessionState> before_pending{
        SessionState::CREATED, SessionState::INPUTS_RESERVED,
        SessionState::AWAITING_WALLET_UNLOCK, SessionState::AWAITING_USER_SIGNATURE,
        SessionState::AUTHORIZED};
    for (const SessionState from : SESSION_STATES) {
        BOOST_CHECK_MESSAGE(CanCloseUnsigned(ClosureSide::CLIENT, from) == (before_pending.count(from) > 0),
                            "client " << SessionStateName(from));
        BOOST_CHECK_MESSAGE(CanCloseUnsigned(ClosureSide::PROVIDER, from) ==
                                (before_pending.count(from) > 0 || from == SessionState::PENDING_PROVIDER),
                            "provider " << SessionStateName(from));
        BOOST_CHECK_MESSAGE(CanReturnUnsignedToReservation(from) ==
                                (before_pending.count(from) > 0 && from != SessionState::CREATED),
                            "return " << SessionStateName(from));
    }
    BOOST_CHECK(!CanTransition(SessionState::PENDING_PROVIDER, SessionState::FAILED));
    BOOST_CHECK(!CanCloseUnsigned(ClosureSide::CLIENT, SessionState::PENDING_PROVIDER));
    BOOST_CHECK(CanCloseUnsigned(ClosureSide::PROVIDER, SessionState::PENDING_PROVIDER));
    BOOST_CHECK(!CanTransition(SessionState::AUTHORIZED, SessionState::INPUTS_RESERVED));
    BOOST_CHECK(CanReturnUnsignedToReservation(SessionState::AUTHORIZED));

    const auto unknown_side = static_cast<ClosureSide>(0xff);
    const auto unknown_session = static_cast<SessionState>(0xff);
    const auto unknown_attempt = static_cast<AttemptState>(0xff);
    BOOST_CHECK(!CanReturnUnsignedToReservation(unknown_session));
    for (const ClosureSide side : {ClosureSide::CLIENT, ClosureSide::PROVIDER, unknown_side}) {
        BOOST_CHECK(!CanCloseUnsigned(side, unknown_session));
        BOOST_CHECK(!CanCloseUnsigned(side, unknown_attempt, AttemptState::REJECTED));
        BOOST_CHECK(!CanCloseUnsigned(side, AttemptState::QUOTED, unknown_attempt));
    }
    for (const SessionState state : SESSION_STATES) {
        BOOST_CHECK(!CanCloseUnsigned(unknown_side, state));
    }
    for (const AttemptState from : ATTEMPT_STATES) {
        for (const AttemptState to : ATTEMPT_STATES) {
            BOOST_CHECK(!CanCloseUnsigned(unknown_side, from, to));
        }
    }
}

BOOST_AUTO_TEST_CASE(apply_state_changes_only_what_the_named_rule_allows)
{
    const std::vector<StateRule> rules{StateRule::WORKFLOW, StateRule::PROVIDER_FINAL,
        StateRule::CHAIN_OBSERVATION, StateRule::CLIENT_UNSIGNED_CLOSURE,
        StateRule::PROVIDER_UNSIGNED_CLOSURE, StateRule::RETURN_TO_RESERVATION};
    const auto session_rule = [](StateRule rule, SessionState from, SessionState to) {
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
        }
        return false;
    };
    const auto attempt_rule = [](StateRule rule, AttemptState from, AttemptState to) {
        if (from == to) return true;
        switch (rule) {
        case StateRule::WORKFLOW: return CanTransition(from, to);
        case StateRule::PROVIDER_FINAL: return to == AttemptState::PROVIDER_SIGNED && CanAdoptProviderFinal(from);
        case StateRule::CHAIN_OBSERVATION: return CanApplyChainObservation(from, to);
        case StateRule::CLIENT_UNSIGNED_CLOSURE: return CanCloseUnsigned(ClosureSide::CLIENT, from, to);
        case StateRule::PROVIDER_UNSIGNED_CLOSURE: return CanCloseUnsigned(ClosureSide::PROVIDER, from, to);
        case StateRule::RETURN_TO_RESERVATION: return false;
        }
        return false;
    };
    for (const StateRule rule : rules) {
        for (const SessionState from : SESSION_STATES) {
            for (const SessionState to : SESSION_STATES) {
                const bool allowed = session_rule(rule, from, to);
                BOOST_CHECK_EQUAL(StateRuleAllows(rule, from, to), allowed);
                PaymentSession session;
                session.state = from;
                BOOST_CHECK_EQUAL(ApplyState(session, to, rule), allowed);
                BOOST_CHECK(session.state == (allowed ? to : from));
            }
        }
        for (const AttemptState from : ATTEMPT_STATES) {
            for (const AttemptState to : ATTEMPT_STATES) {
                const bool allowed = attempt_rule(rule, from, to);
                BOOST_CHECK_EQUAL(StateRuleAllows(rule, from, to), allowed);
                ProviderAttempt attempt;
                attempt.state = from;
                BOOST_CHECK_EQUAL(ApplyState(attempt, to, rule), allowed);
                BOOST_CHECK(attempt.state == (allowed ? to : from));
            }
        }
        // Unknown values never change a record, not even to themselves.
        const auto unknown_session = static_cast<SessionState>(0xff);
        const auto unknown_attempt = static_cast<AttemptState>(0xff);
        BOOST_CHECK(!StateRuleAllows(rule, unknown_session, unknown_session));
        BOOST_CHECK(!StateRuleAllows(rule, SessionState::CREATED, unknown_session));
        BOOST_CHECK(!StateRuleAllows(rule, unknown_attempt, unknown_attempt));
        BOOST_CHECK(!StateRuleAllows(rule, AttemptState::CANDIDATE, unknown_attempt));
    }
    // An unknown rule allows only the unchanged state.
    const auto unknown_rule = static_cast<StateRule>(0xff);
    BOOST_CHECK(StateRuleAllows(unknown_rule, SessionState::CREATED, SessionState::CREATED));
    BOOST_CHECK(!StateRuleAllows(unknown_rule, SessionState::CREATED, SessionState::INPUTS_RESERVED));
    BOOST_CHECK(!StateRuleAllows(unknown_rule, AttemptState::CANDIDATE, AttemptState::QUOTED));

    PaymentSession client;
    BOOST_CHECK(UnsignedClosureRule(client) == StateRule::CLIENT_UNSIGNED_CLOSURE);
    client.provider_side = true;
    BOOST_CHECK(UnsignedClosureRule(client) == StateRule::PROVIDER_UNSIGNED_CLOSURE);
}

BOOST_AUTO_TEST_CASE(tombstone_restore_copies_the_final_without_a_transition)
{
    IdempotencyTombstone tombstone;
    tombstone.request_id = "550e8400-e29b-41d4-a716-446655440000";
    tombstone.session_id = uint256::ONE;
    tombstone.final_txid = uint256S("aa");
    for (const SessionState final_state : {SessionState::CONFIRMED, SessionState::FAILED,
                                           SessionState::CANCELED_SAFE, SessionState::CONFLICTED}) {
        tombstone.final_state = final_state;
        PaymentSession session;
        session.attempt_ids = {uint256S("bb")};
        RestoreSessionFromTombstone(session, tombstone);
        BOOST_CHECK(session.state == final_state);
        BOOST_CHECK_EQUAL(session.request_id, tombstone.request_id);
        BOOST_CHECK(session.session_id == tombstone.session_id);
        BOOST_CHECK(session.attempt_ids == std::vector<uint256>{uint256S("bb")});
        const bool canceled = final_state == SessionState::CANCELED_SAFE;
        BOOST_CHECK(session.recovery_txid == (canceled ? tombstone.final_txid : uint256{}));
        BOOST_CHECK(session.final_txid == (canceled ? uint256{} : tombstone.final_txid));
    }
}

BOOST_AUTO_TEST_CASE(final_attempt_states_cannot_be_overwritten_by_negative_results)
{
    for (const AttemptState state : {AttemptState::FINAL_COMMITTED,
                                     AttemptState::BROADCAST,
                                     AttemptState::STEMPOOL,
                                     AttemptState::MEMPOOL}) {
        BOOST_CHECK(!CanTransition(state, AttemptState::REJECTED));
        BOOST_CHECK(!CanTransition(state, AttemptState::AMBIGUOUS));
        BOOST_CHECK(CanTransition(state, state));
    }
    BOOST_CHECK(CanTransition(AttemptState::USER_PSBT_ACCEPTED,
                              AttemptState::AMBIGUOUS));
}

BOOST_AUTO_TEST_CASE(absent_capacity_snapshot_is_serializable_but_unknown_model_is_rejected)
{
    ProviderAttempt attempt;
    CDataStream attempt_stream{SER_NETWORK, ::PROTOCOL_VERSION};
    BOOST_CHECK_NO_THROW(attempt_stream << attempt);

    ValidatedCapacitySnapshot snapshot;
    CDataStream snapshot_stream{SER_NETWORK, ::PROTOCOL_VERSION};
    snapshot_stream << snapshot;
    const auto span = MakeUCharSpan(snapshot_stream);
    std::vector<unsigned char> encoded{span.begin(), span.end()};
    BOOST_REQUIRE_GE(encoded.size(), 2U);
    // The V2 funding model is the penultimate field (before the bool). An
    // unknown value received from disk or a peer must remain fail-closed.
    encoded[encoded.size() - 2] = 0xff;
    ValidatedCapacitySnapshot decoded;
    SpanReader reader{::PROTOCOL_VERSION, encoded};
    BOOST_CHECK_THROW(reader >> decoded, std::ios_base::failure);
}

BOOST_AUTO_TEST_SUITE_END()
