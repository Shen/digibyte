// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Capacity proofs, capacity resources and quote authority of the durable
 * Paymaster store: canonical decoding, admission and pool bindings, recorded
 * equivocation pairs, and the persisted quote and intent checks a commit
 * relies on. Split from paymasterstore.cpp without behavior change.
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

namespace paymaster_store::internal {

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

bool ReadBoundProviderCapacity(WalletBatch& batch, const ProviderIdentityRecord& identity,
                               const uint256& expected_genesis, const uint256& request_hash,
                               const std::vector<unsigned char>& encoded, PaymasterCapacityRequest& request,
                               PaymasterCapacityProof& proof, std::string& error)
{
    if (!DecodeCanonicalCapacityProof(encoded, proof)) {
        error = "PAYMASTER_CAPACITY_RESPONSE_ENCODING";
        return false;
    }
    request = GetPersistedCapacityRequest(proof);
    const auto order{SigningOrderForDirectVersion(request.version)};
    if (!DirectVersionMatchesSigningOrder(request.version, order)) {
        error = PersistedVersionError("PaymasterCapacityProof", request.version,
                                      DigiDollar::Paymaster::PROTOCOL_VERSION, "PAYMASTER_INVALID_PERSISTED_CAPACITY_PROOF");
        return false;
    }
    std::string validation_error;
    if (request_hash != Hash(CanonicalBytes(request)) ||
        request.genesis_hash != expected_genesis ||
        proof.provider_id != identity.provider_id || proof.created_at <= 0 ||
        !ValidateCapacityRequestEnvelope(request, expected_genesis, proof.created_at, order,
                                         validation_error) ||
        !ValidateCapacityProofEnvelope(proof, request, proof.created_at, order, validation_error) ||
        !identity.identity_key.IsFullyValid() ||
        GetPaymasterId(identity.identity_key) != identity.provider_id ||
        !identity.identity_key.VerifySchnorr(
            GetCapacityProofSignatureHash(proof), proof.identity_signature)) {
        error = validation_error.empty() ? "PAYMASTER_CAPACITY_RESPONSE_BINDING_MISMATCH" : std::move(validation_error);
        return false;
    }
    uint256 proof_nonce_hash, proof_session_hash;
    if (batch.ReadPaymasterCapacityNonceWithStatus(proof.client_nonce, proof_nonce_hash) != DatabaseReadStatus::FOUND ||
        batch.ReadPaymasterCapacitySessionWithStatus(GetPersistedCapacitySessionKey(proof), proof_session_hash) != DatabaseReadStatus::FOUND ||
        proof_nonce_hash != request_hash || proof_session_hash != request_hash) {
        error = "PAYMASTER_CAPACITY_RESPONSE_INDEX_MISMATCH";
        return false;
    }
    return true;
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

    if (!ReadBoundProviderCapacity(batch, identity, expected_genesis, request_hash, encoded, request, proof, error)) {
        return ProviderCapacityProofStatus::READ_ERROR;
    }
    if ((nonce_status == DatabaseReadStatus::FOUND && proof.client_nonce != client_nonce) ||
        (nonce_status == DatabaseReadStatus::NOT_FOUND &&
         (proof.request_id != request_id || proof.session_id != session_id))) {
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
    const auto order{SigningOrderForDirectVersion(request.version)};
    if (!ValidateCapacityRequestEnvelope(request, expected_genesis, now, order, error) ||
        !ValidateCapacityProofEnvelope(proof, request, now, order, error)) {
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
                                         SigningOrderForDirectVersion(request.version),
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
                                         SigningOrderForDirectVersion(proof.version),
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
            attempt.SigningOrder(), validation_error) ||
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
        !IsAlternativeRecoveryCapacitySession(request.session_id, recovery.session_id, recovery.recovery_id) ||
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
            attempt.SigningOrder(), validation_error) ||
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
            response.quote.created_at, attempt.SigningOrder(), validation_error) ||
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
            first.quote.created_at, attempt.SigningOrder(), first_error) ||
        !ValidateQuoteResponseEnvelope(
            second, authoritative_request.intent.genesis_hash,
            second.quote.created_at, attempt.SigningOrder(), second_error) ||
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
                          CollaborativeSigningOrder order,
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
    if (!PaymentIntentMatchesSigningOrder(intent, order) || intent.genesis_hash.IsNull() ||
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
        !intent.user_input_proofs.empty() || (!intent.IsSponsoredBatch() && !IsBIP86Script(intent.recipient_script)) ||
        (!intent.user_dd_change_script.empty() && !IsBIP86Script(intent.user_dd_change_script)) ||
        intent.recipient_amount.value < 100 || intent.recipient_amount.value > MAX_DD_OUTPUT_CENTS ||
        intent.expires_at <= now ||
        TimeDeltaExceeds(intent.expires_at, now, MAX_DIRECT_MESSAGE_TTL_SECONDS)) {
        error = "PAYMASTER_INVALID_INTENT_DRAFT";
        return false;
    }
    if (intent.IsSponsoredBatch() && !ValidateIntentRecipients(intent, error)) return false;
    std::string binding_error;
    if (!ValidateSponsorshipBinding(intent.funding_model, intent.sponsorship_scope,
                                    /*fee_rate_bps=*/0, DDCents{0},
                                    intent.sponsorship_authorization_hash, binding_error,
                                    intent.UsesMerchantVoucher())) {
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
} // namespace wallet
