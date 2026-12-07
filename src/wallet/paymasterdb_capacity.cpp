// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file

 * Paymaster record codecs for capacity snapshots, slots, resources,
 * responses, nonces, sessions and releases, templates, unsigned transactions,
 * session ids, input reservations and idempotency tombstones.

 * Split from paymasterdb.cpp without behavior change.
 */

#include <wallet/walletdb.h>
#include <wallet/paymasterdb_internal.h>
#include <wallet/paymastercheckpoint.h>
#include <wallet/paymasterfinancecache.h>
#include <wallet/wallet.h>
#include <paymaster/finance.h>

#include <chainparams.h>
#include <crypto/common.h>
#include <hash.h>
#include <util/strencodings.h>

#include <algorithm>
#include <array>
#include <ios>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace wallet {

bool WalletBatch::WritePaymasterCapacitySnapshot(
    const DigiDollar::Paymaster::ValidatedCapacitySnapshot& snapshot,
    bool overwrite)
{
    if (snapshot.version != DigiDollar::Paymaster::ValidatedCapacitySnapshot::CURRENT_VERSION ||
        snapshot.snapshot_id.IsNull() || snapshot.resource_commitment.IsNull() ||
        snapshot.session_id.IsNull() || snapshot.attempt_id.IsNull()) {
        return false;
    }
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY, snapshot.snapshot_id),
                   snapshot, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterCapacitySnapshotWithStatus(
    const uint256& snapshot_id,
    DigiDollar::Paymaster::ValidatedCapacitySnapshot& snapshot)
{
    using DigiDollar::Paymaster::ValidatedCapacitySnapshot;
    if (snapshot_id.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        std::make_pair(DBKeys::PAYMASTER_CAPACITY, snapshot_id), snapshot);
    if (status != DatabaseReadStatus::FOUND) return status;
    return snapshot.snapshot_id == snapshot_id &&
                   !snapshot.resource_commitment.IsNull() &&
                   !snapshot.session_id.IsNull() && !snapshot.attempt_id.IsNull()
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterCapacitySnapshot(
    const uint256& snapshot_id,
    DigiDollar::Paymaster::ValidatedCapacitySnapshot& snapshot)
{
    return ReadPaymasterCapacitySnapshotWithStatus(snapshot_id, snapshot) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::ListPaymasterCapacitySnapshots(
    std::vector<DigiDollar::Paymaster::ValidatedCapacitySnapshot>& snapshots)
{
    using DigiDollar::Paymaster::ValidatedCapacitySnapshot;
    snapshots.clear();
    DataStream prefix;
    prefix << DBKeys::PAYMASTER_CAPACITY;
    std::unique_ptr<DatabaseCursor> cursor = m_batch->GetNewPrefixCursor(prefix);
    if (!cursor) return false;
    while (true) {
        DataStream key;
        DataStream value;
        const DatabaseCursor::Status status = cursor->Next(key, value);
        if (status == DatabaseCursor::Status::DONE) break;
        if (status == DatabaseCursor::Status::FAIL) return false;
        try {
            std::string type;
            uint256 snapshot_id;
            ValidatedCapacitySnapshot snapshot;
            key >> type >> snapshot_id;
            value >> snapshot;
            if (type != DBKeys::PAYMASTER_CAPACITY || snapshot_id.IsNull() ||
                snapshot.snapshot_id != snapshot_id ||
                snapshot.version != ValidatedCapacitySnapshot::CURRENT_VERSION ||
                snapshot.resource_commitment.IsNull() ||
                snapshot.provider_id.IsNull() || snapshot.session_id.IsNull() ||
                snapshot.attempt_id.IsNull()) {
                return false;
            }
            snapshots.push_back(std::move(snapshot));
        } catch (const std::ios_base::failure&) {
            return false;
        }
    }
    return true;
}

bool WalletBatch::ErasePaymasterCapacitySnapshot(const uint256& snapshot_id)
{
    return !snapshot_id.IsNull() &&
           ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY, snapshot_id));
}

bool WalletBatch::WritePaymasterCapacitySlot(const uint256& resource_commitment,
                                             const uint256& snapshot_id,
                                             bool overwrite)
{
    return !resource_commitment.IsNull() && !snapshot_id.IsNull() &&
           WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_SLOT, resource_commitment),
                   snapshot_id, overwrite);
}

