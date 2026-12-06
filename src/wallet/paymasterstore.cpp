// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Durable Paymaster state and atomic wallet-database transitions.
 *
 * The store is the authority for sessions, attempts, manifests, reservations,
 * provider pools, and safety ledgers. Methods are designed for exact replay:
 * either the complete state transition is persisted in one WalletBatch or no
 * new signing/spending authority becomes visible after restart.
 */

#include <wallet/paymasterstore.h>
#include <wallet/paymasterstore_internal.h>

#include <chainparams.h>
#include <digidollar/digidollar.h>
#include <digidollar/validation.h>
#include <hash.h>
#include <node/context.h>
#include <paymaster/protocol.h>
#include <paymaster/psbt.h>
#include <paymaster/validation.h>
#include <paymaster/wire.h>
#include <random.h>
#include <streams.h>
#include <tinyformat.h>
#include <util/time.h>
#include <version.h>
#include <wallet/paymasterconflicts.h>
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

namespace {
DatabaseReadStatus ReadProtectedPaymasterInputs(const CWallet& wallet, WalletBatch& batch, std::set<COutPoint>& inputs)
{
    inputs.clear();
    std::vector<ProviderPoolEntry> pool;
    const auto pool_status = batch.ReadPaymasterProviderPoolWithStatus(pool);
    if (pool_status != DatabaseReadStatus::FOUND && pool_status != DatabaseReadStatus::NOT_FOUND) return pool_status;
    for (const auto& entry : pool)
        if (IsActiveProviderPoolState(entry.state)) inputs.insert(entry.outpoint);
    std::set<COutPoint> historical;
    const auto history_status = batch.ReadPaymasterPoolHistoryInputs(wallet, historical);
    if (history_status != DatabaseReadStatus::FOUND && history_status != DatabaseReadStatus::NOT_FOUND) return history_status;
    if (history_status == DatabaseReadStatus::FOUND) {
        inputs.insert(historical.begin(), historical.end());
    }
    PaymasterMaintenanceExecution execution;
    const auto execution_status = batch.ReadPaymasterMaintenanceExecutionWithStatus(execution);
    if (execution_status != DatabaseReadStatus::FOUND && execution_status != DatabaseReadStatus::NOT_FOUND) return execution_status;
    if (execution_status == DatabaseReadStatus::FOUND) {
        for (const auto& leg : execution.legs) {
            CMutableTransaction transaction;
            SpanReader stream{::PROTOCOL_VERSION, leg.transaction};
            stream >> transaction;
            for (const auto& input : transaction.vin) inputs.insert(input.prevout);
        }
        return DatabaseReadStatus::FOUND;
    }
    return pool_status;
}
} // namespace

// Wallet coin selection calls these helpers before it knows which Paymaster
// workflow owns an output. Keep this view deliberately conservative: both an
// explicit reservation and every live pool state make the outpoint unavailable
// to ordinary sends.
PaymasterInputReservations::PaymasterInputReservations(const CWallet* wallet)
    : m_wallet{wallet}
{
}

PaymasterInputReservations::~PaymasterInputReservations() = default;

bool PaymasterInputReservations::IsReserved(const COutPoint& outpoint)
{
    return GetReservationStatus(outpoint) != DatabaseReadStatus::NOT_FOUND;
}

DatabaseReadStatus PaymasterInputReservations::GetInputReservationStatus(const COutPoint& outpoint)
{
    if (!m_wallet) return DatabaseReadStatus::NOT_FOUND;
    AssertLockHeld(m_wallet->cs_wallet);
    if (!m_batch) m_batch = std::make_unique<WalletBatch>(m_wallet->GetDatabase());
    InputReservation reservation;
    return m_batch->ReadPaymasterReservationWithStatus(outpoint, reservation);
}

DatabaseReadStatus PaymasterInputReservations::GetReservationStatus(const COutPoint& outpoint)
{
    if (!m_wallet) return DatabaseReadStatus::NOT_FOUND;
    const DatabaseReadStatus reservation_status{GetInputReservationStatus(outpoint)};
    if (reservation_status != DatabaseReadStatus::NOT_FOUND) return reservation_status;
    if (!m_pool_loaded) {
        m_pool_status = ReadProtectedPaymasterInputs(*m_wallet, *m_batch, m_pool_inputs);
        m_pool_loaded = true;
    }
    // AVAILABLE pool entries are dedicated liquidity too. An unreadable pool
    // conservatively protects every input, exactly as the single-input check.
    if (m_pool_status != DatabaseReadStatus::FOUND && m_pool_status != DatabaseReadStatus::NOT_FOUND) return m_pool_status;
    return m_pool_inputs.count(outpoint) != 0 ? DatabaseReadStatus::FOUND : DatabaseReadStatus::NOT_FOUND;
}

bool IsPaymasterInputReserved(const CWallet& wallet, const COutPoint& outpoint)
{
    LOCK(wallet.cs_wallet);
    PaymasterInputReservations reservations{&wallet};
    return reservations.IsReserved(outpoint);
}

DatabaseReadStatus GetPaymasterProviderPoolInputs(
    const CWallet& wallet, std::set<COutPoint>& inputs)
{
    LOCK(wallet.cs_wallet);
    PaymasterInputReservations snapshot{&wallet};
    return snapshot.GetProtectedPoolInputs(wallet, inputs);
}

DatabaseReadStatus PaymasterInputReservations::GetProtectedPoolInputs(const CWallet& wallet, std::set<COutPoint>& inputs)
{
    AssertLockHeld(wallet.cs_wallet);
    inputs.clear();
    if (m_wallet != &wallet) return DatabaseReadStatus::READ_ERROR;
    if (!m_batch) m_batch = std::make_unique<WalletBatch>(wallet.GetDatabase());
    if (!m_pool_loaded) {
        m_pool_status = ReadProtectedPaymasterInputs(wallet, *m_batch, m_pool_inputs);
        m_pool_loaded = true;
    }
    if (m_pool_status == DatabaseReadStatus::FOUND || m_pool_status == DatabaseReadStatus::NOT_FOUND) inputs = m_pool_inputs;
    return m_pool_status;
}

