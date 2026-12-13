// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.

#include <config/digibyte-config.h>

#ifdef ENABLE_WALLET
#include <wallet/test/paymaster_chain.h>

#include <wallet/paymasterprovider.h>
#include <wallet/paymasterstore_internal.h>
#include <wallet/wallet.h>

#include <algorithm>
#include <set>

namespace wallet::test {
using namespace DigiDollar::Paymaster;
using paymaster_store::internal::Abort;
using paymaster_store::internal::IsFinalResultStatus;

bool PaymasterLegacyFixtureAccess::ReserveInputs(PaymasterStore& store, const std::string& request_id,
        const std::vector<std::pair<COutPoint, DigiDollar::Paymaster::ReservationRole>>& inputs,
        DigiDollar::Paymaster::FeeMode used_mode, int64_t now, std::string& error)
{
    error.clear();
    if (inputs.empty()) {
        error = "PAYMASTER_NO_RESERVED_INPUTS";
        return false;
    }

    CWallet& wallet = store.m_wallet;
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    PaymentSession session;
    if (!batch.ReadPaymasterSession(request_id, session)) {
        error = "PAYMASTER_SESSION_NOT_FOUND";
        return false;
    }

    std::set<COutPoint> unique;
    std::vector<InputReservation> reservations;
    reservations.reserve(inputs.size());
    std::vector<COutPoint> user_inputs;
    for (const auto& [outpoint, role] : inputs) {
        if (outpoint.IsNull() || !unique.insert(outpoint).second) {
            error = "PAYMASTER_INVALID_RESERVED_INPUT";
            return false;
        }
        InputReservation existing;
        const auto reservation_status = batch.ReadPaymasterReservationWithStatus(outpoint, existing);
        if (reservation_status != DatabaseReadStatus::FOUND && reservation_status != DatabaseReadStatus::NOT_FOUND) {
            error = "PAYMASTER_RESERVATION_DATABASE_READ";
            return false;
        }
        const bool occupied = reservation_status == DatabaseReadStatus::FOUND;
        const bool ours = occupied && existing.session_id == session.session_id;
        const bool ordinary_lock = role == ReservationRole::USER_DD
            ? wallet.IsManuallyLockedCoin(outpoint) : wallet.IsOrdinaryLockedCoin(outpoint);
        if ((occupied && !ours) || ordinary_lock || (!ours && IsPaymasterInputReserved(wallet, outpoint))) {
            error = "PAYMASTER_INPUT_ALREADY_RESERVED";
            return false;
        }
        reservations.push_back({InputReservation::CURRENT_VERSION, outpoint, request_id, session.session_id, role, false, now});
        if (role == ReservationRole::USER_DD || role == ReservationRole::USER_DGB) user_inputs.push_back(outpoint);
    }

    if (session.state == SessionState::INPUTS_RESERVED) {
        if (session.user_inputs == user_inputs && session.fee_mode_used == used_mode) return true;
        error = "PAYMASTER_SESSION_INPUT_CONFLICT";
        return false;
    }
    if (!CanTransition(session.state, SessionState::INPUTS_RESERVED)) {
        error = "PAYMASTER_INVALID_SESSION_TRANSITION";
        return false;
    }

    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    for (const auto& reservation : reservations) {
        InputReservation existing;
        if (!batch.ReadPaymasterReservation(reservation.outpoint, existing) &&
            !batch.WritePaymasterReservation(reservation, false)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
        if (!batch.WritePaymasterLockedUTXO(reservation.outpoint)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    session.user_inputs = std::move(user_inputs);
    session.fee_mode_used = used_mode;
    if (!ApplyState(session, SessionState::INPUTS_RESERVED, StateRule::WORKFLOW)) {
        return Abort(batch, error, "PAYMASTER_INVALID_SESSION_TRANSITION");
    }
    session.updated_at = now;
    if (!batch.WritePaymasterSession(session)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    for (const auto& reservation : reservations)
        wallet.LockPaymasterCoin(reservation.outpoint);
    return true;
}

bool PaymasterLegacyFixtureAccess::AddAttempt(PaymasterStore& store, const std::string& request_id,
        DigiDollar::Paymaster::ProviderAttempt attempt, std::string& error)
{
    error.clear();
    CWallet& wallet = store.m_wallet;
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    PaymentSession session;
    if (!batch.ReadPaymasterSession(request_id, session)) {
        error = "PAYMASTER_SESSION_NOT_FOUND";
        return false;
    }
    if (attempt.version != ProviderAttempt::CURRENT_VERSION || attempt.attempt_id.IsNull() ||
        attempt.provider_id.IsNull() || attempt.state != AttemptState::CANDIDATE ||
        attempt.created_at <= 0 || attempt.updated_at != attempt.created_at ||
        !attempt.commit_key.IsNull() || !attempt.client_nonce.IsNull() ||
        !attempt.intent_hash.IsNull() || !attempt.quote_id.IsNull() || !attempt.unsigned_txid.IsNull() ||
        !attempt.template_commitment.IsNull() || !attempt.unsigned_intent.empty() ||
        !attempt.client_manifest.manifest_id.IsNull() ||
        !attempt.provider_manifest.manifest_id.IsNull() ||
        !attempt.accepted_client_manifest_id.IsNull() ||
        attempt.client_manifest_accepted_at != 0 ||
        attempt.provider_signed_at != 0 ||
        !attempt.provider_signed_result.empty() ||
        !attempt.capacity_proof_claim_candidate.empty() ||
        !attempt.quote_response_claim_candidate.empty() ||
        !attempt.quote_request.empty() ||
        !attempt.signed_quote.empty() ||
        !attempt.unsigned_transaction.empty() || !attempt.unsigned_psbt.empty() ||
        !attempt.input_roles.empty() || !attempt.user_signed_psbt.empty() ||
        !attempt.final_transaction.empty() || !attempt.final_txid.IsNull() ||
        attempt.quote_expires_at != 0 || attempt.retry_until != 0) {
        error = "PAYMASTER_INVALID_ATTEMPT";
        return false;
    }
    if (!attempt.session_id.IsNull() && attempt.session_id != session.session_id) {
        error = "PAYMASTER_ATTEMPT_SESSION_CONFLICT";
        return false;
    }
    if (std::find(session.attempt_ids.begin(), session.attempt_ids.end(), attempt.attempt_id) != session.attempt_ids.end()) {
        ProviderAttempt existing;
        if (batch.ReadPaymasterAttempt(attempt.attempt_id, existing) &&
            existing.session_id == session.session_id && existing.provider_id == attempt.provider_id) return true;
        error = "PAYMASTER_ATTEMPT_ID_CONFLICT";
        return false;
    }
    ProviderAttempt collision;
    if (batch.ReadPaymasterAttempt(attempt.attempt_id, collision)) {
        error = "PAYMASTER_ATTEMPT_ID_CONFLICT";
        return false;
    }

    attempt.session_id = session.session_id;
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterAttempt(attempt, false)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    session.attempt_ids.push_back(attempt.attempt_id);
    session.updated_at = std::max(session.updated_at, attempt.created_at);
    if (!batch.WritePaymasterSession(session)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool PaymasterLegacyFixtureAccess::RecordClientFinalObservation(PaymasterStore& store, const std::string& request_id,
        const uint256& attempt_id, bool confirmed, int64_t now, std::string& error)
{
    error.clear();
    if (!IsCanonicalRequestId(request_id) || attempt_id.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_FINAL_OBSERVATION";
        return false;
    }

    CWallet& wallet = store.m_wallet;
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    PaymentSession session;
    ProviderAttempt attempt;
    PaymasterResult result;
    if (!batch.ReadPaymasterSession(request_id, session) || session.provider_side ||
        !batch.ReadPaymasterAttempt(attempt_id, attempt) ||
        attempt.session_id != session.session_id ||
        std::find(session.attempt_ids.begin(), session.attempt_ids.end(), attempt_id) ==
            session.attempt_ids.end() ||
        attempt.final_txid.IsNull() || attempt.final_transaction.empty() ||
        session.final_txid != attempt.final_txid ||
        !batch.ReadPaymasterResult(attempt.commit_key, result) ||
        !IsFinalResultStatus(result.status) || !result.txid ||
        *result.txid != attempt.final_txid) {
        error = batch.HasPaymasterResult(attempt.commit_key) ? "PAYMASTER_FINAL_OBSERVATION_BINDING_MISMATCH" : "PAYMASTER_FINAL_RESULT_MISSING";
        return false;
    }
    if (attempt.state != AttemptState::PROVIDER_SIGNED &&
        attempt.state != AttemptState::FINAL_COMMITTED &&
        attempt.state != AttemptState::BROADCAST &&
        attempt.state != AttemptState::STEMPOOL &&
        attempt.state != AttemptState::MEMPOOL) {
        error = "PAYMASTER_INVALID_FINAL_OBSERVATION_STATE";
        return false;
    }
    if (IsTerminal(session.state) && session.state != SessionState::CONFIRMED) {
        error = "PAYMASTER_INVALID_SESSION_TRANSITION";
        return false;
    }

    const SessionState target_session = confirmed || session.state == SessionState::CONFIRMED ? SessionState::CONFIRMED : SessionState::MEMPOOL;
    const bool write_attempt = attempt.state != AttemptState::MEMPOOL;
    const bool write_session = session.state != target_session ||
                               session.pending_phase != PendingPhase::NONE;
    if (!write_attempt && !write_session) return true;

    if (write_attempt) {
        // A successful node submission proves the intermediate
        // FINAL_COMMITTED/BROADCAST states in one external operation. Publish
        // the highest durable observation together with the session state.
        if (!ApplyState(attempt, AttemptState::MEMPOOL, StateRule::CHAIN_OBSERVATION)) {
            error = "PAYMASTER_INVALID_FINAL_OBSERVATION_STATE";
            return false;
        }
        attempt.updated_at = std::max(attempt.updated_at, now);
    }
    if (write_session) {
        if (!ApplyState(session, target_session, StateRule::WORKFLOW)) {
            error = "PAYMASTER_INVALID_SESSION_TRANSITION";
            return false;
        }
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

bool PaymasterLegacyFixtureAccess::ReserveOperationalSlot(CWallet& wallet, const uint256& reservation_id,
        bool require_carrier, int32_t tip_height, int32_t minimum_confirmations,
        int64_t now, std::vector<DigiDollar::Paymaster::ProviderPoolEntry>& reserved,
        std::string& error)
{
    error.clear();
    reserved.clear();
    if (reservation_id.IsNull() || tip_height < 0 || minimum_confirmations <= 0 || now <= 0) {
        error = "PAYMASTER_INVALID_POOL_RESERVATION";
        return false;
    }
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ProviderPolicy policy;
    std::vector<ProviderPoolEntry> entries;
    if (!batch.ReadPaymasterPolicy(policy)) {
        error = "PAYMASTER_POLICY_NOT_FOUND";
        return false;
    }
    if (!batch.ReadPaymasterProviderPool(entries)) {
        error = "PAYMASTER_POOLS_NOT_PREPARED";
        return false;
    }

    for (const ProviderPoolEntry& entry : entries) {
        if (entry.reservation_id == reservation_id) reserved.push_back(entry);
    }
    if (!reserved.empty()) {
        const size_t expected_count = require_carrier ? 2 : 1;
        const bool exact = reserved.size() == expected_count &&
                           std::all_of(reserved.begin(), reserved.end(), [](const ProviderPoolEntry& entry) {
                               return entry.purpose == PoolPurpose::OPERATIONAL &&
                                      entry.state == PoolEntryState::RESERVED;
                           }) &&
                           std::count_if(reserved.begin(), reserved.end(), [](const ProviderPoolEntry& entry) {
                               return entry.asset == PoolAsset::DGB;
                           }) == 1 &&
                           std::count_if(reserved.begin(), reserved.end(), [](const ProviderPoolEntry& entry) {
                               return entry.asset == PoolAsset::DD_CARRIER;
                           }) == (require_carrier ? 1 : 0);
        if (exact) return true;
        reserved.clear();
        error = "PAYMASTER_POOL_RESERVATION_CONFLICT";
        return false;
    }

    std::set<COutPoint> unavailable;
    if (!ReadUnavailableProviderPoolInputs(wallet, entries, unavailable, error)) return false;
    const auto confirmed_available = [&](const ProviderPoolEntry& entry) {
        return entry.purpose == PoolPurpose::OPERATIONAL &&
               unavailable.count(entry.outpoint) == 0 &&
               entry.state == PoolEntryState::AVAILABLE && entry.confirmation_height > 0 &&
               tip_height - entry.confirmation_height + 1 >= minimum_confirmations;
    };
    std::vector<size_t> candidates(entries.size());
    for (size_t i = 0; i < entries.size(); ++i)
        candidates[i] = i;
    std::sort(candidates.begin(), candidates.end(), [&](size_t a, size_t b) {
        return entries[a].outpoint < entries[b].outpoint;
    });
    std::optional<size_t> dgb_index;
    std::optional<size_t> carrier_index;
    for (const size_t index : candidates) {
        const ProviderPoolEntry& entry = entries[index];
        if (!confirmed_available(entry)) continue;
        if (!dgb_index && entry.asset == PoolAsset::DGB &&
            IsProviderOperationalDGBValue(entry.dgb_value, policy.maximum_network_fee)) {
            dgb_index = index;
        } else if (require_carrier && !carrier_index && entry.asset == PoolAsset::DD_CARRIER &&
                   IsProviderCarrierUsable(entry.carrier_value, &policy)) {
            carrier_index = index;
        }
    }
    if (!dgb_index || (require_carrier && !carrier_index)) {
        error = "PAYMASTER_OPERATIONAL_SLOT_MISSING";
        return false;
    }
    entries[*dgb_index].state = PoolEntryState::RESERVED;
    entries[*dgb_index].reservation_id = reservation_id;
    entries[*dgb_index].updated_at = now;
    reserved.push_back(entries[*dgb_index]);
    if (carrier_index) {
        entries[*carrier_index].state = PoolEntryState::RESERVED;
        entries[*carrier_index].reservation_id = reservation_id;
        entries[*carrier_index].updated_at = now;
        reserved.push_back(entries[*carrier_index]);
    }
    if (!batch.WritePaymasterProviderPool(entries)) {
        reserved.clear();
        error = "PAYMASTER_DATABASE_WRITE";
        return false;
    }
    return true;
}

} // namespace wallet::test
#endif // ENABLE_WALLET