bool WalletBatch::ReadPaymasterCapacitySlot(const uint256& resource_commitment,
                                            uint256& snapshot_id)
{
    return !resource_commitment.IsNull() &&
           m_batch->Read(std::make_pair(DBKeys::PAYMASTER_CAPACITY_SLOT, resource_commitment),
                         snapshot_id) &&
           !snapshot_id.IsNull();
}

bool WalletBatch::ErasePaymasterCapacitySlot(
    const uint256& resource_commitment)
{
    return !resource_commitment.IsNull() &&
           ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_SLOT,
                                  resource_commitment));
}

bool WalletBatch::WritePaymasterCapacityResource(
    const DigiDollar::Paymaster::CapacityResourceBinding& binding,
    bool overwrite)
{
    using DigiDollar::Paymaster::CapacityResourceBinding;
    if (binding.version != CapacityResourceBinding::CURRENT_VERSION ||
        binding.provider_id.IsNull() || binding.outpoint.IsNull() ||
        binding.snapshot_id.IsNull() || binding.resource_commitment.IsNull() ||
        binding.session_id.IsNull() || binding.attempt_id.IsNull() ||
        binding.proof_hash.IsNull() || binding.creating_txid.IsNull() ||
        binding.value <= 0 || binding.expires_at <= 0) {
        return false;
    }
    return WritePaymasterIC(
        std::make_pair(DBKeys::PAYMASTER_CAPACITY_RESOURCE,
                       std::make_pair(binding.provider_id, binding.outpoint)),
        binding, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterCapacityResourceWithStatus(
    const DigiDollar::Paymaster::PaymasterId& provider_id,
    const COutPoint& outpoint,
    DigiDollar::Paymaster::CapacityResourceBinding& binding)
{
    using DigiDollar::Paymaster::CapacityResourceBinding;
    if (provider_id.IsNull() || outpoint.IsNull()) {
        return DatabaseReadStatus::READ_ERROR;
    }
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        std::make_pair(DBKeys::PAYMASTER_CAPACITY_RESOURCE,
                       std::make_pair(provider_id, outpoint)),
        binding);
    if (status != DatabaseReadStatus::FOUND) return status;
    return binding.provider_id == provider_id && binding.outpoint == outpoint &&
                   !binding.snapshot_id.IsNull() &&
                   !binding.resource_commitment.IsNull() &&
                   !binding.session_id.IsNull() && !binding.attempt_id.IsNull() &&
                   !binding.proof_hash.IsNull() &&
                   !binding.creating_txid.IsNull() && binding.value > 0 &&
                   binding.expires_at > 0
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterCapacityResource(
    const DigiDollar::Paymaster::PaymasterId& provider_id,
    const COutPoint& outpoint,
    DigiDollar::Paymaster::CapacityResourceBinding& binding)
{
    return ReadPaymasterCapacityResourceWithStatus(provider_id, outpoint,
                                                    binding) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::ErasePaymasterCapacityResource(
    const DigiDollar::Paymaster::PaymasterId& provider_id,
    const COutPoint& outpoint)
{
    return !provider_id.IsNull() && !outpoint.IsNull() &&
           ErasePaymasterIC(std::make_pair(
               DBKeys::PAYMASTER_CAPACITY_RESOURCE,
               std::make_pair(provider_id, outpoint)));
}

bool WalletBatch::WritePaymasterCapacityResponse(
    const uint256& request_hash,
    const std::vector<unsigned char>& response,
    bool overwrite)
{
    return !request_hash.IsNull() && !response.empty() &&
           WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_RESPONSE, request_hash),
                   response, overwrite);
}

bool WalletBatch::ReadPaymasterCapacityResponse(
    const uint256& request_hash,
    std::vector<unsigned char>& response)
{
    return ReadPaymasterCapacityResponseWithStatus(request_hash, response) == DatabaseReadStatus::FOUND;
}

DatabaseReadStatus WalletBatch::ReadPaymasterCapacityResponseWithStatus(
    const uint256& request_hash, std::vector<unsigned char>& response)
{
    response.clear();
    if (request_hash.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const auto status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_CAPACITY_RESPONSE, request_hash), response);
    if (status != DatabaseReadStatus::FOUND) return status;
    return !response.empty() ? DatabaseReadStatus::FOUND : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ListPaymasterCapacityResponses(
    std::vector<std::pair<uint256, std::vector<unsigned char>>>& responses)
{
    responses.clear();
    DataStream prefix;
    prefix << DBKeys::PAYMASTER_CAPACITY_RESPONSE;
    std::unique_ptr<DatabaseCursor> cursor = m_batch->GetNewPrefixCursor(prefix);
    if (!cursor) return false;
    while (true) {
        DataStream key;
        DataStream value;
        const DatabaseCursor::Status status = cursor->Next(key, value);
        if (status == DatabaseCursor::Status::DONE) break;
        if (status == DatabaseCursor::Status::FAIL) return false;
        try {
            std::string type;
            uint256 request_hash;
            std::vector<unsigned char> response;
            key >> type >> request_hash;
            value >> response;
            if (type != DBKeys::PAYMASTER_CAPACITY_RESPONSE ||
                request_hash.IsNull() || response.empty()) {
                return false;
            }
            responses.emplace_back(request_hash, std::move(response));
        } catch (const std::ios_base::failure&) {
            return false;
        }
    }
    return true;
}

bool WalletBatch::ListPaymasterCapacityResponsesPage(
    const uint256& after, size_t maximum_responses, size_t maximum_bytes,
    std::vector<std::pair<uint256, std::vector<unsigned char>>>& responses,
    uint256& next)
{
    using namespace DigiDollar::Paymaster;
    // Reserve room before each cursor read for a complete permitted row,
    // including its key and CompactSize prefix. Thus a successful page bounds
    // bytes actually scanned, not merely the returned payload lengths.
    constexpr size_t maximum_row_bytes{MAX_DIRECT_MESSAGE_BYTES + 128};
    responses.clear();
    next.SetNull();
    if (maximum_responses == 0 || maximum_responses > 64 ||
        maximum_bytes < maximum_row_bytes || maximum_bytes > 4 * maximum_row_bytes) return false;
    DataStream start;
    start << DBKeys::PAYMASTER_CAPACITY_RESPONSE;
    SerializeData end{start.begin(), start.end()};
    if (end.empty() || end.back() == std::byte{0xff}) return false;
    end.back() = std::byte{static_cast<unsigned char>(std::to_integer<unsigned char>(end.back()) + 1)};
    if (!after.IsNull()) start << after << uint8_t{0};
    auto cursor = m_batch->GetNewRangeCursor(start, end);
    if (!cursor) return false;
    size_t scanned_bytes{0};
    while (responses.size() < maximum_responses &&
           scanned_bytes <= maximum_bytes - maximum_row_bytes) {
        DataStream key, value;
        const auto status = cursor->Next(key, value);
        if (status == DatabaseCursor::Status::DONE) {
            next.SetNull();
            return true;
        }
        if (status != DatabaseCursor::Status::MORE ||
            key.size() > maximum_row_bytes || value.size() > maximum_row_bytes - key.size()) return false;
        scanned_bytes += key.size() + value.size();
        try {
            std::string type;
            uint256 request_hash;
            std::vector<unsigned char> response;
            key >> type >> request_hash;
            value >> response;
            if (!key.empty() || !value.empty() ||
                type != DBKeys::PAYMASTER_CAPACITY_RESPONSE || request_hash.IsNull() ||
                (!after.IsNull() && !(after < request_hash)) || response.empty() ||
                response.size() > MAX_DIRECT_MESSAGE_BYTES) return false;
            responses.emplace_back(request_hash, std::move(response));
            next = request_hash;
        } catch (const std::ios_base::failure&) {
            return false;
        }
    }
    return true;
}

bool WalletBatch::ErasePaymasterCapacityResponse(const uint256& request_hash)
{
    return !request_hash.IsNull() &&
           ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_RESPONSE,
                                  request_hash));
}