namespace paymaster_store::internal {

std::string PersistedVersionError(std::string_view record_type,
                                  uint16_t found,
                                  uint16_t expected,
                                  std::string_view invalid_error)
{
    if (found == expected) return std::string{invalid_error};
    return strprintf(
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=%s found=%u expected=%u",
        std::string{record_type}, found, expected);
}

std::string ProviderPoolReadError(
    const std::vector<ProviderPoolEntry>& entries)
{
    const auto outdated = std::find_if(
        entries.begin(), entries.end(), [](const ProviderPoolEntry& entry) {
            return entry.version != ProviderPoolEntry::CURRENT_VERSION;
        });
    if (outdated != entries.end()) {
        return PersistedVersionError(
            "ProviderPoolEntry", outdated->version,
            ProviderPoolEntry::CURRENT_VERSION,
            "PAYMASTER_INVALID_PROVIDER_POOL");
    }
    return "PAYMASTER_INVALID_PROVIDER_POOL";
}

// -------------------------------------------------------------------------
// Provider-pool successor reconstruction
// -------------------------------------------------------------------------
// A completed user-paid transfer normally consumes one DGB slot and one DD
// carrier, then creates wallet-owned replacements. Successors are accepted only
// from scripts already bound by the provider manifest; matching by amount or
// output position would let an otherwise valid transaction relabel an output as
// protected provider liquidity.

/** Value-initialize through ordinary default-initialization. Some consensus
 * transaction types intentionally expose an explicit default constructor, so
 * assigning an empty braced initializer is rejected by MSVC even though a
 * fresh object is well-defined. */
template <typename T>
void ResetDefault(T& value)
{
    T reset;
    value = std::move(reset);
}

bool Abort(WalletBatch& batch, std::string& error, const char* code)
{
    batch.TxnAbort();
    error = code;
    return false;
}

bool CommitWithPaymasterAuthorizationProtection(CWallet& wallet, WalletBatch& batch,
                                                bool authorization_may_exist, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    const uint64_t flags = wallet.GetWalletFlags() | WALLET_FLAG_PAYMASTER_AUTHORIZATION;
    const bool changed = authorization_may_exist && flags != wallet.GetWalletFlags();
    if (changed && !batch.WriteWalletFlags(flags)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    if (changed && !wallet.LoadWalletFlags(flags)) assert(false);
    return true;
}

bool RequireNoProviderSignatureEvidence(WalletBatch& batch, const uint256& commit_key,
                                       std::string& error)
{
    ProviderCommitRecord commit;
    PaymasterResult result;
    const auto commit_status = batch.ReadPaymasterProviderCommitWithStatus(commit_key, commit);
    const auto result_status = batch.ReadPaymasterResultWithStatus(commit_key, result);
    const auto readable = [](DatabaseReadStatus status) {
        return status == DatabaseReadStatus::FOUND || status == DatabaseReadStatus::NOT_FOUND;
    };
    if (!readable(commit_status) || !readable(result_status)) {
        error = "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ";
        return false;
    }
    if (commit_status != DatabaseReadStatus::NOT_FOUND || result_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST";
        return false;
    }
    return true;
}

bool RequireNoAuthorizationEvidence(WalletBatch& batch, const uint256& commit_key,
                                    std::string& error)
{
    if (!RequireNoProviderSignatureEvidence(batch, commit_key, error)) return false;
    UserAuthorizationRecord authorization;
    const auto status = batch.ReadPaymasterUserAuthorizationWithStatus(commit_key, authorization);
    if (status == DatabaseReadStatus::NOT_FOUND) return true;
    error = status == DatabaseReadStatus::FOUND
        ? "PAYMASTER_QUOTE_AUTHORIZATION_MAY_EXIST"
        : "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ";
    return false;
}

namespace {
bool RequireNoProviderPaymentSignature(WalletBatch& batch, const uint256& key,
    const PaymasterId& provider, const XOnlyPubKey& identity_key, std::string& error)
{
    ProviderCommitRecord commit;
    PaymasterResult result;
    const auto commit_status = batch.ReadPaymasterProviderCommitWithStatus(key, commit);
    const auto result_status = batch.ReadPaymasterResultWithStatus(key, result);
    if (commit_status != DatabaseReadStatus::NOT_FOUND ||
        (result_status != DatabaseReadStatus::NOT_FOUND && result_status != DatabaseReadStatus::FOUND)) {
        error = commit_status == DatabaseReadStatus::FOUND
            ? "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST" : "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ";
        return false;
    }
    if (result_status == DatabaseReadStatus::FOUND &&
        (!ValidatePaymasterResult(result, Params().GenesisBlock().GetHash(), provider,
             key, identity_key, 1, error) || !IsNegativeTerminalResultStatus(result.status) ||
         result.txid || result.raw_transaction_hash || result.final_transaction)) {
        if (error.empty()) error = "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST";
        return false;
    }
    if (result_status == DatabaseReadStatus::NOT_FOUND) {
        return RequireNoProviderSignatureEvidence(batch, key, error);
    }
    return true;
}
} // namespace

bool ValidateProviderUnsignedAttempt(WalletBatch& batch, const PaymentSession& session,
    const ProviderAttempt& attempt, std::string& error)
{
    ProviderIdentityRecord identity;
    if (!session.provider_side || attempt.version != ProviderAttempt::CURRENT_VERSION ||
        attempt.session_id != session.session_id ||
        std::find(session.attempt_ids.begin(), session.attempt_ids.end(), attempt.attempt_id) == session.attempt_ids.end() ||
        !session.final_txid.IsNull() || !session.recovery_txid.IsNull() ||
        !attempt.final_txid.IsNull() || !attempt.final_transaction.empty() ||
        attempt.provider_signed_at != 0 || !attempt.provider_signed_result.empty() ||
        batch.ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND ||
        identity.provider_id != attempt.provider_id || identity.identity_key != attempt.provider_identity_key ||
        !RequireNoProviderPaymentSignature(batch, attempt.commit_key, attempt.provider_id,
             attempt.provider_identity_key, error)) {
        if (error.empty()) error = "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST";
        return false;
    }
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse response;
    CollaborativePSBTTemplate trusted;
    if (!LoadAttemptAuthorizationArtifacts(attempt, request, response, trusted, error) ||
        request.intent.request_id != session.request_id ||
        request.intent.session_id != session.session_id ||
        Hash(CanonicalBytes(request)) != session.canonical_request_hash ||
        !ValidateProviderAuthorizationManifest(attempt.provider_manifest, request.intent, response.quote, trusted, error)) return false;
    if (!attempt.user_signed_psbt.empty()) {
        PartiallySignedTransaction user_psbt;
        if (!DecodeRawPSBT(user_psbt, MakeByteSpan(attempt.user_signed_psbt), error) ||
            CanonicalBytes(user_psbt) != attempt.user_signed_psbt ||
            !ValidateCollaborativePSBT(user_psbt, trusted, CollaborativeSignatureStage::USER_SIGNED, error)) return false;
    } else if (attempt.state == AttemptState::USER_SIGNED || attempt.state == AttemptState::USER_PSBT_ACCEPTED) {
        error = "PAYMASTER_PERSISTED_USER_PSBT_INVALID";
        return false;
    }
    UserAuthorizationRecord authorization;
    const auto status = batch.ReadPaymasterUserAuthorizationWithStatus(attempt.commit_key, authorization);
    if (status == DatabaseReadStatus::FOUND) {
        if (attempt.user_signed_psbt.empty() || authorization.attempt_id != attempt.attempt_id ||
            authorization.canonical_psbt_hash != Hash(attempt.user_signed_psbt) ||
            authorization.retry_until != attempt.retry_until || authorization.accepted_at < attempt.created_at ||
            authorization.accepted_at > attempt.quote_expires_at || authorization.accepted_at > attempt.updated_at) {
            error = "PAYMASTER_USER_AUTHORIZATION_CONFLICT";
            return false;
        }
    } else if (status != DatabaseReadStatus::NOT_FOUND || attempt.state == AttemptState::USER_PSBT_ACCEPTED) {
        error = "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ";
        return false;
    }
    return true;
}

bool ValidateProviderUnsignedRecovery(WalletBatch& batch, const AlternativeRecoveryRecord& recovery,
    std::string& error)
{
    ProviderIdentityRecord identity;
    const auto& manifest = recovery.recovery_response.manifest;
    if (!recovery.provider_side ||
        (recovery.phase != AlternativeRecoveryPhase::RESPONSE_VALIDATED && recovery.phase != AlternativeRecoveryPhase::USER_SIGNED) ||
        !ValidateAlternativeRecoveryRecordShape(recovery, error) ||
        batch.ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND ||
        identity.provider_id != recovery.recovery_provider_id || identity.identity_key != recovery.recovery_provider_identity_key ||
        !RequireNoProviderPaymentSignature(batch, recovery.recovery_response.recovery_commit_key,
             recovery.recovery_provider_id, recovery.recovery_provider_identity_key, error)) {
        if (error.empty()) error = "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST";
        return false;
    }
    UserAuthorizationRecord authorization;
    if (batch.ReadPaymasterUserAuthorizationWithStatus(recovery.recovery_response.recovery_commit_key, authorization) != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ";
        return false;
    }
    if (recovery.phase == AlternativeRecoveryPhase::RESPONSE_VALIDATED) return true;
    CollaborativePSBTTemplate trusted;
    if (!DecodeRawPSBT(trusted.psbt, MakeByteSpan(recovery.recovery_response.unsigned_psbt), error) ||
        CanonicalBytes(trusted.psbt) != recovery.recovery_response.unsigned_psbt) return false;
    const auto append_roles = [&](const std::vector<COutPoint>& inputs, InputRole role) {
        for (const auto& input : inputs) {
            const size_t index = trusted.input_roles.size();
            if (!trusted.psbt.tx || index >= trusted.psbt.tx->vin.size() || trusted.psbt.tx->vin[index].prevout != input) return false;
            trusted.input_roles.push_back(role);
        }
        return true;
    };
    if (!append_roles(manifest.user_dd_inputs, InputRole::USER_DD) ||
        !append_roles(manifest.recovery_provider_carrier_inputs, InputRole::PROVIDER_CARRIER) ||
        !append_roles(manifest.recovery_provider_dgb_inputs, InputRole::PROVIDER_DGB) ||
        manifest.template_commitment != GetAlternativeRecoveryTemplateCommitment(manifest, trusted) ||
        !ValidateCollaborativePSBT(trusted.psbt, trusted, CollaborativeSignatureStage::UNSIGNED, error)) {
        if (error.empty()) error = "PAYMASTER_RECOVERY_TEMPLATE_MISMATCH";
        return false;
    }
    if (recovery.phase == AlternativeRecoveryPhase::USER_SIGNED) {
        AlternativeRecoverySubmit submit;
        submit.genesis_hash = recovery.capacity_request.genesis_hash;
        submit.request_id = recovery.request_id;
        submit.session_id = recovery.session_id;
        submit.recovery_id = recovery.recovery_id;
        submit.recovery_provider_id = recovery.recovery_provider_id;
        submit.recovery_request_hash = recovery.recovery_request_hash;
        submit.recovery_commit_key = recovery.recovery_response.recovery_commit_key;
        submit.template_commitment = manifest.template_commitment;
        submit.user_psbt = recovery.user_signed_psbt;
        PartiallySignedTransaction user_psbt;
        AlternativeRecoveryTemplate recovery_template;
        recovery_template.manifest = manifest;
        recovery_template.trusted_template = std::move(trusted);
        if (!ValidateAlternativeRecoverySubmitPayload(submit, recovery.recovery_response,
                recovery_template, user_psbt, error)) return false;
    }
    return true;
}

bool ReleaseProviderUnsignedBindings(const uint256& commit_key,
    const std::vector<COutPoint>& inputs, int64_t now, int64_t capacity_expires_at,
    std::vector<ProviderPoolEntry>& pool, ProviderBudgetLedger& ledger, std::string& error, bool already_closed)
{
    std::set<COutPoint> remaining{inputs.begin(), inputs.end()};
    if (commit_key.IsNull() || now <= 0 || capacity_expires_at <= 0 || remaining.empty() || remaining.size() != inputs.size() ||
        !ValidateProviderPoolEntries(pool, error) || !ValidateProviderBudgetLedger(ledger, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_PROVIDER_UNSIGNED_RELEASE";
        return false;
    }
    for (auto& entry : pool) {
        if (entry.reservation_id != commit_key) continue;
        if (entry.purpose != PoolPurpose::OPERATIONAL || entry.state != PoolEntryState::RESERVED ||
            remaining.erase(entry.outpoint) != 1) {
            error = "PAYMASTER_PROVIDER_POOL_RELEASE_MISMATCH";
            return false;
        }
        // Closing financial authority cannot revoke an already signed proof.
        // The ordinary RESERVED state protects every selection/withdrawal path.
        if (now >= capacity_expires_at) {
            entry.state = PoolEntryState::AVAILABLE;
            entry.reservation_id.SetNull();
            entry.updated_at = std::max(entry.updated_at, now);
        }
    }
    if (!remaining.empty()) {
        error = "PAYMASTER_PROVIDER_POOL_RELEASE_MISMATCH";
        return false;
    }
    if (!already_closed) return ReleaseProviderBudget(ledger, commit_key, now, error);
    // Closed owners may outlive the bounded released-budget history. Its
    // absence grants no new spending authority; any nonreleased row vetoes it.
    if (std::any_of(ledger.reservations.begin(), ledger.reservations.end(), [&](const auto& entry) {
            return entry.commit_key == commit_key && entry.state != BudgetReservationState::RELEASED;
        })) {
        error = "PAYMASTER_PROVIDER_POOL_RELEASE_MISMATCH";
        return false;
    }
    return true;
}

bool ValidateProviderAttemptReleaseBindings(const PaymentSession& session,
    const ProviderAttempt& attempt, const std::vector<ProviderPoolEntry>& pool, std::string& error)
{
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse response;
    CollaborativePSBTTemplate trusted;
    if (!LoadAttemptAuthorizationArtifacts(attempt, request, response, trusted, error) ||
        !session.provider_side || request.intent.request_id != session.request_id ||
        request.intent.session_id != session.session_id) return false;
    // Provider attempts retain the signed quote rather than a client capacity
    // snapshot. Its authenticated resources remain closure authority after the
    // redundant capacity-response replay cache has been compacted.
    std::map<COutPoint, CapacityDGBInput> dgb;
    for (const auto& input : response.quote.reserved_dgb_inputs) {
        CapacityDGBInput resource;
        resource.input = input;
        if (!dgb.emplace(input.outpoint, std::move(resource)).second) {
            error = "PAYMASTER_CAPACITY_RESOURCE_ROLE_MISMATCH";
            return false;
        }
    }
    std::optional<CapacityDDCarrier> carrier;
    if (response.quote.reserved_carrier) {
        carrier.emplace();
        carrier->carrier = *response.quote.reserved_carrier;
    }
    std::set<COutPoint> expected_dgb;
    for (const auto& [outpoint, resource] : dgb) expected_dgb.insert(outpoint);
    const std::set<COutPoint> expected_carriers = carrier
        ? std::set<COutPoint>{carrier->carrier.outpoint} : std::set<COutPoint>{};
    if (std::set<COutPoint>{attempt.provider_manifest.provider_dgb_inputs.begin(),
            attempt.provider_manifest.provider_dgb_inputs.end()} != expected_dgb ||
        std::set<COutPoint>{attempt.provider_manifest.provider_carrier_inputs.begin(),
            attempt.provider_manifest.provider_carrier_inputs.end()} != expected_carriers) {
        error = "PAYMASTER_CAPACITY_RESOURCE_ROLE_MISMATCH";
        return false;
    }
    std::set<COutPoint> matched;
    for (const auto& entry : pool) {
        const auto input = dgb.find(entry.outpoint);
        const bool is_carrier = carrier && carrier->carrier.outpoint == entry.outpoint;
        if (input != dgb.end() || is_carrier) {
            const bool exact = input != dgb.end()
                ? CapacityProofMatchesPoolEntry(input->second, entry)
                : CapacityProofMatchesPoolEntry(*carrier, entry);
            if (exact && entry.state == PoolEntryState::RESERVED &&
                entry.reservation_id == attempt.commit_key && matched.insert(entry.outpoint).second) continue;
        } else if (entry.reservation_id != attempt.commit_key && entry.reservation_id != attempt.client_nonce) {
            continue;
        }
        error = "PAYMASTER_CAPACITY_RESERVATION_CONFLICT";
        return false;
    }
    if (matched.size() != expected_dgb.size() + expected_carriers.size()) {
        error = "PAYMASTER_OPERATIONAL_SLOT_MISSING";
        return false;
    }
    return true;
}

bool ValidateProviderRecoveryReleaseBindings(const AlternativeRecoveryRecord& recovery,
    const std::vector<ProviderPoolEntry>& pool, std::string& error)
{
    PaymasterCapacityProof proof;
    if (!VerifyCapacityEvidenceArtifact(recovery.capacity_snapshot.capacity_proof,
            recovery.capacity_request, recovery.recovery_provider_identity_key, proof)) {
        error = "PAYMASTER_CAPACITY_SNAPSHOT_BINDING_MISMATCH";
        return false;
    }
    return ValidateRecoveryCapacityResources(recovery, recovery.capacity_request, proof,
        recovery.capacity_snapshot.capacity_proof, pool, recovery.recovery_response.recovery_commit_key, error);
}

bool HasAcceptedClientManifest(const ProviderAttempt& attempt, int64_t observation_time)
{
    using namespace DigiDollar::Paymaster;
    // A persisted signature or later attempt state is never a substitute for
    // the wallet's durable acceptance of this exact, current manifest.
    return attempt.client_manifest.version ==
               ClientAuthorizationManifest::CURRENT_VERSION &&
           !attempt.client_manifest.manifest_id.IsNull() &&
           !attempt.accepted_client_manifest_id.IsNull() &&
           attempt.accepted_client_manifest_id ==
               attempt.client_manifest.manifest_id &&
           attempt.created_at > 0 &&
           attempt.client_manifest_accepted_at > 0 &&
           attempt.client_manifest_accepted_at >= attempt.created_at &&
           attempt.client_manifest_accepted_at <= observation_time &&
           attempt.client_manifest_accepted_at <= attempt.updated_at &&
           attempt.retry_until > 0 &&
           attempt.client_manifest_accepted_at <= attempt.retry_until &&
           attempt.client_manifest_accepted_at <=
               attempt.client_manifest.expires_at &&
           attempt.capacity_snapshot.version ==
               ValidatedCapacitySnapshot::CURRENT_VERSION &&
           attempt.capacity_snapshot.validated_at > 0 &&
           attempt.capacity_snapshot.expires_at > 0 &&
           attempt.client_manifest_accepted_at >=
               attempt.capacity_snapshot.validated_at &&
           attempt.client_manifest_accepted_at <=
               attempt.capacity_snapshot.expires_at;
}

bool CheckIndexedClientAuthorizationEvidence(WalletBatch& batch, const PaymentSession& session,
                                               std::string& error)
{
    error.clear();
    const auto unsafe = [&] {
        error = "PAYMASTER_UNSIGNED_CLIENT_AUTHORIZATION_MAY_EXIST";
        return false;
    };
    if (session.provider_side || !session.final_txid.IsNull() ||
        !session.recovery_txid.IsNull()) return unsafe();

    SelfRecoveryRecord self;
    const auto self_status = batch.ReadPaymasterRecoveryWithStatus(session.request_id, self);
    if (self_status != DatabaseReadStatus::NOT_FOUND) {
        error = self_status == DatabaseReadStatus::FOUND
            ? "PAYMASTER_UNSIGNED_CLIENT_AUTHORIZATION_MAY_EXIST" : "PAYMASTER_RECOVERY_DATABASE_READ";
        return false;
    }
    uint256 recovery_id;
    const auto index_status = batch.ReadPaymasterAlternativeRecoveryRequestWithStatus(session.request_id, recovery_id);
    if (index_status != DatabaseReadStatus::NOT_FOUND) {
        error = index_status == DatabaseReadStatus::FOUND
            ? "PAYMASTER_UNSIGNED_CLIENT_AUTHORIZATION_MAY_EXIST" : "PAYMASTER_RECOVERY_DATABASE_READ";
        return false;
    }
    for (const auto& attempt_id : session.attempt_ids) {
        ProviderAttempt attempt;
        if (batch.ReadPaymasterAttemptWithStatus(attempt_id, attempt) != DatabaseReadStatus::FOUND ||
            attempt.session_id != session.session_id) {
            error = "PAYMASTER_ATTEMPT_SESSION_CONFLICT";
            return false;
        }
        if ((attempt.state != AttemptState::CANDIDATE && attempt.state != AttemptState::QUOTED &&
             attempt.state != AttemptState::REJECTED && attempt.state != AttemptState::QUOTE_EXPIRED) ||
            !attempt.user_signed_psbt.empty() || !attempt.final_transaction.empty() ||
            !attempt.final_txid.IsNull() || attempt.provider_signed_at != 0 ||
            !attempt.provider_signed_result.empty()) return unsafe();
        if (attempt.commit_key.IsNull()) continue;
        UserAuthorizationRecord authorization;
        ProviderCommitRecord commit;
        const auto authorization_status = batch.ReadPaymasterUserAuthorizationWithStatus(attempt.commit_key, authorization);
        const auto commit_status = batch.ReadPaymasterProviderCommitWithStatus(attempt.commit_key, commit);
        if (authorization_status != DatabaseReadStatus::NOT_FOUND || commit_status != DatabaseReadStatus::NOT_FOUND) {
            error = (authorization_status == DatabaseReadStatus::FOUND || commit_status == DatabaseReadStatus::FOUND)
                ? "PAYMASTER_UNSIGNED_CLIENT_AUTHORIZATION_MAY_EXIST" : "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ";
            return false;
        }
        PaymasterResult result;
        const auto result_status = batch.ReadPaymasterResultWithStatus(attempt.commit_key, result);
        if (result_status == DatabaseReadStatus::NOT_FOUND) continue;
        if (result_status != DatabaseReadStatus::FOUND) {
            error = "PAYMASTER_PERSISTED_RESULT_CORRUPT";
            return false;
        }
        // An authentic negative answer received before any USER signature is
        // compatible with cancellation. It never substitutes for the other
        // independently absent authority and unsigned-input checks.
        if (!ValidatePaymasterResult(result, Params().GenesisBlock().GetHash(),
                attempt.provider_id, attempt.commit_key, attempt.provider_identity_key, 1, error)) return false;
        if (!IsNegativeTerminalResultStatus(result.status)) return unsafe();
    }
    return true;
}

bool RequireNoClientAuthorizationEvidence(WalletBatch& batch, const PaymentSession& session, std::string& error)
{
    if (!CheckIndexedClientAuthorizationEvidence(batch, session, error)) return false;
    // A damaged/missing locator cannot hide an authoritative recovery record.
    // This scan is confined to unsigned release and authorization validation.
    std::vector<AlternativeRecoveryRecord> recoveries;
    if (!batch.ListPaymasterAlternativeRecoveries(recoveries)) {
        error = "PAYMASTER_RECOVERY_DATABASE_READ";
        return false;
    }
    for (const auto& recovery : recoveries) {
        if (!recovery.provider_side &&
            (recovery.request_id == session.request_id || recovery.session_id == session.session_id)) { error = "PAYMASTER_UNSIGNED_CLIENT_AUTHORIZATION_MAY_EXIST"; return false; }
    }
    return true;
}

std::optional<uint32_t> FindUniqueOutputByScript(const CTransaction& transaction,
                                                 const CScript& script)
{
    std::optional<uint32_t> result;
    for (uint32_t index{0}; index < transaction.vout.size(); ++index) {
        if (transaction.vout[index].scriptPubKey != script) continue;
        if (result) return std::nullopt;
        result = index;
    }
    return result;
}

bool SamePoolSuccessor(const ProviderPoolEntry& entry,
                       const ProviderPoolEntry& expected)
{
    return entry.outpoint == expected.outpoint &&
           entry.purpose == expected.purpose && entry.asset == expected.asset &&
           entry.script_pub_key == expected.script_pub_key &&
           entry.dgb_value == expected.dgb_value &&
           entry.carrier_value == expected.carrier_value &&
           entry.origin_commit_key == expected.origin_commit_key;
}

bool MakeProviderPoolRoom(std::vector<ProviderPoolEntry>& entries,
                          size_t additional,
                          std::string& error)
{
    return MakeProviderPoolRoom(entries, additional, error, {});
}

bool MakeProviderPoolRoom(std::vector<ProviderPoolEntry>& entries,
                          size_t additional, std::string& error,
                          const std::set<COutPoint>& retained)
{
    while (entries.size() + additional > 256) {
        const auto oldest = std::min_element(
            entries.begin(), entries.end(),
            [&](const ProviderPoolEntry& lhs, const ProviderPoolEntry& rhs) {
                const bool lhs_protected = IsActiveProviderPoolState(lhs.state) || retained.count(lhs.outpoint);
                const bool rhs_protected = IsActiveProviderPoolState(rhs.state) || retained.count(rhs.outpoint);
                if (lhs_protected != rhs_protected) return !lhs_protected;
                return lhs.updated_at < rhs.updated_at;
            });
        if (oldest == entries.end() || IsActiveProviderPoolState(oldest->state) || retained.count(oldest->outpoint)) {
            error = "PAYMASTER_POOL_TOO_LARGE";
            return false;
        }
        entries.erase(oldest);
    }
    return true;
}

/** Register wallet-owned outputs of an exact provider commit as durable pool
 * successors. The scripts originate in the provider authorization manifest,
 * so no output is inferred from value or position. */
DatabaseReadStatus ReadProviderPoolDisposition(WalletBatch& batch,
    const std::vector<ProviderPoolEntry>& original, const COutPoint& outpoint, ProviderPoolEntry& entry)
{
    const auto found = std::find_if(original.begin(), original.end(), [&](const auto& candidate) { return candidate.outpoint == outpoint; });
    if (found != original.end()) {
        entry = *found;
        return DatabaseReadStatus::FOUND;
    }
    return batch.ReadPaymasterPoolHistoryWithStatus(outpoint, entry);
}

bool RegisterProviderPoolSuccessors(CWallet& wallet, const ProviderPoolSuccessorPlan& plan,
                                    const ProviderCommitRecord& commit,
                                    const CTransaction& transaction,
                                    const std::optional<ProviderPolicy>& policy,
                                    std::vector<ProviderPoolEntry>& entries,
                                    bool& changed, std::string& error,
                                    const std::vector<ProviderPoolEntry>* source_entries)
{
    changed = false;
    AssertLockHeld(wallet.cs_wallet);
    WalletBatch records{wallet.GetDatabase()};
    PaymasterConflictClosure closure;
    const auto closure_status = records.ReadPaymasterConflictClosureWithStatus(commit.final_txid, closure);
    if (closure_status == DatabaseReadStatus::FOUND) return true; // Permanently closed work cannot acquire successors again.
    if (closure_status != DatabaseReadStatus::NOT_FOUND) { error = "PAYMASTER_CONFLICT_DATABASE_READ"; return false; }
    if (transaction.GetHash() != commit.final_txid || plan.service_fee.value < 0 ||
        plan.service_fee.value > MAX_DD_OUTPUT_CENTS ||
        plan.carrier_input.has_value() != plan.carrier_output.has_value()) {
        error = "PAYMASTER_INVALID_PROVIDER_SUCCESSOR_MANIFEST";
        return false;
    }
    for (const auto& index : {plan.carrier_output, plan.dgb_change_output}) {
        if (index && (*index >= transaction.vout.size() ||
            !(wallet.IsMine(transaction.vout[*index].scriptPubKey) & ISMINE_SPENDABLE))) {
            error = "PAYMASTER_PROVIDER_CHANGE_NOT_WALLET_OWNED";
            return false;
        }
    }
    std::vector<ProviderPoolEntry> successors;
    if (plan.carrier_output) {
        if (!plan.carrier_input || *plan.carrier_output >= transaction.vout.size()) {
            error = "PAYMASTER_INVALID_PROVIDER_CARRIER_SUCCESSOR";
            return false;
        }
        ProviderPoolEntry source;
        const auto source_status = ReadProviderPoolDisposition(records, source_entries ? *source_entries : entries, *plan.carrier_input, source);
        const auto output_index = plan.carrier_output;
        const auto successor_value = source_status != DatabaseReadStatus::FOUND || source.asset != PoolAsset::DD_CARRIER
            ? std::optional<DDCents>{}
            : ((plan.service_fee.value > 0 && plan.service_fee.value < 100)
                ? ComputeCarrierSuccessor(source.carrier_value, plan.service_fee, error)
                : std::optional<DDCents>{source.carrier_value});
        if (!successor_value) {
            if (error.empty()) error = "PAYMASTER_INVALID_PROVIDER_CARRIER_SUCCESSOR";
            return false;
        }
        CAmount on_chain_carrier_value{0};
        if (!DigiDollar::ExtractDDAmountFromTransaction(
                transaction,
                COutPoint{commit.final_txid, *output_index},
                on_chain_carrier_value) ||
            on_chain_carrier_value != successor_value->value) {
            error = "PAYMASTER_INVALID_PROVIDER_CARRIER_SUCCESSOR";
            return false;
        }
        ProviderPoolEntry successor;
        successor.outpoint = COutPoint{commit.final_txid, *output_index};
        successor.purpose = PoolPurpose::OPERATIONAL;
        successor.asset = PoolAsset::DD_CARRIER;
        successor.state = PoolEntryState::PENDING_SUCCESSOR;
        successor.script_pub_key = transaction.vout[*output_index].scriptPubKey;
        successor.carrier_value = *successor_value;
        successor.reservation_id = commit.commit_key;
        successor.origin_commit_key = commit.commit_key;
        successor.updated_at = commit.committed_at;
        successors.push_back(std::move(successor));
    }

    if (plan.dgb_change_output) {
        const auto output_index = plan.dgb_change_output;
        if (*output_index >= transaction.vout.size()) {
            error = "PAYMASTER_INVALID_PROVIDER_DGB_SUCCESSOR";
            return false;
        }
        const CAmount output_value = transaction.vout[*output_index].nValue;
        const CAmount minimum_capacity = policy
            ? policy->maximum_network_fee.value
            : plan.maximum_network_fee.value;
        if (output_value >= minimum_capacity && output_value > 0) {
            ProviderPoolEntry successor;
            successor.outpoint = COutPoint{commit.final_txid, *output_index};
            successor.purpose = PoolPurpose::OPERATIONAL;
            successor.asset = PoolAsset::DGB;
            successor.state = PoolEntryState::PENDING_SUCCESSOR;
            successor.script_pub_key = transaction.vout[*output_index].scriptPubKey;
            successor.dgb_value = DGBSatoshis{output_value};
            successor.reservation_id = commit.commit_key;
            successor.origin_commit_key = commit.commit_key;
            successor.updated_at = commit.committed_at;
            successors.push_back(std::move(successor));
        }
    }

    std::optional<bool> reconfirmed;
    const auto exact_reconfirmed = [&] {
        if (reconfirmed) return *reconfirmed;
        reconfirmed = ObservePaymasterPoolSuccessorReconfirmation(wallet, transaction);
        return *reconfirmed;
    };
    // Neither a consumed successor nor an explicitly released one becomes
    // new capacity when its bounded inventory row has been retired.
    for (auto it = successors.begin(); it != successors.end();) {
        ProviderPoolEntry retired;
        const auto status = records.ReadPaymasterPoolHistoryWithStatus(it->outpoint, retired);
        if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
            error = "PAYMASTER_POOL_HISTORY_READ";
            return false;
        }
        if (wallet.IsSpent(it->outpoint) || (status == DatabaseReadStatus::FOUND &&
            (retired.state != PoolEntryState::INVALIDATED || !retired.reservation_id.IsNull() ||
             !SamePoolSuccessor(retired, *it) || !exact_reconfirmed()))) it = successors.erase(it);
        else ++it;
    }
    size_t missing{0};
    for (const ProviderPoolEntry& successor : successors) {
        const auto existing = std::find_if(
            entries.begin(), entries.end(), [&](const ProviderPoolEntry& entry) {
                return entry.outpoint == successor.outpoint;
            });
        if (existing == entries.end()) {
            ++missing;
        } else if (!SamePoolSuccessor(*existing, successor)) {
            error = "PAYMASTER_PROVIDER_SUCCESSOR_CONFLICT";
            return false;
        } else if (existing->state == PoolEntryState::INVALIDATED && existing->reservation_id.IsNull()) {
            // Reversible observations may recover only against this exact
            // confirmed final. Released/spent/history rows stay terminal.
            if (exact_reconfirmed()) {
                *existing = successor;
                changed = true;
            }
        }
    }
    if (!MakeProviderPoolRoom(entries, missing, error)) return false;
    for (ProviderPoolEntry& successor : successors) {
        if (std::none_of(entries.begin(), entries.end(), [&](const ProviderPoolEntry& entry) {
                return entry.outpoint == successor.outpoint;
            })) {
            entries.push_back(std::move(successor));
            changed = true;
        }
    }
    return true;
}

bool RegisterProviderPoolSuccessors(CWallet& wallet, const ProviderAttempt& attempt,
                                    const ProviderCommitRecord& commit,
                                    const CTransaction& transaction,
                                    const std::optional<ProviderPolicy>& policy,
                                    std::vector<ProviderPoolEntry>& entries,
                                    bool& changed, std::string& error,
                                    const std::vector<ProviderPoolEntry>* source_entries)
{
    changed = false;
    const auto& manifest = attempt.provider_manifest;
    if (manifest.manifest_id.IsNull()) return true;
    if (manifest.carrier_return_scripts.size() > 1 || manifest.dgb_change_scripts.size() > 1) {
        error = "PAYMASTER_INVALID_PROVIDER_SUCCESSOR_MANIFEST";
        return false;
    }
    ProviderPoolSuccessorPlan plan;
    plan.service_fee = manifest.service_fee;
    plan.maximum_network_fee = manifest.maximum_network_fee;
    if (!manifest.carrier_return_scripts.empty()) {
        if (manifest.provider_carrier_inputs.size() != 1 ||
            !(plan.carrier_output = FindUniqueOutputByScript(transaction, manifest.carrier_return_scripts.front()))) {
            error = "PAYMASTER_INVALID_PROVIDER_CARRIER_SUCCESSOR";
            return false;
        }
        plan.carrier_input = manifest.provider_carrier_inputs.front();
    }
    if (!manifest.dgb_change_scripts.empty() &&
        !(plan.dgb_change_output = FindUniqueOutputByScript(transaction, manifest.dgb_change_scripts.front()))) {
        error = "PAYMASTER_INVALID_PROVIDER_DGB_SUCCESSOR";
        return false;
    }
    return RegisterProviderPoolSuccessors(wallet, plan, commit, transaction, policy, entries, changed, error, source_entries);
}

// -------------------------------------------------------------------------
// Durable authorization and budget invariants
// -------------------------------------------------------------------------
// Once either party may have signed, timeout alone can no longer release
// inputs or budget. These predicates centralize the distinction between a
// harmless unsigned attempt and an artifact that may still become an on-chain
// transaction after a restart or delayed peer message.
bool HasAuthorizationRisk(DigiDollar::Paymaster::SessionState state)
{
    using DigiDollar::Paymaster::SessionState;
    return state == SessionState::PENDING_PROVIDER || state == SessionState::STEMPOOL ||
           state == SessionState::MEMPOOL || state == SessionState::CONFIRMED ||
           state == SessionState::CANCELED_SAFE || state == SessionState::CONFLICTED;
}

bool AttemptHasReached(AttemptState state, AttemptState threshold)
{
    return state >= threshold && state <= AttemptState::MEMPOOL;
}

bool HasTimelyDurableProviderSignature(const ProviderAttempt& attempt)
{
    return attempt.state == AttemptState::PROVIDER_SIGNED &&
           !attempt.final_txid.IsNull() &&
           !attempt.final_transaction.empty() &&
           attempt.provider_signed_at > 0 &&
           attempt.provider_signed_at <= attempt.retry_until &&
           attempt.provider_signed_at <= attempt.updated_at &&
           !attempt.provider_signed_result.empty();
}

bool ValidateProviderBudgetState(
    const ProviderAttempt& attempt,
    const ProviderSafetyPolicy& policy,
    const ProviderBudgetLedger& ledger,
    BudgetReservationState expected_state,
    bool allow_historical_policy,
    std::string& error)
{
    if (!ValidateProviderBudgetLedger(ledger, error)) return false;
    const auto first = std::find_if(
        ledger.reservations.begin(), ledger.reservations.end(),
        [&](const ProviderBudgetReservation& reservation) {
            return reservation.commit_key == attempt.commit_key;
        });
    if (first == ledger.reservations.end()) {
        error = "PAYMASTER_BUDGET_RESERVATION_MISSING";
        return false;
    }
    if (std::find_if(std::next(first), ledger.reservations.end(),
                     [&](const ProviderBudgetReservation& reservation) {
                         return reservation.commit_key == attempt.commit_key;
                     }) != ledger.reservations.end()) {
        error = "PAYMASTER_BUDGET_RESERVATION_CONFLICT";
        return false;
    }
    return ValidateProviderBudgetReservationBinding(
        attempt.provider_manifest, attempt, *first, policy, expected_state,
        allow_historical_policy, error);
}

bool ValidateProviderAlternativeRecoveryBudgetAuthorizationImpl(
    const AlternativeRecoveryRecord& recovery,
    const ProviderSafetyPolicy* policy,
    const ProviderBudgetLedger& ledger,
    BudgetReservationState expected_state,
    bool allow_historical_policy,
    std::string& error)
{
    error.clear();
    if (!recovery.provider_side ||
        recovery.phase < AlternativeRecoveryPhase::RESPONSE_VALIDATED ||
        recovery.version != AlternativeRecoveryRecord::CURRENT_VERSION ||
        !ValidateProviderBudgetLedger(ledger, error)) {
        if (error.empty()) {
            error = "PAYMASTER_PROVIDER_RECOVERY_BUDGET_BINDING_MISMATCH";
        }
        return false;
    }

    if (recovery.provider_safety_policy_hash.IsNull() ||
        recovery.provider_budget_reservation_id !=
            recovery.recovery_response.recovery_commit_key ||
        recovery.provider_netgroup_bucket.IsNull() ||
        recovery.provider_maximum_network_fee.value <= 0 ||
        !(recovery.provider_maximum_network_fee ==
          recovery.recovery_response.manifest.network_fee) ||
        (!allow_historical_policy &&
         (!policy ||
          recovery.provider_safety_policy_hash !=
              GetProviderSafetyPolicyHash(*policy)))) {
        error = "PAYMASTER_PROVIDER_RECOVERY_BUDGET_BINDING_MISMATCH";
        return false;
    }

    const uint256 commit_key =
        recovery.recovery_response.recovery_commit_key;
    if (commit_key.IsNull() ||
        commit_key != GetAlternativeRecoveryCommitKey(
                          recovery.recovery_response) ||
        recovery.recovery_response.manifest.wallet_returns.empty()) {
        error = "PAYMASTER_PROVIDER_RECOVERY_BUDGET_BINDING_MISMATCH";
        return false;
    }
    const auto first = std::find_if(
        ledger.reservations.begin(), ledger.reservations.end(),
        [&](const ProviderBudgetReservation& reservation) {
            return reservation.commit_key == commit_key;
        });
    if (first == ledger.reservations.end()) {
        error = "PAYMASTER_BUDGET_RESERVATION_MISSING";
        return false;
    }
    if (std::find_if(
            std::next(first), ledger.reservations.end(),
            [&](const ProviderBudgetReservation& reservation) {
                return reservation.commit_key == commit_key;
            }) != ledger.reservations.end()) {
        error = "PAYMASTER_BUDGET_RESERVATION_CONFLICT";
        return false;
    }

    const uint256 recipient_bucket = GetRecipientBudgetBucket(
        ledger,
        recovery.recovery_response.manifest.wallet_returns.front()
            .script_pub_key);
    if (first->version != ProviderBudgetReservation::CURRENT_VERSION ||
        first->funding_model != FundingModel::USER_PAID ||
        first->sponsorship_scope != SponsorshipScope::PUBLIC ||
        !(first->network_fee ==
          recovery.recovery_response.manifest.network_fee) ||
        first->recipient_bucket != recipient_bucket ||
        first->recipient_bucket.IsNull() || first->netgroup_bucket.IsNull() ||
        first->netgroup_bucket != recovery.provider_netgroup_bucket ||
        first->state != expected_state) {
        error = "PAYMASTER_PROVIDER_RECOVERY_BUDGET_BINDING_MISMATCH";
        return false;
    }
    return true;
}

namespace {
bool ReadAgedProviderCommit(WalletBatch& batch, const uint256& commit_key,
                           const ProviderBudgetLedger& ledger,
                           ProviderCommitRecord& commit, std::string& error)
{
    // Only NOT_FOUND in the already validated rolling ledger is recoverable.
    // A present, conflicting row must continue to fail closed. The immutable
    // commit was stored atomically with the original RESERVED -> SPENT change.
    if (error != "PAYMASTER_BUDGET_RESERVATION_MISSING") return false;
    const auto status = batch.ReadPaymasterProviderCommitWithStatus(commit_key, commit);
    if (status == DatabaseReadStatus::NOT_FOUND) return false;
    if (status != DatabaseReadStatus::FOUND) {
        error = PersistedReadError(status, "ProviderCommitRecord", commit,
            "PAYMASTER_PROVIDER_COMMIT_NOT_FOUND", "PAYMASTER_INVALID_PERSISTED_PROVIDER_COMMIT");
        return false;
    }
    if (commit.commit_key != commit_key || commit.committed_at <= 0 ||
        !TimeDeltaExceeds(ledger.accounting_time_high_water, commit.committed_at,
                          PROVIDER_BUDGET_WINDOW_SECONDS)) {
        error = "PAYMASTER_BUDGET_RESERVATION_MISSING";
        return false;
    }
    return true;
}
} // namespace

bool ValidateRetainedProviderBudget(WalletBatch& batch,
                                    const ProviderAttempt& attempt,
                                    const ProviderSafetyPolicy& policy,
                                    const ProviderBudgetLedger& ledger,
                                    std::string& error)
{
    if (ValidateProviderBudgetState(attempt, policy, ledger,
            BudgetReservationState::SPENT, /*allow_historical_policy=*/true, error)) return true;
    ProviderCommitRecord commit;
    CMutableTransaction transaction;
    if (!ReadAgedProviderCommit(batch, attempt.commit_key, ledger, commit, error) ||
        !ValidateProviderCommitForExecution(attempt, commit,
            ledger.accounting_time_high_water, transaction, error)) return false;

    // This view checks the retained manifest's budget binding. It is never
    // persisted or used by admission, signing, or spending-limit accounting.
    ProviderBudgetReservation evidence;
    evidence.commit_key = commit.commit_key;
    evidence.funding_model = attempt.provider_manifest.funding_model;
    evidence.sponsorship_scope = attempt.provider_manifest.sponsorship_scope;
    evidence.network_fee = attempt.provider_manifest.network_fee;
    evidence.netgroup_bucket = attempt.provider_netgroup_bucket;
    evidence.state = BudgetReservationState::SPENT;
    return ValidateProviderBudgetReservationBinding(attempt.provider_manifest,
        attempt, evidence, policy, BudgetReservationState::SPENT,
        /*allow_historical_policy=*/true, error);
}

bool ValidateRetainedProviderRecoveryBudget(WalletBatch& batch,
                                            const AlternativeRecoveryRecord& recovery,
                                            const ProviderBudgetLedger& ledger,
                                            std::string& error)
{
    if (ValidateProviderAlternativeRecoveryBudgetAuthorizationImpl(recovery,
            nullptr, ledger, BudgetReservationState::SPENT,
            /*allow_historical_policy=*/true, error)) return true;
    ProviderCommitRecord commit;
    CMutableTransaction transaction;
    std::vector<COutPoint> inputs;
    if (!ReadAgedProviderCommit(batch, recovery.recovery_response.recovery_commit_key,
                               ledger, commit, error) ||
        !ValidateProviderAlternativeRecoveryCommitBinding(recovery, commit,
                                                          transaction, inputs, error)) return false;
    ProviderBudgetReservation evidence;
    evidence.commit_key = commit.commit_key;
    evidence.funding_model = FundingModel::USER_PAID;
    evidence.sponsorship_scope = SponsorshipScope::PUBLIC;
    evidence.network_fee = recovery.recovery_response.manifest.network_fee;
    evidence.recipient_bucket = GetRecipientBudgetBucket(ledger,
        recovery.recovery_response.manifest.wallet_returns.front().script_pub_key);
    evidence.netgroup_bucket = recovery.provider_netgroup_bucket;
    evidence.state = BudgetReservationState::SPENT;
    evidence.reserved_at = commit.committed_at;
    evidence.updated_at = commit.committed_at;
    ProviderBudgetLedger retained{ledger};
    retained.reservations = {evidence};
    return ValidateProviderAlternativeRecoveryBudgetAuthorizationImpl(recovery,
        nullptr, retained, BudgetReservationState::SPENT,
        /*allow_historical_policy=*/true, error);
}

bool ValidateProviderConflictBudget(CWallet& wallet, WalletBatch& batch, const ProviderAttempt& attempt,
    const ProviderCommitRecord& commit, const PaymasterInputConflictProof& proof, std::string& error)
{
    ProviderCommitArtifacts artifacts;
    if (!ValidateProviderCommitArtifacts(attempt, commit, artifacts, error) ||
        !proof.Recheck(wallet, CTransaction{artifacts.final_transaction}, commit.provider_id,
            (HashWriter{} << commit).GetHash(), error)) return false;
    ProviderSafetyPolicy policy;
    ProviderBudgetLedger ledger;
    if (!batch.ReadPaymasterProviderSafetyPolicy(policy) || !batch.ReadPaymasterProviderBudgetLedger(ledger)) {
        error = "PAYMASTER_INVALID_PROVIDER_BUDGET_STATE";
        return false;
    }
    if (ValidateProviderBudgetState(attempt, policy, ledger, BudgetReservationState::SPENT,
            /*allow_historical_policy=*/true, error)) return true;
    ProviderCommitRecord aged;
    if (!ReadAgedProviderCommit(batch, commit.commit_key, ledger, aged, error) || !SameCommit(aged, commit)) return false;
    ProviderBudgetReservation evidence;
    evidence.commit_key = commit.commit_key;
    evidence.funding_model = attempt.provider_manifest.funding_model;
    evidence.sponsorship_scope = attempt.provider_manifest.sponsorship_scope;
    evidence.network_fee = attempt.provider_manifest.network_fee;
    evidence.netgroup_bucket = attempt.provider_netgroup_bucket;
    evidence.state = BudgetReservationState::SPENT;
    return ValidateProviderBudgetReservationBinding(attempt.provider_manifest, attempt, evidence, policy,
        BudgetReservationState::SPENT, /*allow_historical_policy=*/true, error);
}

// Exact equality helpers make retries idempotent. Reusing an identifier with
// different bytes is a conflict, never an update to the previous authorization.
bool SameCommit(const ProviderCommitRecord& lhs, const ProviderCommitRecord& rhs)
{
    return lhs.version == rhs.version && lhs.commit_key == rhs.commit_key &&
           lhs.provider_id == rhs.provider_id && lhs.quote_id == rhs.quote_id &&
           lhs.template_commitment == rhs.template_commitment &&
           lhs.final_txid == rhs.final_txid &&
           lhs.raw_transaction_hash == rhs.raw_transaction_hash &&
           lhs.final_transaction == rhs.final_transaction &&
           lhs.provider_inputs == rhs.provider_inputs && lhs.committed_at == rhs.committed_at &&
           lhs.retry_until == rhs.retry_until;
}


bool SameAlternativeRecoveryRecord(const AlternativeRecoveryRecord& lhs,
                                   const AlternativeRecoveryRecord& rhs)
{
    return CanonicalBytes(lhs) == CanonicalBytes(rhs);
}

/** Compare one adjacent durable recovery transition after erasing exactly the
 * fields that this transition is allowed to introduce. This is intentionally
 * canonical rather than field-by-field: newly added persisted authority must
 * not silently escape the immutable progression firewall. */
bool SameAlternativeRecoveryProgression(
    const AlternativeRecoveryRecord& current,
    const AlternativeRecoveryRecord& next)
{
    if (current.version != next.version || current.expired || next.expired ||
        next.updated_at < current.updated_at ||
        static_cast<uint8_t>(next.phase) !=
            static_cast<uint8_t>(current.phase) + 1) {
        return false;
    }

    AlternativeRecoveryRecord normalized{next};
    normalized.phase = current.phase;
    normalized.updated_at = current.updated_at;
    switch (current.phase) {
    case AlternativeRecoveryPhase::CAPACITY_PENDING:
        if (next.phase != AlternativeRecoveryPhase::REQUEST_READY) return false;
        normalized.capacity_snapshot = current.capacity_snapshot;
        normalized.recovery_request = current.recovery_request;
        normalized.recovery_request_hash = current.recovery_request_hash;
        break;
    case AlternativeRecoveryPhase::REQUEST_READY:
        if (next.phase != AlternativeRecoveryPhase::RESPONSE_VALIDATED) {
            return false;
        }
        normalized.recovery_response = current.recovery_response;
        normalized.recovery_authorization = current.recovery_authorization;
        break;
    case AlternativeRecoveryPhase::RESPONSE_VALIDATED:
        if (next.phase != AlternativeRecoveryPhase::USER_SIGNED) return false;
        normalized.user_signed_psbt = current.user_signed_psbt;
        normalized.accepted_recovery_authorization_commitment =
            current.accepted_recovery_authorization_commitment;
        normalized.recovery_authorization_accepted_at =
            current.recovery_authorization_accepted_at;
        break;
    case AlternativeRecoveryPhase::USER_SIGNED:
        if (next.phase != AlternativeRecoveryPhase::FINAL_COMMITTED) return false;
        normalized.final_transaction = current.final_transaction;
        normalized.expected_wtxid = current.expected_wtxid;
        normalized.signed_result = current.signed_result;
        break;
    case AlternativeRecoveryPhase::FINAL_COMMITTED:
        return false;
    }
    return SameAlternativeRecoveryRecord(current, normalized);
}

// -------------------------------------------------------------------------
// Alternative-provider recovery
// -------------------------------------------------------------------------
// Recovery is intentionally represented as another fully bound authorization,
// not as permission to edit the original transaction. The replacement must
// return the client's DD inputs to wallet-owned scripts and has independent,
// finite provider-budget authorization.
bool ValidateAlternativeRecoveryRecordShape(
    const AlternativeRecoveryRecord& recovery,
    std::string& error)
{
    if (recovery.version != AlternativeRecoveryRecord::CURRENT_VERSION ||
        !IsCanonicalRequestId(recovery.request_id) || recovery.session_id.IsNull() ||
        recovery.recovery_id.IsNull() || recovery.original_provider_id.IsNull() ||
        recovery.recovery_provider_id.IsNull() || recovery.offer_id.IsNull() ||
        recovery.policy_hash.IsNull() ||
        recovery.original_provider_id == recovery.recovery_provider_id ||
        (recovery.privacy_profile != PrivacyProfile::STANDARD &&
         recovery.privacy_profile != PrivacyProfile::HIGH) ||
        !recovery.recovery_provider_identity_key.IsFullyValid() ||
        GetPaymasterId(recovery.recovery_provider_identity_key) !=
            recovery.recovery_provider_id ||
        recovery.recovery_provider_endpoint.empty() ||
        recovery.recovery_provider_endpoint.size() > MAX_RECOVERY_ENDPOINT_BYTES ||
        recovery.original_commit_key.IsNull() ||
        recovery.original_template_commitment.IsNull() ||
        recovery.selected_maximum_service_fee.value < 0 ||
        recovery.selected_service_fee.value < 0 ||
        recovery.selected_service_fee.value >
            recovery.selected_maximum_service_fee.value ||
        recovery.client_nonce.IsNull() || recovery.created_at <= 0 ||
        recovery.updated_at < recovery.created_at ||
        recovery.recovery_id != GetAlternativeRecoveryId(
                                    recovery.request_id, recovery.session_id,
                                    recovery.recovery_provider_id, recovery.client_nonce) ||
        !DigiDollar::Paymaster::IsSupportedDirectProtocolVersion(recovery.capacity_request.version) ||
        recovery.capacity_request.genesis_hash.IsNull() ||
        recovery.capacity_request.provider_id != recovery.recovery_provider_id ||
        recovery.capacity_request.request_id != recovery.request_id ||
        recovery.capacity_request.session_id != recovery.session_id ||
        recovery.capacity_request.client_nonce != recovery.client_nonce ||
        recovery.capacity_request.requested_slots != 1 ||
        recovery.capacity_request.created_at <= 0 ||
        recovery.capacity_request.expires_at <=
            recovery.capacity_request.created_at ||
        recovery.capacity_proof_claim_candidate.size() >
            MAX_EQUIVOCATION_ARTIFACT_BYTES) {
        error = recovery.original_provider_id == recovery.recovery_provider_id ? "PAYMASTER_RECOVERY_PROVIDER_MUST_DIFFER" : "PAYMASTER_INVALID_ALTERNATIVE_RECOVERY";
        return false;
    }
    const bool closed_provider_submit = recovery.provider_side && recovery.phase == AlternativeRecoveryPhase::USER_SIGNED;
    if (recovery.expired &&
        ((recovery.provider_side &&
          recovery.phase != AlternativeRecoveryPhase::RESPONSE_VALIDATED && !closed_provider_submit) ||
         (!recovery.provider_side &&
          recovery.phase > AlternativeRecoveryPhase::RESPONSE_VALIDATED) ||
         (!closed_provider_submit && !recovery.user_signed_psbt.empty()) ||
         !recovery.final_transaction.empty() ||
         !recovery.expected_wtxid.IsNull())) {
        error = "PAYMASTER_INVALID_EXPIRED_RECOVERY";
        return false;
    }

    if (recovery.phase >= AlternativeRecoveryPhase::REQUEST_READY) {
        const AlternativeRecoveryRequest& request = recovery.recovery_request;
        if (!ValidateAlternativeRecoveryRequestEnvelope(
                request, recovery.capacity_request.genesis_hash,
                request.created_at, error) ||
            request.request_id != recovery.request_id ||
            request.session_id != recovery.session_id ||
            request.original_provider_id != recovery.original_provider_id ||
            request.recovery_provider_id != recovery.recovery_provider_id ||
            request.privacy_profile != recovery.privacy_profile ||
            request.offer_id != recovery.offer_id ||
            request.policy_hash != recovery.policy_hash ||
            request.original_commit_key != recovery.original_commit_key ||
            request.original_template_commitment !=
                recovery.original_template_commitment ||
            !(request.maximum_service_fee ==
              recovery.selected_maximum_service_fee) ||
            !(request.service_fee == recovery.selected_service_fee) ||
            request.client_nonce != recovery.client_nonce ||
            CanonicalBytes(request.capacity_request) !=
                CanonicalBytes(recovery.capacity_request) ||
            recovery.recovery_request_hash !=
                GetAlternativeRecoveryRequestHash(request)) {
            if (error.empty()) error = "PAYMASTER_RECOVERY_REQUEST_MISMATCH";
            return false;
        }
    } else if (!recovery.recovery_request_hash.IsNull()) {
        error = "PAYMASTER_RECOVERY_PREMATURE_REQUEST_HASH";
        return false;
    }

    if (recovery.phase >= AlternativeRecoveryPhase::RESPONSE_VALIDATED) {
        const ValidatedCapacitySnapshot& snapshot = recovery.capacity_snapshot;
        if (snapshot.version != ValidatedCapacitySnapshot::CURRENT_VERSION ||
            snapshot.snapshot_id != recovery.recovery_request.capacity_snapshot_id ||
            snapshot.resource_commitment !=
                recovery.recovery_request.capacity_resource_commitment ||
            snapshot.session_id != recovery.session_id ||
            snapshot.provider_id != recovery.recovery_provider_id ||
            snapshot.client_nonce != recovery.client_nonce ||
            snapshot.funding_model != FundingModel::USER_PAID ||
            snapshot.requires_carrier !=
                (recovery.recovery_request.service_fee.value > 0 &&
                 recovery.recovery_request.service_fee.value < 100) ||
            snapshot.request_hash != Hash(CanonicalBytes(recovery.capacity_request)) ||
            snapshot.capacity_proof.empty() || snapshot.expires_at <= snapshot.created_at ||
            !ValidateAlternativeRecoveryResponse(
                recovery.recovery_response, recovery.recovery_request,
                recovery.recovery_provider_identity_key,
                recovery.recovery_response.created_at, error) ||
            recovery.recovery_response.recovery_id != recovery.recovery_id) {
            if (error.empty()) error = "PAYMASTER_RECOVERY_RESPONSE_MISMATCH";
            return false;
        }
        if (!ValidateRecoveryAuthorizationManifest(
                recovery.recovery_authorization,
                recovery.recovery_request, recovery.recovery_response,
                recovery.recovery_response.created_at, error)) {
            return false;
        }
    } else if (!recovery.recovery_authorization.authorization_commitment.IsNull() ||
               !recovery.accepted_recovery_authorization_commitment.IsNull() ||
               recovery.recovery_authorization_accepted_at != 0) {
        error = "PAYMASTER_PREMATURE_RECOVERY_AUTHORIZATION";
        return false;
    }

    const bool has_provider_budget_binding =
        !recovery.provider_safety_policy_hash.IsNull() ||
        !recovery.provider_budget_reservation_id.IsNull() ||
        !recovery.provider_netgroup_bucket.IsNull() ||
        recovery.provider_maximum_network_fee.value != 0;
    if (recovery.provider_side &&
        recovery.phase >= AlternativeRecoveryPhase::RESPONSE_VALIDATED) {
        const AlternativeRecoveryManifest& manifest =
            recovery.recovery_response.manifest;
        if (recovery.provider_safety_policy_hash.IsNull() ||
            recovery.provider_budget_reservation_id !=
                recovery.recovery_response.recovery_commit_key ||
            recovery.provider_netgroup_bucket.IsNull() ||
            recovery.provider_maximum_network_fee.value <= 0 ||
            !(recovery.provider_maximum_network_fee == manifest.network_fee)) {
            error = "PAYMASTER_PROVIDER_RECOVERY_BUDGET_BINDING_MISMATCH";
            return false;
        }
    } else if (has_provider_budget_binding) {
        // Client records and pre-response provider records have no authority
        // over the provider's wallet-local budget.
        error = "PAYMASTER_PROVIDER_RECOVERY_BUDGET_BINDING_MISMATCH";
        return false;
    }

    const bool has_recovery_acceptance =
        !recovery.accepted_recovery_authorization_commitment.IsNull() ||
        recovery.recovery_authorization_accepted_at != 0;
    const bool complete_recovery_acceptance =
        !recovery.provider_side &&
        recovery.accepted_recovery_authorization_commitment ==
            recovery.recovery_authorization.authorization_commitment &&
        recovery.recovery_authorization_accepted_at > 0 &&
        recovery.recovery_authorization_accepted_at >= recovery.created_at &&
        recovery.recovery_authorization_accepted_at <= recovery.updated_at &&
        IsValidPaymasterPeerTimestamp(recovery.recovery_response.created_at,
            recovery.recovery_authorization_accepted_at) &&
        recovery.recovery_authorization_accepted_at <=
            recovery.recovery_authorization.expires_at;
    if (recovery.provider_side && has_recovery_acceptance) {
        error = "PAYMASTER_INVALID_RECOVERY_USER_PSBT";
        return false;
    }
    if (!recovery.provider_side && has_recovery_acceptance &&
        !complete_recovery_acceptance) {
        error = "PAYMASTER_RECOVERY_AUTHORIZATION_COMMITMENT_MISMATCH";
        return false;
    }
    if (recovery.phase >= AlternativeRecoveryPhase::USER_SIGNED) {
        if (!recovery.provider_side && !complete_recovery_acceptance) {
            error = "PAYMASTER_RECOVERY_AUTHORIZATION_COMMITMENT_REQUIRED";
            return false;
        }
        if (recovery.user_signed_psbt.empty() ||
            recovery.user_signed_psbt.size() > MAX_DIRECT_PSBT_BYTES) {
            error = "PAYMASTER_INVALID_RECOVERY_USER_PSBT";
            return false;
        }
    } else if (!recovery.user_signed_psbt.empty() ||
               (has_recovery_acceptance &&
                recovery.phase != AlternativeRecoveryPhase::RESPONSE_VALIDATED)) {
        error = "PAYMASTER_PREMATURE_RECOVERY_USER_PSBT";
        return false;
    }

    if (recovery.phase == AlternativeRecoveryPhase::FINAL_COMMITTED) {
        if (recovery.expired || recovery.final_transaction.empty() ||
            recovery.expected_wtxid.IsNull() ||
            !ValidatePaymasterResult(
                recovery.signed_result,
                recovery.capacity_request.genesis_hash,
                recovery.recovery_provider_id,
                recovery.recovery_response.recovery_commit_key,
                recovery.recovery_provider_identity_key, 1, error) ||
            !recovery.signed_result.final_transaction ||
            CanonicalBytes(*recovery.signed_result.final_transaction) !=
                recovery.final_transaction) {
            if (error.empty()) error = "PAYMASTER_INVALID_FINAL_RECOVERY";
            return false;
        }
    } else if (!recovery.final_transaction.empty() ||
               !recovery.expected_wtxid.IsNull() ||
               recovery.signed_result.result_sequence != 0) {
        if (error.empty()) {
            error = "PAYMASTER_INVALID_FINAL_RECOVERY";
        }
        return false;
    }
    error.clear();
    return true;
}

bool ValidateProviderAlternativeRecoveryCommitBinding(
    const AlternativeRecoveryRecord& recovery,
    const ProviderCommitRecord& commit,
    CMutableTransaction& transaction,
    std::vector<COutPoint>& provider_inputs,
    std::string& error)
{
    ResetDefault(transaction);
    provider_inputs.clear();
    try {
        SpanReader stream{::PROTOCOL_VERSION, recovery.final_transaction};
        stream >> transaction;
        if (!stream.empty()) {
            throw std::ios_base::failure("trailing transaction data");
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_INVALID_FINAL_RECOVERY";
        return false;
    }

    const CTransaction final_tx{transaction};
    const AlternativeRecoveryManifest& manifest =
        recovery.recovery_response.manifest;
    provider_inputs = manifest.recovery_provider_carrier_inputs;
    provider_inputs.insert(provider_inputs.end(),
                           manifest.recovery_provider_dgb_inputs.begin(),
                           manifest.recovery_provider_dgb_inputs.end());
    const PaymasterResult& result = recovery.signed_result;
    if (!recovery.provider_side || recovery.expired ||
        recovery.phase != AlternativeRecoveryPhase::FINAL_COMMITTED ||
        !ValidateAlternativeRecoveryRecordShape(recovery, error) ||
        final_tx.GetHash() != manifest.unsigned_txid ||
        final_tx.GetWitnessHash() != recovery.expected_wtxid ||
        commit.version != ProviderCommitRecord::CURRENT_VERSION ||
        commit.commit_key != recovery.recovery_response.recovery_commit_key ||
        commit.provider_id != recovery.recovery_provider_id ||
        commit.quote_id != recovery.recovery_id ||
        commit.template_commitment != manifest.template_commitment ||
        commit.final_txid != final_tx.GetHash() ||
        commit.raw_transaction_hash != Hash(recovery.final_transaction) ||
        commit.final_transaction != recovery.final_transaction ||
        commit.provider_inputs != provider_inputs || !result.txid ||
        *result.txid != commit.final_txid || !result.raw_transaction_hash ||
        *result.raw_transaction_hash != commit.raw_transaction_hash ||
        !result.final_transaction ||
        CanonicalBytes(*result.final_transaction) != commit.final_transaction) {
        if (error.empty()) error = "PAYMASTER_INVALID_PROVIDER_RECOVERY_COMMIT";
        ResetDefault(transaction);
        provider_inputs.clear();
        return false;
    }
    error.clear();
    return true;
}

// -------------------------------------------------------------------------
// Final-artifact reconciliation
// -------------------------------------------------------------------------
// Txid alone is insufficient for witness transactions. Persist and compare the
// exact final artifact so a peer cannot turn the same non-witness transaction
// into a different finality observation by supplying altered witness data.
bool DecodeExactFinalArtifact(const std::vector<unsigned char>& bytes,
                              const uint256& expected_txid,
                              ExactFinalArtifact& artifact,
                              std::string& error)
{
    ResetDefault(artifact);
    if (bytes.empty() || expected_txid.IsNull()) {
        error = "PAYMASTER_FINAL_TRANSACTION_MISSING";
        return false;
    }
    try {
        SpanReader stream{::PROTOCOL_VERSION, bytes};
        stream >> artifact.transaction;
        if (!stream.empty()) {
            throw std::ios_base::failure("trailing final transaction data");
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_FINAL_TRANSACTION_ENCODING";
        return false;
    }
    const CTransaction transaction{artifact.transaction};
    const std::vector<unsigned char> canonical = CanonicalBytes(transaction);
    if (canonical != bytes || transaction.GetHash() != expected_txid) {
        ResetDefault(artifact);
        error = "PAYMASTER_FINAL_TRANSACTION_BINDING_MISMATCH";
        return false;
    }
    artifact.bytes = bytes;
    artifact.txid = transaction.GetHash();
    artifact.wtxid = transaction.GetWitnessHash();
    error.clear();
    return true;
}

bool LoadPaymentFinalArtifact(WalletBatch& batch,
                              const PaymentSession& session,
                              ExactFinalArtifact& artifact,
                              std::optional<ProviderAttempt>& observed_attempt,
                              std::string& error)
{
    ResetDefault(artifact);
    observed_attempt.reset();
    if (session.final_txid.IsNull()) return true;

    for (const uint256& attempt_id : session.attempt_ids) {
        ProviderAttempt candidate;
        const DatabaseReadStatus attempt_status =
            batch.ReadPaymasterAttemptWithStatus(attempt_id, candidate);
        if (attempt_status != DatabaseReadStatus::FOUND) {
            error = PersistedReadError(
                attempt_status, "ProviderAttempt", candidate,
                "PAYMASTER_FINAL_ATTEMPT_MISSING",
                "PAYMASTER_INVALID_PERSISTED_ATTEMPT");
            return false;
        }
        if (candidate.final_txid != session.final_txid) {
            continue;
        }
        ExactFinalArtifact candidate_artifact;
        if (!DecodeExactFinalArtifact(candidate.final_transaction,
                                      session.final_txid,
                                      candidate_artifact, error)) {
            return false;
        }
        if (!artifact.txid.IsNull() &&
            artifact.bytes != candidate_artifact.bytes) {
            error = "PAYMASTER_FINAL_TRANSACTION_STORAGE_CONFLICT";
            return false;
        }
        if (observed_attempt &&
            observed_attempt->attempt_id != candidate.attempt_id) {
            error = "PAYMASTER_FINAL_TRANSACTION_STORAGE_CONFLICT";
            return false;
        }
        artifact = std::move(candidate_artifact);
        observed_attempt = std::move(candidate);
    }
    if (!observed_attempt) {
        error = "PAYMASTER_FINAL_TRANSACTION_MISSING";
        return false;
    }
    error.clear();
    return true;
}

bool LoadRecoveryFinalArtifact(WalletBatch& batch,
                               const PaymentSession& session,
                               ExactFinalArtifact& artifact,
                               std::string& error)
{
    ResetDefault(artifact);
    if (session.recovery_txid.IsNull()) return true;

    SelfRecoveryRecord recovery;
    const DatabaseReadStatus recovery_status =
        batch.ReadPaymasterRecoveryWithStatus(session.request_id, recovery);
    if (recovery_status != DatabaseReadStatus::FOUND) {
        error = PersistedReadError(
            recovery_status, "SelfRecoveryRecord", recovery,
            "PAYMASTER_RECOVERY_FINAL_MISSING",
            "PAYMASTER_INVALID_PERSISTED_RECOVERY");
        return false;
    }
    if (recovery.session_id != session.session_id ||
        recovery.recovery_txid != session.recovery_txid ||
        recovery.raw_transaction_hash != Hash(recovery.final_transaction) ||
        !DecodeExactFinalArtifact(recovery.final_transaction,
                                  session.recovery_txid, artifact, error)) {
        if (error.empty()) error = "PAYMASTER_RECOVERY_FINAL_MISSING";
        return false;
    }

    uint256 alternative_id;
    const DatabaseReadStatus alternative_request_status =
        batch.ReadPaymasterAlternativeRecoveryRequestWithStatus(
            session.request_id, alternative_id);
    if (alternative_request_status == DatabaseReadStatus::FOUND) {
        AlternativeRecoveryRecord alternative;
        const DatabaseReadStatus alternative_status =
            batch.ReadPaymasterAlternativeRecoveryWithStatus(alternative_id,
                                                             alternative);
        if (alternative_status != DatabaseReadStatus::FOUND) {
            error = PersistedReadError(
                alternative_status, "AlternativeRecoveryRecord", alternative,
                "PAYMASTER_ALTERNATIVE_RECOVERY_FINAL_MISSING",
                "PAYMASTER_INVALID_PERSISTED_ALTERNATIVE_RECOVERY");
            return false;
        }
        if (alternative.provider_side ||
            alternative.session_id != session.session_id ||
            alternative.phase != AlternativeRecoveryPhase::FINAL_COMMITTED ||
            alternative.final_transaction != artifact.bytes ||
            alternative.expected_wtxid != artifact.wtxid) {
            error = "PAYMASTER_ALTERNATIVE_RECOVERY_FINAL_MISMATCH";
            return false;
        }
    } else if (alternative_request_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_ALTERNATIVE_RECOVERY_INDEX_DATABASE_READ";
        return false;
    }
    error.clear();
    return true;
}

// -------------------------------------------------------------------------
// Equivocation evidence and capacity admission
// -------------------------------------------------------------------------
// Evidence is staged before it is promoted to a local provider block. This
// keeps detection crash-safe and ensures an exact replay is harmless while two
// contradictory signed artifacts remain auditable.
bool SameCapacitySnapshot(const ValidatedCapacitySnapshot& lhs,
                          const ValidatedCapacitySnapshot& rhs)
{
    return lhs.version == rhs.version && lhs.snapshot_id == rhs.snapshot_id &&
           lhs.resource_commitment == rhs.resource_commitment &&
           lhs.session_id == rhs.session_id && lhs.attempt_id == rhs.attempt_id &&
           lhs.provider_id == rhs.provider_id && lhs.client_nonce == rhs.client_nonce &&
           lhs.request_hash == rhs.request_hash &&
           lhs.capacity_proof == rhs.capacity_proof && lhs.created_at == rhs.created_at &&
           lhs.expires_at == rhs.expires_at && lhs.validated_at == rhs.validated_at &&
           lhs.funding_model == rhs.funding_model &&
           lhs.requires_carrier == rhs.requires_carrier;
}

bool SameEquivocationEvidence(const PaymasterEquivocationEvidence& lhs,
                              const PaymasterEquivocationEvidence& rhs)
{
    // observed_at is local metadata rather than part of the provider's signed
    // claim. Retrying the same two canonical artifacts must therefore remain
    // idempotent even if the retry is observed at a later wall-clock time.
    return lhs.version == rhs.version && lhs.evidence_id == rhs.evidence_id &&
           lhs.kind == rhs.kind && lhs.provider_id == rhs.provider_id &&
           lhs.semantic_key == rhs.semantic_key &&
           lhs.first_artifact_hash == rhs.first_artifact_hash &&
           lhs.second_artifact_hash == rhs.second_artifact_hash &&
           lhs.first_artifact == rhs.first_artifact &&
           lhs.second_artifact == rhs.second_artifact;
}

bool StagePendingEquivocationLocked(
    WalletBatch& batch,
    const PaymasterEquivocationEvidence& evidence,
    std::string& error)
{
    if (!ValidateEquivocationEvidence(evidence)) {
        error = "PAYMASTER_INVALID_EQUIVOCATION_EVIDENCE";
        return false;
    }
    PaymasterEquivocationEvidence existing;
    const DatabaseReadStatus status =
        batch.ReadPaymasterPendingEquivocation(evidence.provider_id, existing);
    if (status == DatabaseReadStatus::READ_ERROR) {
        error = "PAYMASTER_PENDING_EQUIVOCATION_DATABASE_READ";
        return false;
    }
    if (status == DatabaseReadStatus::FOUND) {
        if (!SameEquivocationEvidence(existing, evidence)) {
            error = "PAYMASTER_PENDING_EQUIVOCATION_CONFLICT";
            return false;
        }
        error.clear();
        return true;
    }

    // Phase 1 is deliberately its own commit. Once this succeeds, a later
    // write error or process crash cannot erase the verified candidate.
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterPendingEquivocation(evidence, false)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    error.clear();
    return true;
}

bool PromotePendingEquivocationLocked(WalletBatch& batch,
                                      const PaymasterId& provider_id,
                                      std::string& error)
{
    if (provider_id.IsNull()) {
        error = "PAYMASTER_INVALID_PROVIDER_ID";
        return false;
    }
    PaymasterEquivocationEvidence evidence;
    const DatabaseReadStatus pending_status =
        batch.ReadPaymasterPendingEquivocation(provider_id, evidence);
    if (pending_status == DatabaseReadStatus::READ_ERROR) {
        error = "PAYMASTER_PENDING_EQUIVOCATION_DATABASE_READ";
        return false;
    }
    if (pending_status == DatabaseReadStatus::NOT_FOUND) {
        error.clear();
        return true;
    }

    PaymasterEquivocationEvidence existing_evidence;
    const DatabaseReadStatus evidence_status =
        batch.ReadPaymasterEquivocationEvidence(evidence.evidence_id,
                                                existing_evidence);
    if (evidence_status == DatabaseReadStatus::READ_ERROR) {
        error = "PAYMASTER_EQUIVOCATION_EVIDENCE_DATABASE_READ";
        return false;
    }
    if (evidence_status == DatabaseReadStatus::FOUND &&
        !SameEquivocationEvidence(existing_evidence, evidence)) {
        error = "PAYMASTER_EQUIVOCATION_EVIDENCE_CONFLICT";
        return false;
    }

    PaymasterProviderBlock existing_block;
    const DatabaseReadStatus block_status =
        batch.ReadPaymasterProviderBlock(provider_id, existing_block);
    if (block_status == DatabaseReadStatus::READ_ERROR) {
        error = "PAYMASTER_PROVIDER_BLOCK_DATABASE_READ";
        return false;
    }
    if (block_status == DatabaseReadStatus::FOUND &&
        existing_block.evidence_id == evidence.evidence_id &&
        existing_block.kind != evidence.kind) {
        error = "PAYMASTER_PROVIDER_BLOCK_CONFLICT";
        return false;
    }

    PaymasterProviderBlock block;
    block.provider_id = provider_id;
    block.evidence_id = evidence.evidence_id;
    block.kind = evidence.kind;
    block.blocked_at = evidence.observed_at;
    if (!ValidateProviderBlock(block)) {
        error = "PAYMASTER_INVALID_PROVIDER_BLOCK";
        return false;
    }

    // Phase 2 makes the final evidence, permanent block (when one does not
    // already exist), and pending erasure one atomic database transition.
    // A provider already blocked by other valid evidence remains blocked; the
    // new evidence is still retained before its pending record is removed.
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if ((evidence_status == DatabaseReadStatus::NOT_FOUND &&
         !batch.WritePaymasterEquivocationEvidence(evidence, false)) ||
        (block_status == DatabaseReadStatus::NOT_FOUND &&
         !batch.WritePaymasterProviderBlock(block, false)) ||
        !batch.ErasePaymasterPendingEquivocation(provider_id)) {
        return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    error.clear();
    return true;
}

bool PersistEquivocation(WalletBatch& batch,
                         EquivocationKind kind,
                         const PaymasterId& provider_id,
                         const uint256& semantic_key,
                         const std::vector<unsigned char>& first_artifact,
                         const std::vector<unsigned char>& second_artifact,
                         int64_t now,
                         std::string& error)
{
    PaymasterEquivocationEvidence evidence;
    evidence.kind = kind;
    evidence.provider_id = provider_id;
    evidence.semantic_key = semantic_key;
    evidence.first_artifact_hash = Hash(first_artifact);
    evidence.second_artifact_hash = Hash(second_artifact);
    evidence.first_artifact = first_artifact;
    evidence.second_artifact = second_artifact;
    if (evidence.second_artifact_hash < evidence.first_artifact_hash) {
        std::swap(evidence.first_artifact_hash, evidence.second_artifact_hash);
        std::swap(evidence.first_artifact, evidence.second_artifact);
    }
    evidence.observed_at = now;
    evidence.evidence_id = GetEquivocationEvidenceId(
        kind, provider_id, semantic_key, evidence.first_artifact_hash,
        evidence.second_artifact_hash);
    if (!ValidateEquivocationEvidence(evidence)) {
        error = "PAYMASTER_INVALID_EQUIVOCATION_EVIDENCE";
        return false;
    }
    return StagePendingEquivocationLocked(batch, evidence, error) &&
           PromotePendingEquivocationLocked(batch, provider_id, error);
}

bool DecodeCanonicalCapacityProof(const std::vector<unsigned char>& bytes,
                                  PaymasterCapacityProof& proof)
{
    if (bytes.empty() || bytes.size() > MAX_EQUIVOCATION_ARTIFACT_BYTES) return false;
    try {
        SpanReader stream{::PROTOCOL_VERSION, bytes};
        stream >> proof;
        if (!stream.empty()) return false;
        CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
        canonical << proof;
        const auto canonical_bytes = MakeUCharSpan(canonical);
        return std::equal(canonical_bytes.begin(), canonical_bytes.end(),
                          bytes.begin(), bytes.end());
    } catch (const std::ios_base::failure&) {
        return false;
    }
}

bool DecodeCanonicalCapacityRequest(const std::vector<unsigned char>& bytes,
                                    PaymasterCapacityRequest& request)
{
    if (bytes.empty() || bytes.size() > MAX_EQUIVOCATION_ARTIFACT_BYTES) return false;
    try {
        SpanReader stream{::PROTOCOL_VERSION, bytes};
        stream >> request;
        if (!stream.empty()) return false;
        CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
        canonical << request;
        const auto canonical_bytes = MakeUCharSpan(canonical);
        return std::equal(canonical_bytes.begin(), canonical_bytes.end(),
                          bytes.begin(), bytes.end());
    } catch (const std::ios_base::failure&) {
        return false;
    }
}

uint256 GetPersistedCapacityRequestHash(const PaymasterCapacityProof& proof)
{
    PaymasterCapacityRequest request;
    request.version = proof.version;
    request.genesis_hash = proof.genesis_hash;
    request.provider_id = proof.provider_id;
    request.request_id = proof.request_id;
    request.session_id = proof.session_id;
    request.client_nonce = proof.client_nonce;
    request.funding_model = proof.funding_model;
    request.requires_carrier = proof.requires_carrier;
    request.requested_slots = static_cast<uint16_t>(proof.liquidity_slots.size());
    request.created_at = proof.created_at;
    request.expires_at = proof.expires_at;
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << request;
    return Hash(MakeUCharSpan(stream));
}

PaymasterCapacityRequest GetPersistedCapacityRequest(
    const PaymasterCapacityProof& proof)
{
    PaymasterCapacityRequest request;
    request.version = proof.version;
    request.genesis_hash = proof.genesis_hash;
    request.provider_id = proof.provider_id;
    request.request_id = proof.request_id;
    request.session_id = proof.session_id;
    request.client_nonce = proof.client_nonce;
    request.funding_model = proof.funding_model;
    request.requires_carrier = proof.requires_carrier;
    request.requested_slots =
        static_cast<uint16_t>(proof.liquidity_slots.size());
    request.created_at = proof.created_at;
    request.expires_at = proof.expires_at;
    return request;
}

uint256 GetPersistedCapacitySessionKey(const PaymasterCapacityProof& proof)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Capacity Session v1");
    hasher << proof.provider_id << proof.request_id << proof.session_id;
    return hasher.GetSHA256();
}

// A capacity proof is useful only for the request and pool resources to which
// it was signed. Continuations therefore reload the original canonical request
// and validate the current pool binding instead of trusting caller-supplied
// identifiers.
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
    std::string& error)
{
    return ReadProviderCapacityRequestForContinuationWithStatus(
        batch, identity, expected_genesis, provider_id, request_id, session_id,
        client_nonce, now, request, proof, request_hash, error) == ProviderCapacityProofStatus::FOUND;
}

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
    std::string& error)
{
    error.clear();
    request = {};
    proof = {};
    request_hash.SetNull();
    if (expected_genesis.IsNull() || identity.provider_id != provider_id ||
        provider_id.IsNull() ||
        !IsCanonicalRequestId(request_id) || session_id.IsNull() ||
        client_nonce.IsNull() || now <= 0) {
        error = "PAYMASTER_CAPACITY_CONTINUATION_MISMATCH";
        return ProviderCapacityProofStatus::READ_ERROR;
    }

    PaymasterCapacityProof session_binding;
    session_binding.provider_id = provider_id;
    session_binding.request_id = request_id;
    session_binding.session_id = session_id;
    uint256 nonce_hash, session_hash;
    const auto nonce_status = batch.ReadPaymasterCapacityNonceWithStatus(client_nonce, nonce_hash);
    const auto session_status = batch.ReadPaymasterCapacitySessionWithStatus(
        GetPersistedCapacitySessionKey(session_binding), session_hash);
    if ((nonce_status != DatabaseReadStatus::FOUND && nonce_status != DatabaseReadStatus::NOT_FOUND) ||
        (session_status != DatabaseReadStatus::FOUND && session_status != DatabaseReadStatus::NOT_FOUND)) {
        error = "PAYMASTER_CAPACITY_DATABASE_READ";
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    if (nonce_status == DatabaseReadStatus::NOT_FOUND && session_status == DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_CAPACITY_RESERVATION_MISSING";
        return ProviderCapacityProofStatus::NOT_FOUND;
    }
    request_hash = nonce_status == DatabaseReadStatus::FOUND ? nonce_hash : session_hash;
    std::vector<unsigned char> encoded;
    if (batch.ReadPaymasterCapacityResponseWithStatus(request_hash, encoded) != DatabaseReadStatus::FOUND) {
        // A present index promises its response. Missing target rows are local
        // inconsistency, not proof that this remote request was never admitted.
        error = "PAYMASTER_CAPACITY_DATABASE_READ";
        return ProviderCapacityProofStatus::READ_ERROR;
    }

    if (!DecodeCanonicalCapacityProof(encoded, proof)) {
        error = "PAYMASTER_CAPACITY_RESPONSE_ENCODING";
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    request = GetPersistedCapacityRequest(proof);
    std::string validation_error;
    if (request_hash != GetPersistedCapacityRequestHash(proof) ||
        request_hash != Hash(CanonicalBytes(request)) ||
        request.genesis_hash != expected_genesis ||
        proof.provider_id != provider_id || proof.created_at <= 0 ||
        !ValidateCapacityRequestEnvelope(request, expected_genesis, proof.created_at,
                                         validation_error) ||
        !ValidateCapacityProofEnvelope(proof, request, proof.created_at, validation_error) ||
        !identity.identity_key.IsFullyValid() ||
        GetPaymasterId(identity.identity_key) != provider_id ||
        !identity.identity_key.VerifySchnorr(
            GetCapacityProofSignatureHash(proof), proof.identity_signature)) {
        error = validation_error.empty() ? "PAYMASTER_CAPACITY_RESPONSE_BINDING_MISMATCH" : std::move(validation_error);
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    uint256 proof_nonce_hash, proof_session_hash;
    if ((nonce_status == DatabaseReadStatus::FOUND && proof.client_nonce != client_nonce) ||
        (nonce_status == DatabaseReadStatus::NOT_FOUND &&
         (proof.request_id != request_id || proof.session_id != session_id)) ||
        batch.ReadPaymasterCapacityNonceWithStatus(proof.client_nonce, proof_nonce_hash) != DatabaseReadStatus::FOUND ||
        batch.ReadPaymasterCapacitySessionWithStatus(GetPersistedCapacitySessionKey(proof), proof_session_hash) != DatabaseReadStatus::FOUND ||
        proof_nonce_hash != request_hash || proof_session_hash != request_hash) {
        error = "PAYMASTER_CAPACITY_RESPONSE_INDEX_MISMATCH";
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    if (proof.request_id != request_id || proof.session_id != session_id || proof.client_nonce != client_nonce) {
        // The local signed response is intact; the peer changed its binding.
        error = "PAYMASTER_CAPACITY_CONTINUATION_MISMATCH";
        return ProviderCapacityProofStatus::REQUEST_MISMATCH;
    }
    if (nonce_status != DatabaseReadStatus::FOUND || session_status != DatabaseReadStatus::FOUND ||
        nonce_hash != request_hash || session_hash != request_hash) {
        error = "PAYMASTER_CAPACITY_RESPONSE_INDEX_MISMATCH";
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    ProviderCapacityReleaseRecord release;
    const auto release_status = batch.ReadPaymasterCapacityReleaseWithStatus(request_hash, release);
    if (release_status != DatabaseReadStatus::FOUND && release_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_CAPACITY_RELEASE_CONFLICT";
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    if (release_status == DatabaseReadStatus::FOUND && release.client_nonce != client_nonce) {
        error = "PAYMASTER_CAPACITY_RELEASE_CONFLICT";
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    if (release_status == DatabaseReadStatus::FOUND || request.expires_at <= now) {
        error = "PAYMASTER_CAPACITY_ADMISSION_EXPIRED";
        return ProviderCapacityProofStatus::EXPIRED;
    }
    if (!ValidateCapacityRequestEnvelope(request, expected_genesis, now, error) ||
        !ValidateCapacityProofEnvelope(proof, request, now, error)) {
        // An intact artifact that is not yet valid can reflect a local clock
        // rollback. Keep it for reconciliation instead of blaming the peer.
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    return ProviderCapacityProofStatus::FOUND;
}

bool CapacityProofMatchesPoolEntry(const CapacityDGBInput& input,
                                   const ProviderPoolEntry& entry)
{
    const CTransaction creating_tx{input.input.creating_tx};
    return entry.purpose == PoolPurpose::OPERATIONAL &&
           entry.asset == PoolAsset::DGB && entry.outpoint == input.input.outpoint &&
           entry.dgb_value == input.input.value &&
           creating_tx.GetHash() == input.input.outpoint.hash &&
           input.input.outpoint.n < creating_tx.vout.size() &&
           creating_tx.vout[input.input.outpoint.n].nValue == input.input.value.value &&
           creating_tx.vout[input.input.outpoint.n].scriptPubKey == entry.script_pub_key;
}

bool CapacityProofMatchesPoolEntry(const CapacityDDCarrier& carrier,
                                   const ProviderPoolEntry& entry)
{
    const CTransaction creating_tx{carrier.carrier.creating_tx};
    return entry.purpose == PoolPurpose::OPERATIONAL &&
           entry.asset == PoolAsset::DD_CARRIER &&
           entry.outpoint == carrier.carrier.outpoint &&
           entry.carrier_value == carrier.carrier.value &&
           creating_tx.GetHash() == carrier.carrier.outpoint.hash &&
           carrier.carrier.outpoint.n < creating_tx.vout.size() &&
           creating_tx.vout[carrier.carrier.outpoint.n].scriptPubKey ==
               entry.script_pub_key;
}

bool ValidateProviderCapacityAdmissionForCommit(
    const ProviderBudgetLedger& ledger,
    const PaymasterCapacityRequest& request,
    const uint256& request_hash,
    const uint256& quote_request_hash,
    const uint256& commit_key,
    const uint256& netgroup_bucket,
    CapacityAdmissionState expected_state,
    int64_t effective_now,
    std::string& error)
{
    const uint256 request_key = GetProviderRequestSlotKey(
        request.provider_id, request.request_id, request.session_id);
    if (request_key.IsNull() || request_hash.IsNull() ||
        quote_request_hash.IsNull() || commit_key.IsNull() ||
        netgroup_bucket.IsNull() || effective_now <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_PROMOTION";
        return false;
    }
    const auto first = std::find_if(
        ledger.capacity_admissions.begin(), ledger.capacity_admissions.end(),
        [&](const ProviderCapacityAdmission& admission) {
            return admission.request_key == request_key;
        });
    if (first == ledger.capacity_admissions.end()) {
        error = "PAYMASTER_CAPACITY_ADMISSION_MISSING";
        return false;
    }
    if (std::find_if(
            std::next(first), ledger.capacity_admissions.end(),
            [&](const ProviderCapacityAdmission& admission) {
                return admission.request_key == request_key;
            }) != ledger.capacity_admissions.end()) {
        error = "PAYMASTER_CAPACITY_ADMISSION_CONFLICT";
        return false;
    }
    if (first->request_hash != request_hash ||
        first->netgroup_bucket != netgroup_bucket ||
        first->funding_model != request.funding_model ||
        first->requires_carrier != request.requires_carrier ||
        first->expires_at != request.expires_at ||
        first->expires_at <= effective_now || first->state != expected_state) {
        error = first->expires_at <= effective_now ? "PAYMASTER_CAPACITY_ADMISSION_EXPIRED" : "PAYMASTER_CAPACITY_ADMISSION_CONFLICT";
        return false;
    }
    if (expected_state == CapacityAdmissionState::RESERVED) {
        if (!first->quote_request_hash.IsNull() ||
            !first->commit_key.IsNull()) {
            error = "PAYMASTER_CAPACITY_ADMISSION_CONFLICT";
            return false;
        }
    } else if (expected_state == CapacityAdmissionState::PROMOTED) {
        if (first->quote_request_hash != quote_request_hash ||
            first->commit_key != commit_key) {
            error = "PAYMASTER_CAPACITY_PROMOTION_CONFLICT";
            return false;
        }
    } else {
        error = "PAYMASTER_CAPACITY_ADMISSION_CONFLICT";
        return false;
    }
    return true;
}

bool ValidateCapacityPoolBinding(
    const PaymasterCapacityProof& proof,
    const std::set<COutPoint>& expected_dgb,
    const std::set<COutPoint>& expected_carriers,
    const std::vector<ProviderPoolEntry>& pool,
    const uint256& client_nonce,
    const uint256& active_reservation_id,
    std::string& error)
{
    if (proof.liquidity_slots.size() != 1 || client_nonce.IsNull() ||
        active_reservation_id.IsNull()) {
        error = "PAYMASTER_CAPACITY_RESERVATION_CONFLICT";
        return false;
    }
    const PaymasterLiquiditySlot& slot = proof.liquidity_slots.front();
    std::map<COutPoint, const CapacityDGBInput*> proof_dgb;
    std::map<COutPoint, const CapacityDDCarrier*> proof_carriers;
    for (const CapacityDGBInput& input : slot.dgb_inputs) {
        if (!proof_dgb.emplace(input.input.outpoint, &input).second) {
            error = "PAYMASTER_CAPACITY_RESERVATION_CONFLICT";
            return false;
        }
    }
    if (slot.carrier &&
        !proof_carriers.emplace(slot.carrier->carrier.outpoint,
                                &*slot.carrier)
             .second) {
        error = "PAYMASTER_CAPACITY_RESERVATION_CONFLICT";
        return false;
    }
    std::set<COutPoint> proof_dgb_outpoints;
    std::set<COutPoint> proof_carrier_outpoints;
    for (const auto& [outpoint, input] : proof_dgb) {
        proof_dgb_outpoints.insert(outpoint);
    }
    for (const auto& [outpoint, carrier] : proof_carriers) {
        proof_carrier_outpoints.insert(outpoint);
    }
    if (proof_dgb_outpoints != expected_dgb ||
        proof_carrier_outpoints != expected_carriers ||
        proof.requires_carrier != !expected_carriers.empty()) {
        error = "PAYMASTER_CAPACITY_RESOURCE_ROLE_MISMATCH";
        return false;
    }

    std::set<COutPoint> matched;
    for (const ProviderPoolEntry& entry : pool) {
        const auto dgb = proof_dgb.find(entry.outpoint);
        const auto carrier = proof_carriers.find(entry.outpoint);
        if (dgb != proof_dgb.end() || carrier != proof_carriers.end()) {
            const bool exact_resource =
                dgb != proof_dgb.end() ? CapacityProofMatchesPoolEntry(*dgb->second, entry) : CapacityProofMatchesPoolEntry(*carrier->second, entry);
            if (!exact_resource || entry.state != PoolEntryState::RESERVED ||
                entry.reservation_id != active_reservation_id ||
                !matched.insert(entry.outpoint).second) {
                error = "PAYMASTER_CAPACITY_RESERVATION_CONFLICT";
                return false;
            }
            continue;
        }
        if (entry.reservation_id == client_nonce ||
            entry.reservation_id == active_reservation_id) {
            error = "PAYMASTER_CAPACITY_RESERVATION_CONFLICT";
            return false;
        }
    }
    if (matched.size() != proof_dgb.size() + proof_carriers.size()) {
        error = "PAYMASTER_OPERATIONAL_SLOT_MISSING";
        return false;
    }
    return true;
}

bool ValidateQuoteCapacityResources(
    const PaymasterCapacityProof& proof,
    const PaymasterQuote& quote,
    const ProviderAuthorizationManifest& manifest,
    const std::vector<ProviderPoolEntry>& pool,
    const uint256& client_nonce,
    const uint256& active_reservation_id,
    std::string& error)
{
    std::set<COutPoint> quoted_dgb;
    std::map<COutPoint, const VerifiedDGBInput*> quoted_dgb_inputs;
    for (const VerifiedDGBInput& input : quote.reserved_dgb_inputs) {
        if (!quoted_dgb.insert(input.outpoint).second) {
            error = "PAYMASTER_CAPACITY_RESOURCE_ROLE_MISMATCH";
            return false;
        }
        quoted_dgb_inputs.emplace(input.outpoint, &input);
    }
    std::set<COutPoint> quoted_carriers;
    if (quote.reserved_carrier) {
        quoted_carriers.insert(quote.reserved_carrier->outpoint);
    }
    if (std::set<COutPoint>{manifest.provider_dgb_inputs.begin(),
                            manifest.provider_dgb_inputs.end()} != quoted_dgb ||
        std::set<COutPoint>{manifest.provider_carrier_inputs.begin(),
                            manifest.provider_carrier_inputs.end()} !=
            quoted_carriers ||
        manifest.provider_dgb_inputs.size() != quoted_dgb.size() ||
        manifest.provider_carrier_inputs.size() != quoted_carriers.size() ||
        proof.liquidity_slots.size() != 1) {
        error = "PAYMASTER_CAPACITY_RESOURCE_ROLE_MISMATCH";
        return false;
    }
    const PaymasterLiquiditySlot& slot = proof.liquidity_slots.front();
    for (const CapacityDGBInput& input : slot.dgb_inputs) {
        const auto quoted = quoted_dgb_inputs.find(input.input.outpoint);
        if (quoted == quoted_dgb_inputs.end() ||
            CanonicalBytes(input.input) != CanonicalBytes(*quoted->second)) {
            error = "PAYMASTER_CAPACITY_RESOURCE_ROLE_MISMATCH";
            return false;
        }
    }
    if (slot.carrier.has_value() != quote.reserved_carrier.has_value() ||
        (slot.carrier &&
         CanonicalBytes(slot.carrier->carrier) !=
             CanonicalBytes(*quote.reserved_carrier))) {
        error = "PAYMASTER_CAPACITY_RESOURCE_ROLE_MISMATCH";
        return false;
    }
    return ValidateCapacityPoolBinding(
        proof, quoted_dgb, quoted_carriers, pool, client_nonce,
        active_reservation_id, error);
}

bool ValidateRecoveryCapacityResources(
    const AlternativeRecoveryRecord& recovery,
    const PaymasterCapacityRequest& capacity_request,
    const PaymasterCapacityProof& proof,
    const std::vector<unsigned char>& persisted_proof,
    const std::vector<ProviderPoolEntry>& pool,
    const uint256& active_reservation_id,
    std::string& error)
{
    const AlternativeRecoveryManifest& manifest =
        recovery.recovery_response.manifest;
    const ValidatedCapacitySnapshot& snapshot = recovery.capacity_snapshot;
    if (CanonicalBytes(recovery.capacity_request) !=
            CanonicalBytes(capacity_request) ||
        CanonicalBytes(recovery.recovery_request.capacity_request) !=
            CanonicalBytes(capacity_request) ||
        snapshot.version != ValidatedCapacitySnapshot::CURRENT_VERSION ||
        snapshot.snapshot_id != proof.snapshot_id ||
        snapshot.resource_commitment != GetCapacityResourceCommitment(proof) ||
        snapshot.session_id != recovery.session_id ||
        snapshot.attempt_id != recovery.recovery_id ||
        snapshot.provider_id != recovery.recovery_provider_id ||
        snapshot.client_nonce != recovery.client_nonce ||
        snapshot.request_hash != Hash(CanonicalBytes(capacity_request)) ||
        snapshot.capacity_proof != persisted_proof ||
        snapshot.created_at != proof.created_at ||
        snapshot.expires_at != proof.expires_at ||
        snapshot.funding_model != proof.funding_model ||
        snapshot.requires_carrier != proof.requires_carrier) {
        error = "PAYMASTER_CAPACITY_SNAPSHOT_BINDING_MISMATCH";
        return false;
    }
    const std::set<COutPoint> expected_dgb{
        manifest.recovery_provider_dgb_inputs.begin(),
        manifest.recovery_provider_dgb_inputs.end()};
    const std::set<COutPoint> expected_carriers{
        manifest.recovery_provider_carrier_inputs.begin(),
        manifest.recovery_provider_carrier_inputs.end()};
    if (expected_dgb.size() !=
            manifest.recovery_provider_dgb_inputs.size() ||
        expected_carriers.size() !=
            manifest.recovery_provider_carrier_inputs.size()) {
        error = "PAYMASTER_CAPACITY_RESOURCE_ROLE_MISMATCH";
        return false;
    }
    return ValidateCapacityPoolBinding(
        proof, expected_dgb, expected_carriers, pool, recovery.client_nonce,
        active_reservation_id, error);
}

bool VerifyCapacityEvidenceArtifact(const std::vector<unsigned char>& bytes,
                                    const PaymasterCapacityRequest& request,
                                    const XOnlyPubKey& identity_key,
                                    PaymasterCapacityProof& proof)
{
    std::string validation_error;
    return DecodeCanonicalCapacityProof(bytes, proof) &&
           proof.created_at > 0 &&
           ValidateCapacityProofEnvelope(proof, request, proof.created_at,
                                         validation_error) &&
           identity_key.IsFullyValid() && GetPaymasterId(identity_key) == proof.provider_id &&
           identity_key.VerifySchnorr(GetCapacityProofSignatureHash(proof),
                                      proof.identity_signature);
}

bool ValidatePersistedCapacityClaimCandidate(
    const std::vector<unsigned char>& candidate,
    const PaymasterCapacityRequest& request,
    const XOnlyPubKey& identity_key,
    const char* corruption_error,
    std::string& error)
{
    PaymasterCapacityProof proof;
    if (candidate.empty() ||
        !VerifyCapacityEvidenceArtifact(candidate, request, identity_key,
                                        proof)) {
        error = corruption_error;
        return false;
    }
    error.clear();
    return true;
}

bool CapacityEvidenceWindowsOverlap(const PaymasterCapacityProof& first,
                                    const PaymasterCapacityProof& second)
{
    return std::max(first.created_at, second.created_at) <
           std::min(first.expires_at, second.expires_at);
}

bool RecordCapacityEquivocationLocked(
    WalletBatch& batch,
    const PaymasterCapacityRequest& request,
    const XOnlyPubKey& identity_key,
    const std::vector<unsigned char>& first_capacity_proof,
    const std::vector<unsigned char>& second_capacity_proof,
    const uint256& semantic_key,
    int64_t now,
    std::string& error)
{
    PaymasterCapacityProof first;
    PaymasterCapacityProof second;
    if (first_capacity_proof == second_capacity_proof || semantic_key.IsNull() || now <= 0 ||
        !VerifyCapacityEvidenceArtifact(first_capacity_proof, request, identity_key, first) ||
        !VerifyCapacityEvidenceArtifact(second_capacity_proof, request, identity_key, second) ||
        !CapacityEvidenceWindowsOverlap(first, second) ||
        GetCapacityProofSignatureHash(first) == GetCapacityProofSignatureHash(second)) {
        return false;
    }
    if (!PersistEquivocation(batch, EquivocationKind::CAPACITY, request.provider_id,
                             semantic_key, first_capacity_proof,
                             second_capacity_proof, now, error)) {
        return false;
    }
    error = "PAYMASTER_CAPACITY_EQUIVOCATION";
    return true;
}

uint256 GetCapacityResourceSemanticKey(const PaymasterId& provider_id,
                                       const COutPoint& outpoint)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Capacity Resource v1");
    hasher << provider_id << outpoint;
    return hasher.GetSHA256();
}

bool CapacityProofContainsOutpoint(const PaymasterCapacityProof& proof,
                                   const COutPoint& outpoint)
{
    for (const PaymasterLiquiditySlot& slot : proof.liquidity_slots) {
        if (slot.carrier && slot.carrier->carrier.outpoint == outpoint) {
            return true;
        }
        if (std::any_of(slot.dgb_inputs.begin(), slot.dgb_inputs.end(),
                        [&](const CapacityDGBInput& input) {
                            return input.input.outpoint == outpoint;
                        })) {
            return true;
        }
    }
    return false;
}

bool VerifyCapacityResourceEvidenceArtifact(
    const std::vector<unsigned char>& bytes,
    const PaymasterId& provider_id,
    const XOnlyPubKey& identity_key,
    const COutPoint& outpoint,
    PaymasterCapacityProof& proof)
{
    std::string validation_error;
    return DecodeCanonicalCapacityProof(bytes, proof) &&
           proof.provider_id == provider_id &&
           proof.created_at > 0 &&
           ValidateCapacityProofEnvelope(proof, proof.genesis_hash,
                                         proof.created_at,
                                         validation_error) &&
           identity_key.IsFullyValid() &&
           GetPaymasterId(identity_key) == provider_id &&
           identity_key.VerifySchnorr(GetCapacityProofSignatureHash(proof),
                                      proof.identity_signature) &&
           CapacityProofContainsOutpoint(proof, outpoint);
}

bool RecordCapacityResourceEquivocationLocked(
    WalletBatch& batch,
    const PaymasterId& provider_id,
    const XOnlyPubKey& identity_key,
    const COutPoint& outpoint,
    const std::vector<unsigned char>& first_capacity_proof,
    const std::vector<unsigned char>& second_capacity_proof,
    int64_t now,
    std::string& error)
{
    PaymasterCapacityProof first;
    PaymasterCapacityProof second;
    if (first_capacity_proof == second_capacity_proof || outpoint.IsNull() || now <= 0 ||
        !VerifyCapacityResourceEvidenceArtifact(
            first_capacity_proof, provider_id, identity_key, outpoint, first) ||
        !VerifyCapacityResourceEvidenceArtifact(
            second_capacity_proof, provider_id, identity_key, outpoint, second) ||
        first.genesis_hash != second.genesis_hash ||
        !CapacityEvidenceWindowsOverlap(first, second) ||
        GetCapacityProofSignatureHash(first) ==
            GetCapacityProofSignatureHash(second)) {
        return false;
    }
    if (!PersistEquivocation(
            batch, EquivocationKind::CAPACITY, provider_id,
            GetCapacityResourceSemanticKey(provider_id, outpoint),
            first_capacity_proof, second_capacity_proof, now, error)) {
        return false;
    }
    error = "PAYMASTER_CAPACITY_EQUIVOCATION";
    return true;
}

bool SameCapacityResourceBinding(const CapacityResourceBinding& lhs,
                                 const CapacityResourceBinding& rhs)
{
    return CanonicalBytes(lhs) == CanonicalBytes(rhs);
}

bool PrepareCapacitySnapshotMutation(
    WalletBatch& batch, const PaymasterCapacityRequest& capacity_request,
    const XOnlyPubKey& identity_key, const std::vector<unsigned char>& claim_candidate,
    const ValidatedCapacitySnapshot& snapshot, const PaymasterCapacityProof& proof,
    int64_t now, CapacitySnapshotMutation& plan, std::string& error)
{
    plan = {};
    if (claim_candidate != snapshot.capacity_proof) {
        std::string evidence_error;
        if (RecordCapacityEquivocationLocked(
                batch, capacity_request, identity_key,
                claim_candidate,
                snapshot.capacity_proof, snapshot.request_hash, now,
                evidence_error)) {
            error = evidence_error.empty() ? "PAYMASTER_CAPACITY_EQUIVOCATION" : std::move(evidence_error);
            return false;
        }
        error = evidence_error.empty() ? "PAYMASTER_CAPACITY_CLAIM_CANDIDATE_CONFLICT" : std::move(evidence_error);
        return false;
    }

    ValidatedCapacitySnapshot by_id;
    const auto snapshot_status = batch.ReadPaymasterCapacitySnapshotWithStatus(snapshot.snapshot_id, by_id);
    if (snapshot_status != DatabaseReadStatus::FOUND && snapshot_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_CAPACITY_SNAPSHOT_DATABASE_READ";
        return false;
    }
    if (snapshot_status == DatabaseReadStatus::FOUND &&
        !SameCapacitySnapshot(by_id, snapshot)) {
        std::string evidence_error;
        if (by_id.provider_id == snapshot.provider_id &&
            by_id.request_hash == snapshot.request_hash &&
            RecordCapacityEquivocationLocked(
                batch, capacity_request, identity_key,
                by_id.capacity_proof, snapshot.capacity_proof,
                snapshot.request_hash, now, evidence_error)) {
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
    if (!BuildCapacityResourceBindings(snapshot, proof, plan.resources,
                                       error)) {
        return false;
    }

    // Compatibility scan for wallets created before the per-outpoint index.
    // It also provides a fail-closed cross-check if an index entry was lost or
    // corrupted. Only live snapshots can conflict; expired authority may be
    // replaced but remains available as historical evidence.
    std::vector<ValidatedCapacitySnapshot> persisted_snapshots;
    if (!batch.ListPaymasterCapacitySnapshots(persisted_snapshots)) {
        error = "PAYMASTER_CAPACITY_SNAPSHOT_DATABASE_READ";
        return false;
    }
    for (const ValidatedCapacitySnapshot& existing : persisted_snapshots) {
        if (existing.snapshot_id == snapshot.snapshot_id ||
            existing.provider_id != snapshot.provider_id ||
            existing.expires_at <= now) {
            continue;
        }
        PaymasterCapacityProof existing_proof;
        if (!DecodeCanonicalCapacityProof(existing.capacity_proof,
                                          existing_proof)) {
            error = "PAYMASTER_CAPACITY_SNAPSHOT_ENCODING";
            return false;
        }
        for (const CapacityResourceBinding& binding : plan.resources) {
            if (!CapacityProofContainsOutpoint(existing_proof,
                                               binding.outpoint)) {
                continue;
            }
            std::string evidence_error;
            if (RecordCapacityResourceEquivocationLocked(
                    batch, snapshot.provider_id,
                    identity_key, binding.outpoint,
                    existing.capacity_proof, snapshot.capacity_proof, now,
                    evidence_error)) {
                error = std::move(evidence_error);
                return false;
            }
            error = evidence_error.empty() ? "PAYMASTER_CAPACITY_RESOURCE_ALREADY_BOUND" : std::move(evidence_error);
            return false;
        }
    }

    plan.replace_resources.reserve(plan.resources.size());
    for (const CapacityResourceBinding& binding : plan.resources) {
        CapacityResourceBinding existing;
        const auto resource_status = batch.ReadPaymasterCapacityResourceWithStatus(
            binding.provider_id, binding.outpoint, existing);
        if (resource_status != DatabaseReadStatus::FOUND && resource_status != DatabaseReadStatus::NOT_FOUND) {
            error = "PAYMASTER_CAPACITY_RESOURCE_DATABASE_READ";
            return false;
        }
        if (resource_status == DatabaseReadStatus::NOT_FOUND) {
            plan.replace_resources.push_back(false);
            continue;
        }
        if (SameCapacityResourceBinding(existing, binding)) {
            plan.replace_resources.push_back(true);
            continue;
        }
        if (existing.expires_at > now) {
            ValidatedCapacitySnapshot existing_snapshot;
            std::string evidence_error;
            if (batch.ReadPaymasterCapacitySnapshot(existing.snapshot_id,
                                                    existing_snapshot) &&
                RecordCapacityResourceEquivocationLocked(
                    batch, snapshot.provider_id,
                    identity_key, binding.outpoint,
                    existing_snapshot.capacity_proof,
                    snapshot.capacity_proof, now, evidence_error)) {
                error = std::move(evidence_error);
                return false;
            }
            error = evidence_error.empty() ? "PAYMASTER_CAPACITY_RESOURCE_ALREADY_BOUND" : std::move(evidence_error);
            return false;
        }
        plan.replace_resources.push_back(true);
    }

    uint256 bound_snapshot_id;
    if (batch.ReadPaymasterCapacitySlot(snapshot.resource_commitment,
                                        bound_snapshot_id) &&
        bound_snapshot_id != snapshot.snapshot_id) {
        ValidatedCapacitySnapshot existing;
        if (!batch.ReadPaymasterCapacitySnapshot(bound_snapshot_id, existing)) {
            error = "PAYMASTER_CAPACITY_RESOURCE_ALREADY_BOUND";
            return false;
        }
        // A live aggregate collision necessarily overlaps every resource and
        // has already been rejected above. Reaching here is therefore only a
        // safe expired replacement.
        if (existing.expires_at > now) {
            error = "PAYMASTER_CAPACITY_RESOURCE_ALREADY_BOUND";
            return false;
        }
        plan.replace_slot = true;
    }

    return true;
}

bool BeginCapacitySnapshotMutation(WalletBatch& batch,
    const ValidatedCapacitySnapshot& snapshot, const CapacitySnapshotMutation& plan, std::string& error)
{
    if (plan.resources.size() != plan.replace_resources.size()) {
        error = "PAYMASTER_INVALID_CAPACITY_MUTATION";
        return false;
    }
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterCapacitySnapshot(snapshot, false) ||
        !batch.WritePaymasterCapacitySlot(snapshot.resource_commitment, snapshot.snapshot_id, plan.replace_slot)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    for (size_t index = 0; index < plan.resources.size(); ++index) {
        if (!batch.WritePaymasterCapacityResource(plan.resources[index], plan.replace_resources[index]))
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    }
    return true;
}

bool BuildCapacityResourceBindings(
    const ValidatedCapacitySnapshot& snapshot,
    const PaymasterCapacityProof& proof,
    std::vector<CapacityResourceBinding>& bindings,
    std::string& error)
{
    bindings.clear();
    const uint256 proof_hash{Hash(snapshot.capacity_proof)};
    std::set<COutPoint> unique;
    for (const PaymasterLiquiditySlot& slot : proof.liquidity_slots) {
        if (slot.carrier) {
            const VerifiedDDCarrier& carrier = slot.carrier->carrier;
            const CTransaction creating_tx{carrier.creating_tx};
            if (!unique.insert(carrier.outpoint).second ||
                creating_tx.GetHash() != carrier.outpoint.hash ||
                carrier.value.value <= 0) {
                error = "PAYMASTER_INVALID_CAPACITY_RESOURCE_BINDING";
                return false;
            }
            CapacityResourceBinding binding;
            binding.provider_id = snapshot.provider_id;
            binding.outpoint = carrier.outpoint;
            binding.snapshot_id = snapshot.snapshot_id;
            binding.resource_commitment = snapshot.resource_commitment;
            binding.session_id = snapshot.session_id;
            binding.attempt_id = snapshot.attempt_id;
            binding.proof_hash = proof_hash;
            binding.carrier = true;
            binding.creating_txid = creating_tx.GetHash();
            binding.value = carrier.value.value;
            binding.expires_at = snapshot.expires_at;
            bindings.push_back(std::move(binding));
        }
        for (const CapacityDGBInput& input : slot.dgb_inputs) {
            const CTransaction creating_tx{input.input.creating_tx};
            if (!unique.insert(input.input.outpoint).second ||
                creating_tx.GetHash() != input.input.outpoint.hash ||
                input.input.value.value <= 0) {
                error = "PAYMASTER_INVALID_CAPACITY_RESOURCE_BINDING";
                return false;
            }
            CapacityResourceBinding binding;
            binding.provider_id = snapshot.provider_id;
            binding.outpoint = input.input.outpoint;
            binding.snapshot_id = snapshot.snapshot_id;
            binding.resource_commitment = snapshot.resource_commitment;
            binding.session_id = snapshot.session_id;
            binding.attempt_id = snapshot.attempt_id;
            binding.proof_hash = proof_hash;
            binding.creating_txid = creating_tx.GetHash();
            binding.value = input.input.value.value;
            binding.expires_at = snapshot.expires_at;
            bindings.push_back(std::move(binding));
        }
    }
    if (bindings.empty()) {
        error = "PAYMASTER_INVALID_CAPACITY_RESOURCE_BINDING";
        return false;
    }
    error.clear();
    return true;
}

bool DecodeCanonicalQuoteRequest(const std::vector<unsigned char>& bytes,
                                 PaymasterQuoteRequest& request)
{
    if (bytes.empty() || bytes.size() > MAX_EQUIVOCATION_ARTIFACT_BYTES) {
        return false;
    }
    try {
        CDataStream stream{bytes, SER_NETWORK, ::PROTOCOL_VERSION};
        stream >> request;
        if (!stream.empty()) return false;
        CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
        canonical << request;
        const auto canonical_bytes = MakeUCharSpan(canonical);
        return std::equal(canonical_bytes.begin(), canonical_bytes.end(),
                          bytes.begin(), bytes.end());
    } catch (const std::ios_base::failure&) {
        return false;
    }
}

bool DecodeCanonicalQuoteResponse(const std::vector<unsigned char>& bytes,
                                  PaymasterQuoteResponse& response)
{
    if (bytes.empty() || bytes.size() > MAX_EQUIVOCATION_ARTIFACT_BYTES) return false;
    try {
        CDataStream stream{bytes, SER_NETWORK, ::PROTOCOL_VERSION};
        stream >> response;
        if (!stream.empty()) return false;
        CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
        canonical << response;
        const auto canonical_bytes = MakeUCharSpan(canonical);
        return std::equal(canonical_bytes.begin(), canonical_bytes.end(),
                          bytes.begin(), bytes.end());
    } catch (const std::ios_base::failure&) {
        return false;
    }
}

bool ValidatePersistedCapacityRequestAuthority(
    const PaymentSession& session,
    const ProviderAttempt& attempt,
    PaymasterCapacityRequest& request,
    std::string& error)
{
    std::string validation_error;
    if (session.provider_side ||
        !DecodeCanonicalCapacityRequest(attempt.capacity_request, request) ||
        request.genesis_hash.IsNull() ||
        !ValidateCapacityRequestEnvelope(
            request, request.genesis_hash, request.created_at,
            validation_error) ||
        attempt.session_id != session.session_id ||
        request.provider_id != attempt.provider_id ||
        request.request_id != session.request_id ||
        request.session_id != session.session_id ||
        request.client_nonce != attempt.client_nonce ||
        !attempt.provider_identity_key.IsFullyValid() ||
        GetPaymasterId(attempt.provider_identity_key) !=
            attempt.provider_id) {
        error = "PAYMASTER_PERSISTED_CAPACITY_REQUEST_CORRUPT";
        return false;
    }
    error.clear();
    return true;
}

bool ValidatePersistedRecoveryCapacityRequestAuthority(
    const AlternativeRecoveryRecord& recovery,
    std::string& error)
{
    std::string validation_error;
    const PaymasterCapacityRequest& request = recovery.capacity_request;
    if (recovery.provider_side || request.genesis_hash.IsNull() ||
        !ValidateCapacityRequestEnvelope(
            request, request.genesis_hash, request.created_at,
            validation_error) ||
        request.provider_id != recovery.recovery_provider_id ||
        request.request_id != recovery.request_id ||
        request.session_id != recovery.session_id ||
        request.client_nonce != recovery.client_nonce ||
        !recovery.recovery_provider_identity_key.IsFullyValid() ||
        GetPaymasterId(recovery.recovery_provider_identity_key) !=
            recovery.recovery_provider_id) {
        error =
            "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_REQUEST_CORRUPT";
        return false;
    }
    error.clear();
    return true;
}

bool ValidatePersistedQuoteRequestAuthority(
    const PaymentSession& session,
    const ProviderAttempt& attempt,
    PaymasterQuoteRequest& request,
    std::string& error)
{
    std::string validation_error;
    if (session.provider_side ||
        !DecodeCanonicalQuoteRequest(attempt.quote_request, request) ||
        request.intent.genesis_hash.IsNull() ||
        !ValidateRedactedQuoteRequestEnvelope(
            request, request.intent.genesis_hash, attempt.created_at,
            validation_error) ||
        attempt.session_id != session.session_id ||
        request.intent.request_id != session.request_id ||
        request.intent.session_id != session.session_id ||
        request.intent.provider_id != attempt.provider_id ||
        request.intent.client_nonce != attempt.client_nonce ||
        GetPaymentIntentHash(request.intent) != attempt.intent_hash ||
        !attempt.provider_identity_key.IsFullyValid() ||
        GetPaymasterId(attempt.provider_identity_key) !=
            attempt.provider_id) {
        error = "PAYMASTER_PERSISTED_QUOTE_REQUEST_CORRUPT";
        return false;
    }
    error.clear();
    return true;
}

bool ValidatePersistedQuoteClaimCandidate(
    const PaymentSession& session,
    const ProviderAttempt& attempt,
    const PaymasterQuoteRequest& authoritative_request,
    std::string& error)
{
    PaymasterQuoteResponse response;
    std::string validation_error;
    if (attempt.quote_response_claim_candidate.empty() ||
        !DecodeCanonicalQuoteResponse(
            attempt.quote_response_claim_candidate, response) ||
        response.request_id != session.request_id ||
        response.session_id != session.session_id ||
        response.quote.provider_id != attempt.provider_id ||
        response.quote.intent_hash != attempt.intent_hash ||
        response.quote.offer_id != authoritative_request.intent.offer_id ||
        response.quote.policy_hash !=
            authoritative_request.intent.policy_hash ||
        response.quote.funding_model !=
            authoritative_request.intent.funding_model ||
        response.quote.sponsorship_scope !=
            authoritative_request.intent.sponsorship_scope ||
        !ValidateQuoteResponseEnvelope(
            response, authoritative_request.intent.genesis_hash,
            response.quote.created_at, validation_error) ||
        !attempt.provider_identity_key.IsFullyValid() ||
        GetPaymasterId(attempt.provider_identity_key) !=
            attempt.provider_id ||
        !attempt.provider_identity_key.VerifySchnorr(
            GetPaymasterQuoteSignatureHash(response.quote),
            response.quote.identity_signature)) {
        error = "PAYMASTER_PERSISTED_QUOTE_CLAIM_CANDIDATE_CORRUPT";
        return false;
    }
    error.clear();
    return true;
}

uint256 GetQuoteSemanticKey(const ProviderAttempt& attempt)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Quote Semantic Binding v1");
    hasher << attempt.provider_id << attempt.session_id << attempt.client_nonce
           << attempt.intent_hash;
    return hasher.GetSHA256();
}

bool RecordQuoteEquivocationPairLocked(
    WalletBatch& batch,
    const PaymentSession& session,
    const ProviderAttempt& attempt,
    const std::vector<unsigned char>& first_signed_quote,
    const std::vector<unsigned char>& second_signed_quote,
    int64_t now,
    std::string& error)
{
    PaymasterQuoteRequest authoritative_request;
    if (!ValidatePersistedQuoteRequestAuthority(
            session, attempt, authoritative_request, error)) {
        return false;
    }
    if (attempt.provider_id.IsNull() || attempt.intent_hash.IsNull() ||
        first_signed_quote.empty() || second_signed_quote.empty() ||
        first_signed_quote == second_signed_quote || now <= 0) {
        return false;
    }
    PaymasterQuoteResponse first;
    PaymasterQuoteResponse second;
    std::string first_error;
    std::string second_error;
    if (!DecodeCanonicalQuoteResponse(first_signed_quote, first) ||
        !DecodeCanonicalQuoteResponse(second_signed_quote, second) ||
        first.quote.created_at <= 0 || second.quote.created_at <= 0 ||
        !ValidateQuoteResponseEnvelope(
            first, authoritative_request.intent.genesis_hash,
            first.quote.created_at, first_error) ||
        !ValidateQuoteResponseEnvelope(
            second, authoritative_request.intent.genesis_hash,
            second.quote.created_at, second_error) ||
        std::max(first.quote.created_at, second.quote.created_at) >=
            std::min(first.quote.expires_at, second.quote.expires_at) ||
        first.request_id != session.request_id || second.request_id != session.request_id ||
        first.session_id != session.session_id || second.session_id != session.session_id ||
        first.quote.provider_id != attempt.provider_id ||
        second.quote.provider_id != attempt.provider_id ||
        first.quote.intent_hash != attempt.intent_hash ||
        second.quote.intent_hash != attempt.intent_hash ||
        GetPaymasterQuoteSignatureHash(first.quote) ==
            GetPaymasterQuoteSignatureHash(second.quote) ||
        !attempt.provider_identity_key.VerifySchnorr(
            GetPaymasterQuoteSignatureHash(first.quote), first.quote.identity_signature) ||
        !attempt.provider_identity_key.VerifySchnorr(
            GetPaymasterQuoteSignatureHash(second.quote), second.quote.identity_signature)) {
        return false;
    }
    if (!PersistEquivocation(batch, EquivocationKind::QUOTE, attempt.provider_id,
                             GetQuoteSemanticKey(attempt), first_signed_quote,
                             second_signed_quote, now, error)) {
        return false;
    }
    error = "PAYMASTER_QUOTE_EQUIVOCATION";
    return true;
}

bool RecordQuoteEquivocationLocked(WalletBatch& batch,
                                   const PaymentSession& session,
                                   const ProviderAttempt& attempt,
                                   const std::vector<unsigned char>& conflicting_signed_quote,
                                   int64_t now,
                                   std::string& error)
{
    if (attempt.signed_quote.empty()) return false;
    return RecordQuoteEquivocationPairLocked(
        batch, session, attempt, attempt.signed_quote,
        conflicting_signed_quote, now, error);
}

bool IsFinalResultStatus(PaymasterResultStatus status)
{
    return status == PaymasterResultStatus::FINAL_COMMITTED ||
           status == PaymasterResultStatus::BROADCAST_ATTEMPTED;
}

bool IsNegativeTerminalResultStatus(PaymasterResultStatus status)
{
    return status == PaymasterResultStatus::SLOT_UNAVAILABLE ||
           status == PaymasterResultStatus::REJECTED;
}

int ResultProgressRank(PaymasterResultStatus status)
{
    switch (status) {
    case PaymasterResultStatus::NO_FINAL_COMMIT: return 0;
    case PaymasterResultStatus::USER_PSBT_ACCEPTED: return 1;
    case PaymasterResultStatus::FINAL_COMMITTED: return 2;
    case PaymasterResultStatus::BROADCAST_ATTEMPTED: return 3;
    case PaymasterResultStatus::SLOT_UNAVAILABLE:
    case PaymasterResultStatus::REJECTED: return -1;
    }
    return -1;
}

std::vector<unsigned char> SerializeResultTransaction(const CMutableTransaction& transaction)
{
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << transaction;
    const auto bytes = MakeUCharSpan(stream);
    return {bytes.begin(), bytes.end()};
}

bool SameFinalResultArtifacts(const PaymasterResult& lhs, const PaymasterResult& rhs)
{
    if (lhs.txid != rhs.txid || lhs.raw_transaction_hash != rhs.raw_transaction_hash ||
        lhs.final_transaction.has_value() != rhs.final_transaction.has_value()) {
        return false;
    }
    return !lhs.final_transaction ||
           SerializeResultTransaction(*lhs.final_transaction) ==
               SerializeResultTransaction(*rhs.final_transaction);
}

bool SameResult(const PaymasterResult& lhs, const PaymasterResult& rhs)
{
    return lhs.result_sequence == rhs.result_sequence &&
           GetPaymasterResultSignatureHash(lhs) == GetPaymasterResultSignatureHash(rhs) &&
           lhs.identity_signature == rhs.identity_signature;
}

bool ValidateResultProgression(const PaymasterResult& previous,
                               const PaymasterResult& next,
                               bool allow_negative_to_final,
                               std::string& error)
{
    if (next.result_sequence <= previous.result_sequence) {
        error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
        return false;
    }
    if (IsNegativeTerminalResultStatus(previous.status) &&
        !(allow_negative_to_final && IsFinalResultStatus(next.status))) {
        error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
        return false;
    }
    if (IsFinalResultStatus(previous.status)) {
        if (!IsFinalResultStatus(next.status) ||
            (previous.status == PaymasterResultStatus::BROADCAST_ATTEMPTED &&
             next.status != PaymasterResultStatus::BROADCAST_ATTEMPTED)) {
            error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
            return false;
        }
        if (!SameFinalResultArtifacts(previous, next)) {
            error = "PAYMASTER_FINAL_TX_CONFLICT";
            return false;
        }
        return true;
    }
    const int previous_rank = ResultProgressRank(previous.status);
    const int next_rank = ResultProgressRank(next.status);
    if (next_rank >= 0 && next_rank < previous_rank) {
        error = "PAYMASTER_RESULT_SEQUENCE_REGRESSION";
        return false;
    }
    return true;
}

bool ToInputRole(ReservationRole role, InputRole& result)
{
    switch (role) {
    case ReservationRole::USER_DD: result = InputRole::USER_DD; return true;
    case ReservationRole::USER_DGB: result = InputRole::USER_DGB; return true;
    case ReservationRole::PROVIDER_CARRIER: result = InputRole::PROVIDER_CARRIER; return true;
    case ReservationRole::PROVIDER_DGB: result = InputRole::PROVIDER_DGB; return true;
    }
    return false;
}

bool ValidateQuotedTemplate(const ProviderAttempt& attempt, std::string& error)
{
    CMutableTransaction transaction;
    try {
        SpanReader stream{::PROTOCOL_VERSION, attempt.unsigned_transaction};
        stream >> transaction;
        if (!stream.empty()) {
            error = "PAYMASTER_TEMPLATE_TRANSACTION_ENCODING";
            return false;
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_TEMPLATE_TRANSACTION_ENCODING";
        return false;
    }
    if (transaction.vin.empty() || transaction.vin.size() != attempt.input_roles.size() ||
        CTransaction{transaction}.GetHash() != attempt.unsigned_txid) {
        error = "PAYMASTER_TEMPLATE_COMMITMENT_MISMATCH";
        return false;
    }

    PartiallySignedTransaction psbt;
    std::string decode_error;
    if (!DecodeRawPSBT(psbt, MakeByteSpan(attempt.unsigned_psbt), decode_error)) {
        error = "PAYMASTER_TEMPLATE_PSBT_ENCODING";
        return false;
    }
    CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
    canonical << psbt;
    const auto canonical_bytes = MakeUCharSpan(canonical);
    if (!std::equal(canonical_bytes.begin(), canonical_bytes.end(),
                    attempt.unsigned_psbt.begin(), attempt.unsigned_psbt.end()) ||
        !psbt.tx || CTransaction{*psbt.tx}.GetHash() != attempt.unsigned_txid) {
        error = "PAYMASTER_TEMPLATE_PSBT_NONCANONICAL";
        return false;
    }

    CollaborativePSBTTemplate trusted;
    trusted.psbt = psbt;
    trusted.input_roles.reserve(attempt.input_roles.size());
    bool has_user{false};
    bool has_provider{false};
    for (const ReservationRole role : attempt.input_roles) {
        InputRole input_role;
        if (!ToInputRole(role, input_role)) {
            error = "PAYMASTER_TEMPLATE_INPUT_ROLE";
            return false;
        }
        trusted.input_roles.push_back(input_role);
        has_user |= IsInputOwnedBy(input_role, SigningParty::USER);
        has_provider |= IsInputOwnedBy(input_role, SigningParty::PROVIDER);
    }
    if (!has_user || !has_provider ||
        !ValidateCollaborativePSBT(psbt, trusted, CollaborativeSignatureStage::UNSIGNED, error)) {
        if (error.empty()) error = "PAYMASTER_TEMPLATE_INPUT_ROLE";
        return false;
    }
    return true;
}

bool LoadAttemptAuthorizationArtifacts(const ProviderAttempt& attempt,
                                       PaymasterQuoteRequest& request,
                                       PaymasterQuoteResponse& response,
                                       CollaborativePSBTTemplate& trusted,
                                       std::string& error)
{
    return DecodePaymasterAuthorizationArtifacts(attempt, request, response, trusted, error);
}

bool ValidateAttemptAuthorizationManifest(const ProviderAttempt& attempt,
                                          bool provider_side,
                                          std::string& error)
{
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse response;
    CollaborativePSBTTemplate trusted;
    if (!LoadAttemptAuthorizationArtifacts(attempt, request, response, trusted, error)) {
        return false;
    }
    if (provider_side) {
        return ValidateProviderAuthorizationManifest(
            attempt.provider_manifest, request.intent, response.quote,
            trusted, error);
    }
    return ValidateClientAuthorizationManifest(
        attempt.client_manifest, request.intent, response.quote,
        attempt.capacity_snapshot, trusted, error);
}

bool IsBIP86Script(const CScript& script)
{
    int version{-1};
    std::vector<unsigned char> program;
    return script.IsWitnessProgram(version, program) && version == 1 && program.size() == 32 &&
           XOnlyPubKey{program}.IsFullyValid();
}

bool DecodeUnsignedIntent(const std::vector<unsigned char>& bytes,
                          PaymentIntent& intent,
                          int64_t now,
                          std::string& error)
{
    if (bytes.empty() || bytes.size() > MAX_DIRECT_MESSAGE_BYTES) {
        error = "PAYMASTER_INTENT_ENCODING";
        return false;
    }
    try {
        SpanReader stream{::PROTOCOL_VERSION, bytes};
        stream >> intent;
        if (!stream.empty()) {
            error = "PAYMASTER_INTENT_ENCODING";
            return false;
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_INTENT_ENCODING";
        return false;
    }
    CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
    canonical << intent;
    const auto canonical_bytes = MakeUCharSpan(canonical);
    if (!std::equal(canonical_bytes.begin(), canonical_bytes.end(), bytes.begin(), bytes.end())) {
        error = "PAYMASTER_INTENT_NONCANONICAL";
        return false;
    }
    if (intent.version != PaymentIntent::CURRENT_VERSION || intent.genesis_hash.IsNull() ||
        intent.provider_id.IsNull() || !IsCanonicalRequestId(intent.request_id) ||
        intent.session_id.IsNull() || intent.client_nonce.IsNull() || intent.offer_id.IsNull() ||
        intent.policy_hash.IsNull() || intent.canonical_request_hash.IsNull() ||
        (intent.requested_fee_mode != FeeMode::PAYMASTER &&
         intent.requested_fee_mode != FeeMode::AUTO) ||
        (intent.privacy_profile != PrivacyProfile::STANDARD &&
         intent.privacy_profile != PrivacyProfile::HIGH) ||
        (intent.selection_mode != SelectionMode::LOWEST_TOTAL_COST &&
         intent.selection_mode != SelectionMode::PRIVACY_WEIGHTED) ||
        intent.user_dd_inputs.empty() ||
        intent.user_dd_inputs.size() > MAX_PAYMENT_INTENT_INPUTS ||
        !intent.user_input_proofs.empty() || !IsBIP86Script(intent.recipient_script) ||
        (!intent.user_dd_change_script.empty() && !IsBIP86Script(intent.user_dd_change_script)) ||
        intent.recipient_amount.value < 100 || intent.recipient_amount.value > MAX_DD_OUTPUT_CENTS ||
        intent.expires_at <= now ||
        TimeDeltaExceeds(intent.expires_at, now, MAX_DIRECT_MESSAGE_TTL_SECONDS)) {
        error = "PAYMASTER_INVALID_INTENT_DRAFT";
        return false;
    }
    std::string binding_error;
    if (!ValidateSponsorshipBinding(intent.funding_model, intent.sponsorship_scope,
                                    /*fee_rate_bps=*/0, DDCents{0},
                                    intent.sponsorship_authorization_hash, binding_error)) {
        error = binding_error;
        return false;
    }
    std::set<COutPoint> unique_inputs;
    for (const COutPoint& input : intent.user_dd_inputs) {
        if (input.IsNull() || !unique_inputs.insert(input).second) {
            error = "PAYMASTER_INVALID_INTENT_INPUTS";
            return false;
        }
    }
    return true;
}

} // namespace paymaster_store::internal

bool ValidateProviderAlternativeRecoveryBudgetAuthorization(
    const AlternativeRecoveryRecord& recovery,
    const ProviderSafetyPolicy* policy,
    const ProviderBudgetLedger& ledger,
    BudgetReservationState expected_state,
    bool allow_historical_policy,
    std::string& error)
{
    return paymaster_store::internal::ValidateProviderAlternativeRecoveryBudgetAuthorizationImpl(
        recovery, policy, ledger, expected_state, allow_historical_policy,
        error);
}

} // namespace wallet