bool WalletBatch::WritePaymasterCapacityNonce(const uint256& client_nonce,
                                              const uint256& request_hash,
                                              bool overwrite)
{
    return !client_nonce.IsNull() && !request_hash.IsNull() &&
           WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_NONCE, client_nonce),
                   request_hash, overwrite);
}

bool WalletBatch::ReadPaymasterCapacityNonce(const uint256& client_nonce,
                                             uint256& request_hash)
{
    return ReadPaymasterCapacityNonceWithStatus(client_nonce, request_hash) == DatabaseReadStatus::FOUND;
}

DatabaseReadStatus WalletBatch::ReadPaymasterCapacityNonceWithStatus(
    const uint256& client_nonce, uint256& request_hash)
{
    request_hash.SetNull();
    if (client_nonce.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const auto status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_CAPACITY_NONCE, client_nonce), request_hash);
    if (status != DatabaseReadStatus::FOUND) return status;
    return !request_hash.IsNull() ? DatabaseReadStatus::FOUND : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ErasePaymasterCapacityNonce(const uint256& client_nonce)
{
    return !client_nonce.IsNull() &&
           ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_NONCE,
                                  client_nonce));
}

bool WalletBatch::WritePaymasterCapacitySession(const uint256& session_key,
                                                const uint256& request_hash,
                                                bool overwrite)
{
    return !session_key.IsNull() && !request_hash.IsNull() &&
           WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_SESSION, session_key),
                   request_hash, overwrite);
}

bool WalletBatch::ReadPaymasterCapacitySession(const uint256& session_key,
                                               uint256& request_hash)
{
    return ReadPaymasterCapacitySessionWithStatus(session_key, request_hash) == DatabaseReadStatus::FOUND;
}

DatabaseReadStatus WalletBatch::ReadPaymasterCapacitySessionWithStatus(
    const uint256& session_key, uint256& request_hash)
{
    request_hash.SetNull();
    if (session_key.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const auto status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_CAPACITY_SESSION, session_key), request_hash);
    if (status != DatabaseReadStatus::FOUND) return status;
    return !request_hash.IsNull() ? DatabaseReadStatus::FOUND : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ErasePaymasterCapacitySession(const uint256& session_key)
{
    return !session_key.IsNull() &&
           ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_SESSION,
                                  session_key));
}

bool WalletBatch::WritePaymasterCapacityRelease(
    const DigiDollar::Paymaster::ProviderCapacityReleaseRecord& release,
    bool overwrite)
{
    return release.version == DigiDollar::Paymaster::ProviderCapacityReleaseRecord::CURRENT_VERSION &&
           !release.request_hash.IsNull() && !release.client_nonce.IsNull() &&
           release.released_at > 0 &&
           WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_RELEASE,
                                  release.request_hash),
                   release, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterCapacityReleaseWithStatus(
    const uint256& request_hash,
    DigiDollar::Paymaster::ProviderCapacityReleaseRecord& release)
{
    if (request_hash.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        std::make_pair(DBKeys::PAYMASTER_CAPACITY_RELEASE, request_hash),
        release);
    if (status != DatabaseReadStatus::FOUND) return status;
    return release.request_hash == request_hash &&
                   !release.client_nonce.IsNull() && release.released_at > 0
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterCapacityRelease(
    const uint256& request_hash,
    DigiDollar::Paymaster::ProviderCapacityReleaseRecord& release)
{
    return ReadPaymasterCapacityReleaseWithStatus(request_hash, release) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::HasPaymasterCapacityRelease(const uint256& request_hash)
{
    return !request_hash.IsNull() &&
           m_batch->Exists(std::make_pair(DBKeys::PAYMASTER_CAPACITY_RELEASE,
                                          request_hash));
}

bool WalletBatch::ErasePaymasterCapacityRelease(const uint256& request_hash)
{
    return !request_hash.IsNull() &&
           ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_CAPACITY_RELEASE,
                                  request_hash));
}

bool WalletBatch::WritePaymasterTemplate(const uint256& template_commitment,
                                         const uint256& attempt_id,
                                         bool overwrite)
{
    if (template_commitment.IsNull() || attempt_id.IsNull()) return false;
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_TEMPLATE, template_commitment), attempt_id, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterTemplateWithStatus(
    const uint256& template_commitment, uint256& attempt_id)
{
    attempt_id.SetNull();
    if (template_commitment.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_TEMPLATE, template_commitment),
        attempt_id);
    if (status != DatabaseReadStatus::FOUND) return status;
    return attempt_id.IsNull() ? DatabaseReadStatus::READ_ERROR
                               : DatabaseReadStatus::FOUND;
}

bool WalletBatch::ReadPaymasterTemplate(const uint256& template_commitment,
                                        uint256& attempt_id)
{
    return ReadPaymasterTemplateWithStatus(template_commitment, attempt_id) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::ErasePaymasterTemplate(const uint256& template_commitment)
{
    return ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_TEMPLATE, template_commitment));
}

bool WalletBatch::WritePaymasterUnsignedTx(const uint256& unsigned_txid,
                                           const uint256& attempt_id,
                                           bool overwrite)
{
    if (unsigned_txid.IsNull() || attempt_id.IsNull()) return false;
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_UNSIGNED_TX, unsigned_txid), attempt_id, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterUnsignedTxWithStatus(
    const uint256& unsigned_txid, uint256& attempt_id)
{
    attempt_id.SetNull();
    if (unsigned_txid.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_UNSIGNED_TX, unsigned_txid),
        attempt_id);
    if (status != DatabaseReadStatus::FOUND) return status;
    return attempt_id.IsNull() ? DatabaseReadStatus::READ_ERROR
                               : DatabaseReadStatus::FOUND;
}

bool WalletBatch::ReadPaymasterUnsignedTx(const uint256& unsigned_txid,
                                          uint256& attempt_id)
{
    return ReadPaymasterUnsignedTxWithStatus(unsigned_txid, attempt_id) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::ErasePaymasterUnsignedTx(const uint256& unsigned_txid)
{
    return ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_UNSIGNED_TX, unsigned_txid));
}

bool WalletBatch::WritePaymasterSessionId(const uint256& session_id, const std::string& request_id, bool overwrite)
{
    if (session_id.IsNull() || !DigiDollar::Paymaster::IsCanonicalRequestId(request_id)) return false;
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_SESSION_ID, session_id), request_id, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterSessionIdWithStatus(
    const uint256& session_id, std::string& request_id)
{
    request_id.clear();
    if (session_id.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_SESSION_ID, session_id), request_id);
    if (status != DatabaseReadStatus::FOUND) return status;
    return DigiDollar::Paymaster::IsCanonicalRequestId(request_id)
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterSessionId(const uint256& session_id,
                                         std::string& request_id)
{
    return ReadPaymasterSessionIdWithStatus(session_id, request_id) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::ErasePaymasterSessionId(const uint256& session_id)
{
    return ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_SESSION_ID, session_id));
}

bool WalletBatch::WritePaymasterReservation(const DigiDollar::Paymaster::InputReservation& reservation, bool overwrite)
{
    if (reservation.version != DigiDollar::Paymaster::InputReservation::CURRENT_VERSION ||
        reservation.outpoint.IsNull() || reservation.session_id.IsNull() ||
        !DigiDollar::Paymaster::IsCanonicalRequestId(reservation.request_id)) return false;
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_RESERVATION, reservation.outpoint), reservation, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterReservationWithStatus(
    const COutPoint& outpoint,
    DigiDollar::Paymaster::InputReservation& reservation)
{
    if (outpoint.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        std::make_pair(DBKeys::PAYMASTER_RESERVATION, outpoint), reservation);
    if (status != DatabaseReadStatus::FOUND) return status;
    return reservation.outpoint == outpoint &&
                   !reservation.session_id.IsNull() &&
                   DigiDollar::Paymaster::IsCanonicalRequestId(
                       reservation.request_id)
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterReservation(
    const COutPoint& outpoint,
    DigiDollar::Paymaster::InputReservation& reservation)
{
    return ReadPaymasterReservationWithStatus(outpoint, reservation) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::ErasePaymasterReservation(const COutPoint& outpoint)
{
    return ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_RESERVATION, outpoint));
}

bool WalletBatch::WritePaymasterTombstone(const DigiDollar::Paymaster::IdempotencyTombstone& tombstone, bool overwrite)
{
    if (tombstone.version != DigiDollar::Paymaster::IdempotencyTombstone::CURRENT_VERSION ||
        !DigiDollar::Paymaster::IsCanonicalRequestId(tombstone.request_id) || tombstone.session_id.IsNull() ||
        !DigiDollar::Paymaster::IsTerminal(tombstone.final_state)) return false;
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_TOMBSTONE, tombstone.request_id), tombstone, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterTombstoneWithStatus(
    const std::string& request_id,
    DigiDollar::Paymaster::IdempotencyTombstone& tombstone)
{
    using namespace DigiDollar::Paymaster;
    if (!IsCanonicalRequestId(request_id)) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        std::make_pair(DBKeys::PAYMASTER_TOMBSTONE, request_id), tombstone);
    if (status != DatabaseReadStatus::FOUND) return status;
    if (tombstone.request_id != request_id || tombstone.session_id.IsNull() ||
        !IsTerminal(tombstone.final_state)) {
        return DatabaseReadStatus::READ_ERROR;
    }
    return DatabaseReadStatus::FOUND;
}

bool WalletBatch::ReadPaymasterTombstone(
    const std::string& request_id,
    DigiDollar::Paymaster::IdempotencyTombstone& tombstone)
{
    return ReadPaymasterTombstoneWithStatus(request_id, tombstone) ==
           DatabaseReadStatus::FOUND;
}

} // namespace wallet
