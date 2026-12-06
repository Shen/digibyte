// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Wallet integration for provider policy, durable final transactions, pool
 * preparation, and restart recovery. Exact final transactions are reconciled
 * before rebroadcast so a crash cannot duplicate accounting or silently turn
 * an ambiguous commit into reusable liquidity.
 */

#include <wallet/paymasterprovider.h>
#include <paymaster/error.h>

#include <chainparams.h>
#include <hash.h>
#include <index/txindex.h>
#include <key.h>
#include <logging/timer.h>
#include <wallet/paymasterconflicts.h>
#include <node/context.h>
#include <node/transaction.h>
#include <paymaster/psbt.h>
#include <paymaster/validation.h>
#include <primitives/block.h>
#include <random.h>
#include <script/signingprovider.h>
#include <script/standard.h>
#include <streams.h>
#include <tinyformat.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymastercheckpoint.h>
#include <wallet/digidollarwallet.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/paymasterstore.h>
#include <wallet/paymastersessionindex.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/transaction.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <validation.h>

#include <algorithm>
#include <functional>
#include <mutex>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

namespace wallet {
using namespace DigiDollar::Paymaster;
namespace {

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

bool Abort(WalletBatch& batch, std::string& error)
{
    batch.TxnAbort();
    error = "PAYMASTER_DATABASE_WRITE";
    return false;
}

/** Hash the complete persisted liquidity policy for change detection. The
 * timestamp is normalized by the caller, so only operator-visible settings
 * can trigger a new backup recommendation. */
uint256 GetProviderLiquidityPolicyStorageHash(
    const ProviderLiquidityPolicy& policy)
{
    HashWriter hasher = TaggedHash(
        "DigiByte Paymaster Liquidity Policy Storage v1");
    hasher << policy;
    return hasher.GetSHA256();
}

uint256 GetOfferId(const ProviderIdentityRecord& identity,
                   const uint256& policy_hash,
                   FundingModel funding_model)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Offer v1");
    hasher << identity.provider_id << policy_hash << static_cast<uint8_t>(funding_model);
    return hasher.GetSHA256();
}

uint256 GetCapacitySnapshotId(const PaymasterCapacityProof& proof)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Capacity Snapshot v2");
    hasher << proof.version << proof.genesis_hash << proof.provider_id
           << proof.request_id << proof.session_id << proof.client_nonce
           << static_cast<uint8_t>(proof.funding_model)
           << static_cast<uint8_t>(proof.requires_carrier ? 1U : 0U)
           << proof.created_at << proof.expires_at
           << static_cast<uint64_t>(proof.liquidity_slots.size());
    for (const PaymasterLiquiditySlot& slot : proof.liquidity_slots) {
        hasher << static_cast<uint8_t>(slot.carrier.has_value() ? 1U : 0U);
        if (slot.carrier) {
            hasher << slot.carrier->carrier.outpoint
                   << CTransaction{slot.carrier->carrier.creating_tx}.GetHash()
                   << slot.carrier->carrier.value
                   << slot.carrier->control_proof.reference_block
                   << slot.carrier->control_proof.expires_at;
        }
        hasher << static_cast<uint64_t>(slot.dgb_inputs.size());
        for (const CapacityDGBInput& input : slot.dgb_inputs) {
            hasher << input.input.outpoint
                   << CTransaction{input.input.creating_tx}.GetHash()
                   << input.input.value << input.control_proof.reference_block
                   << input.control_proof.expires_at;
        }
    }
    return hasher.GetSHA256();
}

uint256 GetCapacitySessionKey(const PaymasterCapacityRequest& request)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Capacity Session v1");
    hasher << request.provider_id << request.request_id << request.session_id;
    return hasher.GetSHA256();
}

template <typename T>
std::vector<unsigned char> CanonicalBytes(const T& object)
{
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << object;
    const auto bytes = MakeUCharSpan(stream);
    return {bytes.begin(), bytes.end()};
}

bool DecodeStoredCapacityResponse(
    const std::vector<unsigned char>& response,
    const PaymasterCapacityRequest& request,
    const ProviderIdentityRecord& identity,
    const std::vector<ProviderPoolEntry>& pool_entries,
    const uint256& expected_genesis,
    int64_t now,
    PaymasterCapacityProof& proof,
    std::vector<ProviderPoolEntry>& selected_entries,
    std::string& error)
{
    error.clear();
    proof = {};
    selected_entries.clear();
    try {
        CDataStream stream{response, SER_NETWORK, ::PROTOCOL_VERSION};
        stream >> proof;
        if (!stream.empty()) throw std::ios_base::failure("trailing capacity response");
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_CAPACITY_RESPONSE_ENCODING";
        return false;
    }
    if (CanonicalBytes(proof) != response ||
        !ValidateProviderIdentityRecord(identity) ||
        !ValidateCapacityProofEnvelope(proof, request, now, error) ||
        proof.genesis_hash != expected_genesis || proof.provider_id != identity.provider_id ||
        !identity.identity_key.VerifySchnorr(GetCapacityProofSignatureHash(proof),
                                             proof.identity_signature)) {
        if (error.empty()) error = "PAYMASTER_CAPACITY_RESPONSE_BINDING_MISMATCH";
        return false;
    }

    std::map<COutPoint, const ProviderPoolEntry*> by_outpoint;
    for (const ProviderPoolEntry& entry : pool_entries)
        by_outpoint.emplace(entry.outpoint, &entry);
    std::set<COutPoint> matched;
    const uint256 reference_block{
        proof.liquidity_slots.front().dgb_inputs.front().control_proof.reference_block};
    CapacityChainstateCallbacks callbacks;
    callbacks.validate_reference_block = [&](const uint256& block, std::string& callback_error) {
        if (block != reference_block) {
            callback_error = "PAYMASTER_CAPACITY_RESPONSE_REFERENCE_MISMATCH";
            return false;
        }
        return true;
    };
    callbacks.validate_dgb_input = [&](const VerifiedDGBInput& input,
                                       XOnlyPubKey& output_key,
                                       std::string& callback_error) {
        const auto found = by_outpoint.find(input.outpoint);
        const CTransaction creating_tx{input.creating_tx};
        if (found == by_outpoint.end() || found->second->purpose != PoolPurpose::OPERATIONAL ||
            found->second->asset != PoolAsset::DGB ||
            found->second->state != PoolEntryState::RESERVED ||
            found->second->reservation_id != request.client_nonce ||
            !(found->second->dgb_value == input.value) ||
            creating_tx.GetHash() != input.outpoint.hash ||
            input.outpoint.n >= creating_tx.vout.size() ||
            creating_tx.vout[input.outpoint.n].scriptPubKey != found->second->script_pub_key ||
            creating_tx.vout[input.outpoint.n].nValue != input.value.value) {
            callback_error = "PAYMASTER_CAPACITY_RESPONSE_DGB_MISMATCH";
            return false;
        }
        CTxDestination destination;
        if (!ExtractDestination(found->second->script_pub_key, destination)) {
            callback_error = "PAYMASTER_CAPACITY_RESPONSE_DGB_SCRIPT";
            return false;
        }
        const auto* taproot = std::get_if<WitnessV1Taproot>(&destination);
        if (taproot == nullptr) {
            callback_error = "PAYMASTER_CAPACITY_RESPONSE_DGB_SCRIPT";
            return false;
        }
        output_key = XOnlyPubKey{*taproot};
        matched.insert(input.outpoint);
        return true;
    };
    callbacks.validate_dd_carrier = [&](const VerifiedDDCarrier& carrier,
                                        XOnlyPubKey& output_key,
                                        std::string& callback_error) {
        const auto found = by_outpoint.find(carrier.outpoint);
        const CTransaction creating_tx{carrier.creating_tx};
        if (found == by_outpoint.end() || found->second->purpose != PoolPurpose::OPERATIONAL ||
            found->second->asset != PoolAsset::DD_CARRIER ||
            found->second->state != PoolEntryState::RESERVED ||
            found->second->reservation_id != request.client_nonce ||
            !(found->second->carrier_value == carrier.value) ||
            creating_tx.GetHash() != carrier.outpoint.hash ||
            carrier.outpoint.n >= creating_tx.vout.size() ||
            creating_tx.vout[carrier.outpoint.n].scriptPubKey != found->second->script_pub_key) {
            callback_error = "PAYMASTER_CAPACITY_RESPONSE_CARRIER_MISMATCH";
            return false;
        }
        CTxDestination destination;
        if (!ExtractDestination(found->second->script_pub_key, destination)) {
            callback_error = "PAYMASTER_CAPACITY_RESPONSE_CARRIER_SCRIPT";
            return false;
        }
        const auto* taproot = std::get_if<WitnessV1Taproot>(&destination);
        if (taproot == nullptr) {
            callback_error = "PAYMASTER_CAPACITY_RESPONSE_CARRIER_SCRIPT";
            return false;
        }
        output_key = XOnlyPubKey{*taproot};
        matched.insert(carrier.outpoint);
        return true;
    };
    if (!ValidateCapacityProof(proof, request, expected_genesis, identity.identity_key,
                               callbacks, now, error)) {
        return false;
    }
    const size_t resource_count{proof.liquidity_slots.front().dgb_inputs.size() +
                                (proof.liquidity_slots.front().carrier ? 1U : 0U)};
    if (matched.size() != resource_count) {
        error = "PAYMASTER_CAPACITY_RESPONSE_POOL_MISMATCH";
        return false;
    }
    for (const COutPoint& outpoint : matched)
        selected_entries.push_back(*by_outpoint.at(outpoint));
    std::sort(selected_entries.begin(), selected_entries.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.asset != rhs.asset) return lhs.asset == PoolAsset::DGB;
        return lhs.outpoint < rhs.outpoint;
    });
    error.clear();
    return true;
}

bool MatchDurableFinalTransaction(const CTransactionRef& known,
                                  const CTransactionRef& expected,
                                  std::string& error)
{
    if (!known || known->GetHash() != expected->GetHash()) {
        error = "PAYMASTER_FINAL_TRANSACTION_CONFLICT";
        return false;
    }
    if (known->GetWitnessHash() != expected->GetWitnessHash()) {
        error = "PAYMASTER_FINAL_WITNESS_CONFLICT";
        return false;
    }
    if (CanonicalBytes(CMutableTransaction{*known}) !=
        CanonicalBytes(CMutableTransaction{*expected})) {
        error = "PAYMASTER_FINAL_TRANSACTION_CONFLICT";
        return false;
    }
    return true;
}

//! Match the copy the node itself admitted to a pool or holds in an
//! active-chain block. A different witness for the same signed template is the
//! same payment, not a conflict.
bool MatchConsensusFinalCopy(const CTransactionRef& observed,
                             const CTransactionRef& expected,
                             std::string& error)
{
    if (observed && IsSamePaymasterFinalTemplate(*observed, *expected)) return true;
    error = "PAYMASTER_FINAL_TRANSACTION_CONFLICT";
    return false;
}

//! A wallet row may hold the exact final, or the witness variant whose wtxid
//! the node validated (`consensus_wtxid`; null while no pool or active-chain
//! block holds the txid). Any other local witness remains a conflict.
bool MatchWalletFinalRecord(const CWalletTx& record,
                            const CTransactionRef& expected,
                            const uint256& consensus_wtxid,
                            std::string& error)
{
    if (MatchDurableFinalTransaction(record.tx, expected, error)) return true;
    if (consensus_wtxid.IsNull() || !record.tx ||
        record.tx->GetWitnessHash() != consensus_wtxid ||
        !IsSamePaymasterFinalTemplate(*record.tx, *expected)) {
        return false;
    }
    error.clear();
    return true;
}

bool PreflightExactPaymasterFinalTransactionImpl(
    CWallet& wallet,
    const CTransactionRef& transaction,
    ExactFinalTxIndexMode txindex_mode,
    ExactFinalTransactionPreflight& result,
    std::string& error)
{
    result = {};
    error.clear();
    if (!transaction) {
        result.failure = PaymasterFinalizationFailure::LOCAL_AUTHORITY_INVALID;
        error = "PAYMASTER_FINAL_TRANSACTION_MISSING";
        return false;
    }
    node::NodeContext* node = wallet.chain().context();
    if (!node || !node->chainman || !node->mempool) {
        error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE";
        return false;
    }

    const CTransactionRef mempool_transaction =
        node->mempool->get(transaction->GetHash());
    if (mempool_transaction) {
        if (!MatchConsensusFinalCopy(mempool_transaction, transaction, error)) {
            result.failure = PaymasterFinalizationFailure::OBSERVED_CONFLICT;
            return false;
        }
        result.presence = ExactFinalTransactionPresence::MEMPOOL;
        result.consensus_wtxid = mempool_transaction->GetWitnessHash();
        return true;
    }
    if (node->stempool) {
        const CTransactionRef stem_transaction =
            node->stempool->get(transaction->GetHash());
        if (stem_transaction) {
            if (!MatchConsensusFinalCopy(stem_transaction, transaction, error)) {
                result.failure = PaymasterFinalizationFailure::OBSERVED_CONFLICT;
                return false;
            }
            result.presence = ExactFinalTransactionPresence::STEMPOOL;
            result.consensus_wtxid = stem_transaction->GetWitnessHash();
            return true;
        }
    }

    // Wallet loading must never wait for the transaction index. The periodic
    // wallet task retries durable commits after the background index has
    // caught up.
    if (!paymaster_app::ProviderTxIndexIsReady(wallet, txindex_mode == ExactFinalTxIndexMode::WAIT_FOR_SYNC)) {
        error = "PAYMASTER_TXINDEX_NOT_READY";
        return false;
    }
    uint256 block_hash;
    const CTransactionRef known = node::GetTransaction(
        /*block_index=*/nullptr, /*mempool=*/nullptr, transaction->GetHash(),
        block_hash, node->chainman->m_blockman);
    if (known && !block_hash.IsNull()) {
        bool confirmed{false};
        int confirmed_height{-1};
        int confirmation_depth{0};
        const CBlockIndex* confirmed_index{nullptr};
        {
            LOCK(::cs_main);
            const CBlockIndex* block =
                node->chainman->m_blockman.LookupBlockIndex(block_hash);
            confirmed = block && node->chainman->ActiveChain().Contains(block);
            if (confirmed) {
                confirmed_index = block;
                confirmed_height = block->nHeight;
                confirmation_depth =
                    node->chainman->ActiveChain().Height() - block->nHeight + 1;
            }
        }
        if (confirmed) {
            if (!MatchConsensusFinalCopy(known, transaction, error)) {
                result.failure = PaymasterFinalizationFailure::OBSERVED_CONFLICT;
                return false;
            }
            CBlock block;
            if (!node->chainman->m_blockman.ReadBlockFromDisk(
                    block, *confirmed_index)) {
                error = "PAYMASTER_FINAL_BLOCK_READ";
                return false;
            }
            const auto position = std::find_if(
                block.vtx.begin(), block.vtx.end(),
                [&](const CTransactionRef& candidate) {
                    return candidate->GetHash() == transaction->GetHash();
                });
            if (position == block.vtx.end()) {
                error = "PAYMASTER_FINAL_BLOCK_READ";
                return false;
            }
            if (!MatchConsensusFinalCopy(*position, transaction, error)) {
                result.failure = PaymasterFinalizationFailure::OBSERVED_CONFLICT;
                return false;
            }
            result.presence = ExactFinalTransactionPresence::CONFIRMED;
            result.consensus_wtxid = (*position)->GetWitnessHash();
            result.confirmed_block = block_hash;
            result.confirmed_height = confirmed_height;
            result.confirmed_position =
                static_cast<int>(std::distance(block.vtx.begin(), position));
            result.confirmation_depth = confirmation_depth;
            return true;
        }
    }

    const MempoolAcceptResult preflight = WITH_LOCK(
        ::cs_main,
        return node->chainman->ProcessTransaction(transaction, /*test_accept=*/true));
    // An index notification may lag a block that spent these inputs. Recheck
    // before interpreting absence or rejection as a stable transaction result.
    if (!paymaster_app::ProviderTxIndexIsReady(wallet, /*wait_for_sync=*/false)) {
        error = "PAYMASTER_TXINDEX_NOT_READY";
        return false;
    }
    if (preflight.m_result_type == MempoolAcceptResult::ResultType::VALID) {
        return true;
    }
    // The pool may have admitted this txid after the first lookup, either as
    // these exact bytes or as a witness variant it validated itself. Both carry
    // the same payment, so neither is a rejection or a conflict.
    if (const CTransactionRef accepted = node->mempool->get(transaction->GetHash())) {
        if (!MatchConsensusFinalCopy(accepted, transaction, error)) {
            result.failure = PaymasterFinalizationFailure::OBSERVED_CONFLICT;
            return false;
        }
        result.presence = ExactFinalTransactionPresence::MEMPOOL;
        result.consensus_wtxid = accepted->GetWitnessHash();
        return true;
    }
    if (preflight.m_result_type == MempoolAcceptResult::ResultType::MEMPOOL_ENTRY ||
        preflight.m_result_type == MempoolAcceptResult::ResultType::DIFFERENT_WITNESS) {
        error = "PAYMASTER_EXACT_FINAL_PROOF_STALE";
        return false;
    }
    if (preflight.m_state.GetResult() == TxValidationResult::TX_MEMPOOL_POLICY) {
        wallet.WalletLogPrintf("Paymaster exact final deferred by local mempool policy: %s\n",
            preflight.m_state.ToString());
        error = "PAYMASTER_FINAL_MEMPOOL_POLICY";
        return false;
    }
    error = strprintf("PAYMASTER_FINAL_MEMPOOL_REJECTED: %s",
                      preflight.m_state.ToString());
    // A policy/runtime failure or an as-yet unclassified validation outcome
    // must not acquire conflict authority. Typed validation failures still
    // reject the transaction, but only a native exact mismatch above proves
    // an observed conflict with the retained final.
    if (preflight.m_state.IsInvalid() &&
        preflight.m_state.GetResult() != TxValidationResult::TX_NO_MEMPOOL) {
        result.failure = PaymasterFinalizationFailure::TRANSACTION_REJECTED;
    }
    return false;
}

bool AddExactDurableTransactionToWallet(CWallet& wallet,
                                        const CTransactionRef& transaction,
                                        const TxState& state,
                                        const uint256& consensus_wtxid,
                                        std::string& error,
                                        PaymasterFinalizationFailure* failure)
{
    // cs_wallet is recursive. Keep it across the exact-byte check and both
    // AddToWallet calls so another wallet notification cannot insert a
    // same-txid/different-witness entry between validation and persistence.
    LOCK(wallet.cs_wallet);
    bool require_intermediate_state{false};
    TxState intermediate_state{TxStateInactive{}};
    const CWalletTx* existing = wallet.GetWalletTx(transaction->GetHash());
    if (existing) {
        // The wallet keeps the first bytes it saw for a txid. A row holding
        // the copy the node validated stays; any other witness is a conflict.
        if (!MatchWalletFinalRecord(*existing, transaction, consensus_wtxid, error)) {
            if (failure) *failure = PaymasterFinalizationFailure::OBSERVED_CONFLICT;
            return false;
        }
        const bool same_type = existing->m_state.index() == state.index();
        bool same_state = same_type &&
            TxStateSerializedBlockHash(existing->m_state) == TxStateSerializedBlockHash(state) &&
            TxStateSerializedIndex(existing->m_state) == TxStateSerializedIndex(state);
        if (same_state && std::holds_alternative<TxStateConfirmed>(state)) {
            same_state = existing->state<TxStateConfirmed>()->confirmed_block_height ==
                         std::get<TxStateConfirmed>(state).confirmed_block_height;
        }
        const auto marker = existing->mapValue.find("paymaster_durable_commit");
        if (same_state && existing->fTimeReceivedIsTxTime && existing->fFromMe &&
            marker != existing->mapValue.end() && marker->second == "1") {
            // Recovery still checks exact bytes and current chain/pool presence.
            // An unchanged observation needs no cache invalidation or UI event.
            return PersistExactPaymasterWalletTransaction(wallet, transaction, error, consensus_wtxid);
        }
        if (same_type && !same_state) {
            require_intermediate_state = true;
            if (std::holds_alternative<TxStateInactive>(existing->m_state)) {
                intermediate_state = TxStateInMempool{};
            }
        }
    }
    if (require_intermediate_state &&
        !wallet.AddToWallet(transaction, intermediate_state)) {
        error = "PAYMASTER_WALLET_TRANSACTION_DATABASE_WRITE";
        return false;
    }
    if (!wallet.AddToWallet(transaction, state, [](CWalletTx& wtx, bool) {
            bool changed{false};
            if (!wtx.fTimeReceivedIsTxTime) {
                wtx.fTimeReceivedIsTxTime = true;
                changed = true;
            }
            if (!wtx.fFromMe) {
                wtx.fFromMe = true;
                changed = true;
            }
            if (wtx.mapValue["paymaster_durable_commit"] != "1") {
                wtx.mapValue["paymaster_durable_commit"] = "1";
                changed = true;
            }
            return changed;
        })) {
        error = "PAYMASTER_WALLET_TRANSACTION_DATABASE_WRITE";
        return false;
    }
    return PersistExactPaymasterWalletTransaction(wallet, transaction, error, consensus_wtxid);
}

TxState DurableWalletState(const ExactFinalTransactionPreflight& preflight)
{
    if (preflight.presence == ExactFinalTransactionPresence::MEMPOOL) {
        return TxStateInMempool{};
    }
    if (preflight.presence == ExactFinalTransactionPresence::CONFIRMED) {
        return TxStateConfirmed{
            preflight.confirmed_block, preflight.confirmed_height,
            preflight.confirmed_position};
    }
    return TxStateInactive{};
}

bool ReconcileDurableFinalObservation(
    PaymasterStore& store,
    const CTransactionRef& transaction,
    const ExactFinalTransactionPreflight& observation,
    int64_t now,
    std::string& error)
{
    // Startup/periodic recovery may race a reorg after its chain snapshot.
    // It may advance to CONFIRMED, but never perform safety-depth pruning.
    // Tip reconciliation performs the authoritative depth-based prune.
    const int observed_depth =
        observation.presence == ExactFinalTransactionPresence::CONFIRMED ? 1 : 0;
    return store.ReconcileFinalTransaction(
        *transaction, observed_depth,
        observation.presence == ExactFinalTransactionPresence::MEMPOOL,
        now, error);
}

bool ExactFinalRelayIsEnabled(CWallet& wallet)
{
    return WITH_LOCK(wallet.cs_wallet, return wallet.GetBroadcastTransactions()) &&
        wallet.chain().isReadyToBroadcast();
}

TransactionError BroadcastExactDurableTransaction(
    CWallet& wallet,
    node::NodeContext& node,
    const CTransactionRef& transaction,
    std::string& error,
    ExactFinalBroadcastMode broadcast_mode)
{
    if (broadcast_mode == ExactFinalBroadcastMode::OBSERVE_ONLY) {
        error = "PAYMASTER_FINAL_BROADCAST_DEFERRED";
        return TransactionError::P2P_DISABLED;
    }
    if (!WITH_LOCK(wallet.cs_wallet, return wallet.GetBroadcastTransactions())) {
        error = "PAYMASTER_WALLET_BROADCAST_DISABLED";
        return TransactionError::P2P_DISABLED;
    }
    const bool relay = broadcast_mode == ExactFinalBroadcastMode::RELAY;
    if (relay && !wallet.chain().isReadyToBroadcast()) {
        error = "PAYMASTER_FINAL_BROADCAST_DEFERRED";
        return TransactionError::P2P_DISABLED;
    }
    if (!node.chainman || !node.mempool || !node.stempool || !node.peerman ||
        !node.connman) {
        error = "PAYMASTER_NODE_RUNTIME_UNAVAILABLE";
        return TransactionError::P2P_DISABLED;
    }

    // BroadcastTransaction reannounces a pre-existing same-txid pool entry
    // without comparing its witness. Hold cs_main from this check through
    // broadcast so the announced entry is the one checked here. A pooled
    // witness variant of the same template is relayed as the node holds it.
    LOCK(::cs_main);
    const CTransactionRef mempool_copy = node.mempool->get(transaction->GetHash());
    const CTransactionRef stem_copy = node.stempool->get(transaction->GetHash());
    if ((mempool_copy && !MatchConsensusFinalCopy(mempool_copy, transaction, error)) ||
        (stem_copy && !MatchConsensusFinalCopy(stem_copy, transaction, error))) {
        return TransactionError::MEMPOOL_REJECTED;
    }
    const CTransactionRef pooled = mempool_copy ? mempool_copy : stem_copy;
    if (!relay) {
        // BroadcastTransaction(relay=false) still routes through Dandelion.
        // Startup must only reaccept locally, including when Dandelion is on.
        if (pooled) return TransactionError::OK;
        const auto accepted = node.chainman->ProcessTransaction(transaction, /*test_accept=*/false);
        if (accepted.m_result_type == MempoolAcceptResult::ResultType::VALID)
            return TransactionError::OK;
        error = accepted.m_state.ToString();
        return TransactionError::MEMPOOL_REJECTED;
    }
    return node::BroadcastTransaction(
        node, pooled ? pooled : transaction, error, /*max_tx_fee=*/0, /*relay=*/true,
        /*wait_callback=*/false);
}

} // namespace

} // namespace wallet

namespace DigiDollar::Paymaster {
// The issuer is deliberately defined only in this translation unit. Callers
// can carry a proof, but cannot construct one from a presence enum or txid.
class ExactFinalPreflight final {
public:
    static bool Run(wallet::CWallet& wallet, const CTransactionRef& transaction,
                    wallet::ExactFinalTxIndexMode txindex_mode,
                    wallet::ExactFinalTransactionPreflight& result, std::string& error)
    {
        result = {};
        if (!transaction) {
            result.failure = wallet::PaymasterFinalizationFailure::LOCAL_AUTHORITY_INVALID;
            error = "PAYMASTER_FINAL_TRANSACTION_MISSING";
            return false;
        }
        auto* node = wallet.chain().context();
        if (!node || !node->chainman) {
            error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE";
            return false;
        }
        const auto tip_hash = [&]() {
            LOCK(cs_main);
            const auto* tip = node->chainman->ActiveChain().Tip();
            return tip ? tip->GetBlockHash() : uint256{};
        };
        const uint256 before = tip_hash();
        const bool valid = wallet::PreflightExactPaymasterFinalTransactionImpl(
            wallet, transaction, txindex_mode, result, error);
        // A changed tip invalidates negative observations too. Never hold
        // cs_main across the preflight's optional index wait.
        const uint256 after = tip_hash();
        if (before.IsNull() || before != after) {
            result = {};
            error = "PAYMASTER_EXACT_FINAL_PROOF_STALE";
            return false;
        }
        if (!valid) return false;
        if (result.presence != wallet::ExactFinalTransactionPresence::NONE) {
            result.final_proof = ExactFinalTransactionProof{transaction, *node->chainman, after};
        }
        result.wallet_observation = wallet::ExactFinalWalletObservation{transaction, *node->chainman, after, result};
        result.failure = wallet::PaymasterFinalizationFailure::NONE;
        return true;
    }
};
} // namespace DigiDollar::Paymaster

namespace wallet {

ExactFinalWalletObservation::ExactFinalWalletObservation(const CTransactionRef& transaction,
    const ChainstateManager& chainman, const uint256& tip,
    const ExactFinalTransactionPreflight& snapshot)
    : m_transaction{transaction}, m_chainman{&chainman}, m_tip{tip},
      m_presence{snapshot.presence}, m_consensus_wtxid{snapshot.consensus_wtxid},
      m_confirmed_block{snapshot.confirmed_block},
      m_confirmed_height{snapshot.confirmed_height}, m_confirmed_position{snapshot.confirmed_position},
      m_confirmation_depth{snapshot.confirmation_depth}
{
}

bool paymaster_app::ProviderTxIndexIsReady(CWallet& wallet, bool wait_for_sync)
{
    if (!g_txindex || (wait_for_sync && !g_txindex->BlockUntilSyncedToCurrentChain())) return false;
    const auto* node = wallet.chain().context();
    if (!node || !node->chainman) return false;
    LOCK(cs_main);
    const auto* tip = node->chainman->ActiveChain().Tip();
    if (!tip) return false;
    const IndexSummary index = g_txindex->GetSummary();
    return index.synced && index.best_block_height == tip->nHeight &&
           index.best_block_hash == tip->GetBlockHash();
}

bool IsSamePaymasterFinalTemplate(const CTransaction& observed, const CTransaction& expected)
{
    // One rule for the wallet and the capacity validator.
    return DigiDollar::Paymaster::IsSameSignedFinalTemplate(observed, expected);
}

bool PreflightExactPaymasterFinalTransaction(
    CWallet& wallet,
    const CTransactionRef& transaction,
    ExactFinalTxIndexMode txindex_mode,
    ExactFinalTransactionPreflight& result,
    std::string& error)
{
    return ExactFinalPreflight::Run(
        wallet, transaction, txindex_mode, result, error);
}

bool ApplyExactPaymasterFinalObservation(CWallet& wallet,
    const CTransactionRef& transaction, const ExactFinalTransactionPreflight& snapshot,
    std::string& error,
    PaymasterFinalizationFailure* failure)
{
    if (failure) *failure = PaymasterFinalizationFailure::LOCAL_UNAVAILABLE;
    error.clear();
    const auto stale = [&] { error = "PAYMASTER_EXACT_FINAL_PROOF_STALE"; return false; };
    if (!transaction || !snapshot.wallet_observation) return stale();
    const auto& observation = *snapshot.wallet_observation;
    auto* node = wallet.chain().context();
    if (!node || !node->chainman || !node->mempool || observation.m_chainman != node->chainman.get() ||
        !observation.m_transaction || snapshot.failure != PaymasterFinalizationFailure::NONE ||
        snapshot.presence != observation.m_presence ||
        snapshot.consensus_wtxid != observation.m_consensus_wtxid ||
        snapshot.confirmed_block != observation.m_confirmed_block ||
        snapshot.confirmed_height != observation.m_confirmed_height ||
        snapshot.confirmed_position != observation.m_confirmed_position ||
        snapshot.confirmation_depth != observation.m_confirmation_depth ||
        !MatchDurableFinalTransaction(observation.m_transaction, transaction, error)) return stale();

    // No index wait occurs here. Keep the observed chain and both pools stable
    // through the exact wallet write; a later preflight alone cannot close the
    // gap after a disconnect notification has already corrected the wallet.
    LOCK(wallet.cs_wallet);
    LOCK(cs_main);
    LOCK(node->mempool->cs);
    std::unique_lock<RecursiveMutex> stem_lock;
    if (node->stempool) stem_lock = std::unique_lock<RecursiveMutex>{node->stempool->cs};
    const auto& chain = node->chainman->ActiveChain();
    const auto* tip = chain.Tip();
    if (!tip || tip->GetBlockHash() != observation.m_tip) return stale();
    const auto pooled = node->mempool->get(transaction->GetHash());
    const auto stemmed = node->stempool ? node->stempool->get(transaction->GetHash()) : nullptr;
    if ((pooled && !MatchConsensusFinalCopy(pooled, transaction, error)) ||
        (stemmed && !MatchConsensusFinalCopy(stemmed, transaction, error))) {
        if (failure) *failure = PaymasterFinalizationFailure::OBSERVED_CONFLICT;
        return false;
    }
    // The validated copy named by the snapshot must still be the one held.
    switch (observation.m_presence) {
    case ExactFinalTransactionPresence::CONFIRMED: {
        const auto* block = chain[observation.m_confirmed_height];
        if (!block || block->GetBlockHash() != observation.m_confirmed_block ||
            chain.Height() - block->nHeight + 1 != observation.m_confirmation_depth) return stale();
        break;
    }
    case ExactFinalTransactionPresence::MEMPOOL:
        if (!pooled || pooled->GetWitnessHash() != observation.m_consensus_wtxid) return stale();
        break;
    case ExactFinalTransactionPresence::STEMPOOL:
        if (pooled || !stemmed || stemmed->GetWitnessHash() != observation.m_consensus_wtxid) return stale();
        break;
    case ExactFinalTransactionPresence::NONE:
        if (pooled || stemmed) return stale();
        break;
    }
    if (!AddExactDurableTransactionToWallet(wallet, transaction, DurableWalletState(snapshot),
            observation.m_consensus_wtxid, error, failure)) return false;
    if (failure) *failure = PaymasterFinalizationFailure::NONE;
    return true;
}

bool PersistExactPaymasterWalletTransaction(CWallet& wallet,
    const CTransactionRef& transaction, std::string& error,
    const uint256& consensus_wtxid)
{
    LOCK(wallet.cs_wallet);
    const auto* saved = transaction ? wallet.GetWalletTx(transaction->GetHash()) : nullptr;
    if (!saved || !MatchWalletFinalRecord(*saved, transaction, consensus_wtxid, error)) {
        if (!saved) error = "PAYMASTER_FINAL_TRANSACTION_MISSING";
        return false;
    }
    CWalletTx durable{transaction, TxStateInactive{}};
    const auto status = wallet.GetDatabase().MakeBatch()->ReadWithStatus(
        std::make_pair(DBKeys::TX, transaction->GetHash()), durable);
    if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_WALLET_TRANSACTION_DATABASE_READ";
        return false;
    }
    // Compare the full native record, including witness and metadata. Memory
    // alone cannot establish that the preceding AddToWallet write succeeded.
    const bool persisted = status == DatabaseReadStatus::FOUND &&
        CanonicalBytes(durable) == CanonicalBytes(*saved);
    if (!persisted && !WalletBatch{wallet.GetDatabase()}.WriteTx(*saved)) {
        error = "PAYMASTER_WALLET_TRANSACTION_DATABASE_WRITE";
        return false;
    }
    if (auto* dd_wallet = wallet.GetDDWallet(); dd_wallet && IsDigiDollarTransaction(*transaction)) {
        if (!dd_wallet->ProcessIncomingTransaction(transaction, transaction->GetHash(), error) ||
            !dd_wallet->ProcessIncomingDDTransaction(transaction)) {
            error = "PAYMASTER_WALLET_DD_STATE_UPDATE_FAILED";
            return false;
        }
    }
    error.clear();
    return true;
}

bool InsertAndBroadcastExactPaymasterTransaction(
    CWallet& wallet,
    const CTransactionRef& transaction,
    bool& already_confirmed,
    std::string& error,
    ExactFinalBroadcastMode broadcast_mode,
    PaymasterFinalizationFailure* failure)
{
    bool relay_submitted;
    return InsertAndBroadcastExactPaymasterTransaction(wallet, transaction, already_confirmed,
        error, broadcast_mode, failure, relay_submitted);
}

bool InsertAndBroadcastExactPaymasterTransaction(
    CWallet& wallet, const CTransactionRef& transaction, bool& already_confirmed,
    std::string& error, ExactFinalBroadcastMode broadcast_mode,
    PaymasterFinalizationFailure* failure, bool& relay_submitted)
{
    if (failure) *failure = PaymasterFinalizationFailure::LOCAL_UNAVAILABLE;
    already_confirmed = false;
    relay_submitted = false;
    error.clear();
    if (!transaction) {
        if (failure) *failure = PaymasterFinalizationFailure::LOCAL_AUTHORITY_INVALID;
        error = "PAYMASTER_FINAL_TRANSACTION_MISSING";
        return false;
    }

    ExactFinalTransactionPreflight preflight;
    if (!PreflightExactPaymasterFinalTransaction(
            wallet, transaction, ExactFinalTxIndexMode::NONBLOCKING,
            preflight, error)) {
        if (failure) *failure = preflight.failure;
        return false;
    }
    if (!ApplyExactPaymasterFinalObservation(wallet, transaction, preflight, error, failure)) return false;
    if (failure) *failure = PaymasterFinalizationFailure::LOCAL_UNAVAILABLE;
    if (preflight.presence == ExactFinalTransactionPresence::CONFIRMED) {
        already_confirmed = true;
        if (failure) *failure = PaymasterFinalizationFailure::NONE;
        return true;
    }
    if ((preflight.presence == ExactFinalTransactionPresence::MEMPOOL ||
         preflight.presence == ExactFinalTransactionPresence::STEMPOOL) &&
        (broadcast_mode != ExactFinalBroadcastMode::RELAY || !ExactFinalRelayIsEnabled(wallet))) {
        if (failure) *failure = PaymasterFinalizationFailure::NONE;
        return true;
    }

    node::NodeContext* node = wallet.chain().context();
    if (!node) {
        error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE";
        return false;
    }
    const TransactionError broadcast = BroadcastExactDurableTransaction(
        wallet, *node, transaction, error, broadcast_mode);
    relay_submitted = broadcast_mode == ExactFinalBroadcastMode::RELAY && broadcast == TransactionError::OK;
    if (broadcast != TransactionError::OK &&
        broadcast != TransactionError::ALREADY_IN_CHAIN) {
        if (error == "PAYMASTER_FINAL_BROADCAST_DEFERRED" ||
            error == "PAYMASTER_WALLET_BROADCAST_DISABLED") return false;
        // Wallet insertion can outlive a policy change after preflight. The
        // broadcast API exposes only a coarse result and diagnostic text;
        // classify current admissibility through the canonical typed preflight.
        wallet.WalletLogPrintf("Paymaster exact final broadcast deferred or rejected: %s\n", error);
        ExactFinalTransactionPreflight current;
        std::string current_error;
        if (PreflightExactPaymasterFinalTransaction(wallet, transaction,
                ExactFinalTxIndexMode::NONBLOCKING, current, current_error)) {
            error = "PAYMASTER_FINAL_BROADCAST_UNAVAILABLE";
        } else {
            if (failure) *failure = current.failure;
            error = std::move(current_error);
        }
        return false;
    }

    ExactFinalTransactionPreflight observed;
    if (!PreflightExactPaymasterFinalTransaction(
            wallet, transaction, ExactFinalTxIndexMode::NONBLOCKING,
            observed, error)) {
        if (failure) *failure = observed.failure;
        return false;
    }
    if (!ApplyExactPaymasterFinalObservation(wallet, transaction, observed, error, failure)) return false;
    already_confirmed =
        observed.presence == ExactFinalTransactionPresence::CONFIRMED;
    if (observed.presence == ExactFinalTransactionPresence::NONE) {
        if (failure) *failure = PaymasterFinalizationFailure::LOCAL_UNAVAILABLE;
        error = "PAYMASTER_FINAL_BROADCAST_UNAVAILABLE";
        return false;
    }
    if (failure) *failure = PaymasterFinalizationFailure::NONE;
    return true;
}

//! Exact commit candidate for a durable PROVIDER_SIGNED attempt whose atomic
//! ProviderCommit is missing. Crash promotion and defeated-input closure
//! rebuild the same record from the attempt's private signed result.
static bool BuildProviderSignedCommitCandidate(
    PaymasterStore& store,
    const ProviderAttempt& attempt,
    int64_t now,
    PaymentSession& session,
    PaymasterResult& signed_result,
    ProviderCommitRecord& candidate,
    std::string& error)
{
    error.clear();
    if (now <= 0 || attempt.state != AttemptState::PROVIDER_SIGNED ||
        attempt.provider_signed_at <= 0 ||
        attempt.provider_signed_at > attempt.retry_until ||
        attempt.provider_signed_result.empty()) {
        error = "PAYMASTER_PROVIDER_SIGNED_RESULT_INVALID";
        return false;
    }

    if (!store.GetSessionBySessionId(attempt.session_id, session) ||
        !session.provider_side ||
        std::find(session.attempt_ids.begin(), session.attempt_ids.end(),
                  attempt.attempt_id) == session.attempt_ids.end()) {
        error = "PAYMASTER_PROVIDER_SIGNED_SESSION_MISSING";
        return false;
    }

    try {
        SpanReader result_stream{::PROTOCOL_VERSION,
                                 attempt.provider_signed_result};
        result_stream >> signed_result;
        if (!result_stream.empty() ||
            CanonicalBytes(signed_result) !=
                attempt.provider_signed_result) {
            throw std::ios_base::failure(
                "non-canonical provider-signed result");
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_PROVIDER_SIGNED_RESULT_INVALID";
        return false;
    }
    if (!ValidatePaymasterResult(
            signed_result, Params().GenesisBlock().GetHash(),
            attempt.provider_id, attempt.commit_key,
            attempt.provider_identity_key, 1, error) ||
        signed_result.result_sequence != 1 ||
        signed_result.status != PaymasterResultStatus::FINAL_COMMITTED ||
        signed_result.updated_at != attempt.provider_signed_at) {
        if (error.empty()) {
            error = "PAYMASTER_PROVIDER_SIGNED_RESULT_INVALID";
        }
        return false;
    }

    CMutableTransaction final_transaction;
    try {
        SpanReader transaction_stream{::PROTOCOL_VERSION,
                                      attempt.final_transaction};
        transaction_stream >> final_transaction;
        if (!transaction_stream.empty()) {
            throw std::ios_base::failure(
                "trailing provider-signed transaction data");
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_INVALID_PROVIDER_COMMIT";
        return false;
    }
    if (attempt.input_roles.size() != final_transaction.vin.size()) {
        error = "PAYMASTER_PROVIDER_COMMIT_INPUT_MISMATCH";
        return false;
    }

    candidate = {};
    candidate.commit_key = attempt.commit_key;
    candidate.provider_id = attempt.provider_id;
    candidate.quote_id = attempt.quote_id;
    candidate.template_commitment = attempt.template_commitment;
    candidate.final_txid = attempt.final_txid;
    candidate.raw_transaction_hash = Hash(attempt.final_transaction);
    candidate.final_transaction = attempt.final_transaction;
    for (size_t index = 0; index < attempt.input_roles.size(); ++index) {
        const ReservationRole role = attempt.input_roles[index];
        if (role == ReservationRole::PROVIDER_CARRIER ||
            role == ReservationRole::PROVIDER_DGB) {
            candidate.provider_inputs.push_back(
                final_transaction.vin[index].prevout);
        }
    }
    candidate.committed_at = std::max(now, attempt.provider_signed_at);
    candidate.retry_until = attempt.retry_until;
    return true;
}

//! Another pass may already have committed the same authority. The winner's
//! database commit time is authoritative and may differ from this pass's
//! wall clock; every signed authority, transaction, input and retry field
//! must still match byte-for-byte.
static bool IsSameDurableProviderCommit(const ProviderAttempt& attempt,
                                        const ProviderCommitRecord& candidate,
                                        const ProviderCommitRecord& winner)
{
    return winner.committed_at >= attempt.provider_signed_at &&
           winner.version == candidate.version &&
           winner.commit_key == candidate.commit_key &&
           winner.provider_id == candidate.provider_id &&
           winner.quote_id == candidate.quote_id &&
           winner.template_commitment == candidate.template_commitment &&
           winner.final_txid == candidate.final_txid &&
           winner.raw_transaction_hash == candidate.raw_transaction_hash &&
           winner.final_transaction == candidate.final_transaction &&
           winner.provider_inputs == candidate.provider_inputs &&
           winner.retry_until == candidate.retry_until;
}

//! Execution authority shared by crash promotion and defeated-input closure;
//! only the chain evidence checked afterwards differs between them.
static bool ValidateProviderSignedCommitAuthority(
    CWallet& wallet,
    PaymasterStore& store,
    const ProviderAttempt& attempt,
    const ProviderCommitRecord& candidate,
    CMutableTransaction& validated,
    std::string& error)
{
    if (!ValidateProviderCommitForExecution(
            attempt, candidate, candidate.committed_at, validated, error) ||
        !store.ValidateProviderBudgetAuthorization(
            attempt, BudgetReservationState::RESERVED,
            /*allow_historical_policy=*/true, error)) {
        return false;
    }
    if (attempt.provider_manifest.manifest_id.IsNull() ||
        !ValidateProviderAuthorizationOwnership(
            wallet, attempt.provider_manifest, error)) {
        if (error.empty()) {
            error = "PAYMASTER_PROVIDER_AUTH_MANIFEST_REQUIRED";
        }
        return false;
    }
    return true;
}

static bool CommitProviderSignedCandidate(
    PaymasterStore& store,
    const PaymentSession& session,
    const ProviderAttempt& attempt,
    const ProviderCommitRecord& candidate,
    const PaymasterResult& signed_result,
    ProviderCommitRecord& committed,
    std::string& error)
{
    const std::optional<uint256> sponsorship_hash =
        attempt.sponsorship_capability_hash.IsNull() ? std::nullopt : std::optional<uint256>{attempt.sponsorship_capability_hash};
    if (!store.CommitProviderFinalTransaction(
            session.request_id, attempt.attempt_id, candidate,
            sponsorship_hash, signed_result,
            Params().GenesisBlock().GetHash(), error)) {
        // Another recovery pass may have won the atomic commit race. Accept
        // only the exact durable winner; every conflicting artifact remains a
        // hard failure.
        ProviderCommitRecord raced;
        if (!store.GetProviderCommit(attempt.commit_key, raced)) return false;
        if (!IsSameDurableProviderCommit(attempt, candidate, raced)) {
            error = "PAYMASTER_PROVIDER_COMMIT_CONFLICT";
            return false;
        }
        committed = std::move(raced);
        error.clear();
        return true;
    }
    if (!store.GetProviderCommit(attempt.commit_key, committed)) {
        error = "PAYMASTER_PROVIDER_COMMIT_DATABASE_READ";
        return false;
    }
    return true;
}

static bool PromoteProviderSignedAttempt(
    CWallet& wallet,
    const ProviderAttempt& attempt,
    int64_t now,
    ProviderCommitRecord& committed,
    std::string& error)
{
    PaymasterStore store{wallet};
    PaymentSession session;
    PaymasterResult signed_result;
    ProviderCommitRecord candidate;
    if (!BuildProviderSignedCommitCandidate(store, attempt, now, session, signed_result, candidate, error)) return false;
    // The startup scan intentionally selected an orphan, but another recovery
    // pass may have committed it before this pass acquired the database lock.
    if (store.GetProviderCommit(attempt.commit_key, committed)) {
        if (!IsSameDurableProviderCommit(attempt, candidate, committed)) {
            error = "PAYMASTER_PROVIDER_COMMIT_CONFLICT";
            return false;
        }
        return true;
    }

    CMutableTransaction validated;
    if (!ValidateProviderSignedCommitAuthority(wallet, store, attempt, candidate, validated, error)) return false;
    ExactFinalTransactionPreflight preflight;
    if (!PreflightExactPaymasterFinalTransaction(
            wallet, MakeTransactionRef(validated),
            ExactFinalTxIndexMode::NONBLOCKING, preflight, error)) {
        return false;
    }
    return CommitProviderSignedCandidate(store, session, attempt, candidate, signed_result, committed, error);
}

//! Commit-less closure for a provider signature whose input was spent
//! elsewhere before its atomic ProviderCommit became durable, for example
//! after a failed second preflight followed by the client's cancel_to_self.
//! Elapsed time never releases it: only a mature active-chain input conflict
//! proves that the retained signed final can no longer execute. The exact
//! signed attempt is then committed without broadcast and settled through
//! the existing conflict closure, which keeps the budget spent, classifies
//! pool sources from the UTXO set and invalidates the finance event.
static bool SettleDefeatedProviderSignedAttempt(
    CWallet& wallet,
    const ProviderAttempt& attempt,
    int64_t now,
    bool& settled,
    std::string& error)
{
    settled = false;
    PaymasterStore store{wallet};
    PaymentSession session;
    PaymasterResult signed_result;
    ProviderCommitRecord candidate;
    if (!BuildProviderSignedCommitCandidate(store, attempt, now, session, signed_result, candidate, error)) return false;
    ProviderCommitRecord existing;
    // A committed attempt belongs to the ordinary commit conflict pass.
    if (store.GetProviderCommit(attempt.commit_key, existing)) return true;
    {
        LOCK(wallet.cs_wallet);
        const auto* known = wallet.GetWalletTx(candidate.final_txid);
        if (known && (wallet.GetTxDepthInMainChain(*known) > 0 || known->InMempool())) return true;
    }
    if (wallet.chain().isInStempool(candidate.final_txid)) return true;
    CMutableTransaction final_transaction;
    try {
        SpanReader stream{::PROTOCOL_VERSION, candidate.final_transaction};
        stream >> final_transaction;
        if (!stream.empty() || final_transaction.GetHash() != candidate.final_txid) {
            throw std::ios_base::failure("invalid provider-signed final");
        }
    } catch (const std::exception&) {
        error = "PAYMASTER_INVALID_PROVIDER_COMMIT";
        return false;
    }
    const auto proof = ObservePaymasterInputConflict(wallet, CTransaction{final_transaction}, attempt.provider_id,
        (HashWriter{} << candidate).GetHash(), now, error);
    if (!proof) {
        if (error == "PAYMASTER_CONFLICT_PROOF_NOT_SETTLED") error.clear();
        return error.empty();
    }
    CMutableTransaction validated;
    ProviderCommitRecord committed;
    if (!ValidateProviderSignedCommitAuthority(wallet, store, attempt, candidate, validated, error) ||
        !CommitProviderSignedCandidate(store, session, attempt, candidate, signed_result, committed, error)) {
        return false;
    }
    // A racing pass may have committed the same authority at another time.
    // The proof binds this candidate, so the commit conflict pass settles it.
    if ((HashWriter{} << committed).GetHash() != (HashWriter{} << candidate).GetHash()) return true;
    if (!store.SettleProviderConflict(committed, *proof, now, error)) return false;
    settled = true;
    return true;
}

bool ReconcilePaymasterProviderSignedConflicts(CWallet& wallet, int64_t now, size_t& closed, std::string& error)
{
    closed = 0;
    error.clear();
    {
        LOCK(wallet.cs_wallet);
        WalletBatch batch{wallet.GetDatabase()};
        ProviderIdentityRecord identity;
        const auto identity_status = batch.ReadPaymasterIdentityWithStatus(identity);
        if (identity_status == DatabaseReadStatus::NOT_FOUND) return true;
        if (identity_status != DatabaseReadStatus::FOUND) {
            error = "PAYMASTER_IDENTITY_DATABASE_READ";
            return false;
        }
        if (!CheckPaymasterProviderRestoreGuard(wallet, error)) return false;
    }
    std::vector<ProviderAttempt> attempts;
    bool wrapped{false};
    if (!PaymasterStore{wallet}.ListProviderSignedAttemptsWithoutCommit(
            attempts, PaymasterScan::PROVIDER_SIGNED_CONFLICTS, wrapped)) {
        error = "PAYMASTER_PROVIDER_SIGNED_ATTEMPT_DATABASE_READ";
        return false;
    }
    for (const ProviderAttempt& attempt : attempts) {
        bool settled{false};
        std::string attempt_error;
        // A damaged or not yet provable attempt stays protected. It must
        // neither stop independent closures nor stall other maintenance.
        if (!SettleDefeatedProviderSignedAttempt(wallet, attempt, now, settled, attempt_error)) {
            wallet.WalletLogPrintf("Paymaster provider-signed conflict closure deferred: %s\n", attempt_error);
            continue;
        }
        if (settled) ++closed;
    }
    return true;
}

std::optional<PaymasterInputConflictProof> VerifyPaymasterInputConflict(
    CWallet& wallet, const CTransaction& original, const uint256& provider,
    const uint256& authority, const PaymasterConflictClosure& record, std::string& error)
{
    error.clear();
    const auto invalid = [&]() -> std::optional<PaymasterInputConflictProof> {
        error = "PAYMASTER_CONFLICT_PROOF_INVALID";
        return std::nullopt;
    };
    if (record.version != PaymasterConflictClosure::CURRENT_VERSION ||
        record.genesis_hash != Params().GenesisBlock().GetHash() || record.provider_id != provider ||
        provider.IsNull() || authority.IsNull() || record.authority_hash != authority ||
        record.transaction_id != original.GetHash() || record.witness_hash != original.GetWitnessHash() ||
        record.closed_at <= 0 || record.original_transaction != CanonicalBytes(original) ||
        record.blocked_ancestors.size() > 256 ||
        GetSerializeSize(record, CLIENT_VERSION) > PaymasterConflictClosure::MAX_BYTES) return invalid();
    ConflictInclusion inclusion;
    if (!ValidatePaymasterConflictInclusion(record, inclusion, error)) return invalid();
    auto* node = wallet.chain().context();
    if (!node || !node->chainman) return invalid();
    LOCK(wallet.cs_wallet);
    LOCK(cs_main);
    const auto& chain = node->chainman->ActiveChain();
    const auto* index = node->chainman->m_blockman.LookupBlockIndex(inclusion.block_hash);
    if (!index || inclusion.transactions != index->nTx || !chain.Contains(index) || !chain.Tip() ||
        !wallet.HasLastBlockHeight() || wallet.GetLastBlockHash() != chain.Tip()->GetBlockHash() ||
        chain.Height() - index->nHeight + 1 < DEFAULT_REORG_SAFETY_DEPTH) {
        error = "PAYMASTER_CONFLICT_PROOF_NOT_SETTLED";
        return std::nullopt;
    }
    return PaymasterInputConflictProof{record, chain.Tip()->GetBlockHash(), inclusion};
}

bool PaymasterInputConflictProof::Recheck(CWallet& wallet, const CTransaction& original,
    const uint256& provider, const uint256& authority, std::string& error) const
{
    if (original.GetHash() != m_record.transaction_id || original.GetWitnessHash() != m_record.witness_hash ||
        provider != m_record.provider_id || authority != m_record.authority_hash) {
        error = "PAYMASTER_CONFLICT_PROOF_INVALID";
        return false;
    }
    return Recheck(wallet, error);
}

bool PaymasterInputConflictProof::Recheck(CWallet& wallet, std::string& error) const
{
    auto* node = wallet.chain().context();
    LOCK(wallet.cs_wallet);
    LOCK(cs_main);
    const auto* index = node && node->chainman ? node->chainman->m_blockman.LookupBlockIndex(m_block) : nullptr;
    if (!node || !node->chainman || !node->chainman->ActiveChain().Tip() ||
        node->chainman->ActiveChain().Tip()->GetBlockHash() != m_tip ||
        !wallet.HasLastBlockHeight() || wallet.GetLastBlockHash() != m_tip ||
        !index || index->nTx != m_transactions || !node->chainman->ActiveChain().Contains(index) ||
        node->chainman->ActiveChain().Height() - index->nHeight + 1 < DEFAULT_REORG_SAFETY_DEPTH) {
        error = "PAYMASTER_CONFLICT_CHAIN_CHANGED";
        return false;
    }
    error.clear();
    return true;
}

bool PaymasterConflictClosureIsAbsent(WalletBatch& batch, const uint256& txid, std::string& error)
{
    PaymasterConflictClosure closure;
    const auto status = batch.ReadPaymasterConflictClosureWithStatus(txid, closure);
    if (status == DatabaseReadStatus::NOT_FOUND) return true;
    error = status == DatabaseReadStatus::FOUND ? "PAYMASTER_TRANSACTION_CONFLICT_SETTLED" :
        status == DatabaseReadStatus::UNSUPPORTED_VERSION ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_CONFLICT_DATABASE_READ";
    return false;
}

bool ReadSettledPaymasterConflict(CWallet& wallet, WalletBatch& batch, const uint256& txid,
    const uint256& provider, const uint256& authority, bool& settled, std::string& error,
    std::optional<PaymasterInputConflictProof>* snapshot)
{
    error.clear();
    settled = false;
    PaymasterConflictClosure closure;
    const auto status = batch.ReadPaymasterConflictClosureWithStatus(txid, closure);
    if (status == DatabaseReadStatus::NOT_FOUND) return true;
    if (status != DatabaseReadStatus::FOUND) { error = "PAYMASTER_CONFLICT_DATABASE_READ"; return false; }
    CMutableTransaction original;
    try {
        SpanReader stream{::PROTOCOL_VERSION, closure.original_transaction};
        stream >> original;
        if (!stream.empty()) throw std::ios_base::failure("trailing original");
    } catch (const std::exception&) { error = "PAYMASTER_CONFLICT_PROOF_INVALID"; return false; }
    const auto proof = VerifyPaymasterInputConflict(wallet, CTransaction{original}, provider, authority, closure, error);
    settled = proof.has_value();
    if (snapshot) *snapshot = proof;
    return settled;
}

std::optional<PaymasterInputConflictProof> ObservePaymasterInputConflict(
    CWallet& wallet, const CTransaction& original, const uint256& provider,
    const uint256& authority, int64_t now, std::string& error)
{
    error.clear();
    LOCK(wallet.cs_wallet);
    auto* node = wallet.chain().context();
    if (!node || !node->chainman || now <= 0) { error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE"; return std::nullopt; }
    PaymasterConflictClosure saved;
    const auto status = WalletBatch{wallet.GetDatabase()}.ReadPaymasterConflictClosureWithStatus(original.GetHash(), saved);
    if (status == DatabaseReadStatus::FOUND) return VerifyPaymasterInputConflict(wallet, original, provider, authority, saved, error);
    if (status != DatabaseReadStatus::NOT_FOUND) { error = "PAYMASTER_CONFLICT_DATABASE_READ"; return std::nullopt; }
    {
        LOCK(cs_main);
        const auto* tip = node->chainman->ActiveChain().Tip();
        // A wallet without a processed block cannot prove it observed this tip.
        if (!tip || !wallet.HasLastBlockHeight() || wallet.GetLastBlockHeight() != tip->nHeight ||
            wallet.GetLastBlockHash() != tip->GetBlockHash()) {
            error = "PAYMASTER_CONFLICT_CHAIN_CHANGED";
            return std::nullopt;
        }
    }
    const auto make_proof = [&](const CBlock& block) -> std::optional<PaymasterInputConflictProof> {
        PaymasterConflictClosure record;
        record.genesis_hash = Params().GenesisBlock().GetHash();
        record.provider_id = provider;
        record.authority_hash = authority;
        record.closed_at = now;
        if (!BuildPaymasterConflictInclusion(block, original, record)) return std::nullopt;
        return VerifyPaymasterInputConflict(wallet, original, provider, authority, record, error);
    };
    const uint256 scan_key = (HashWriter{} << authority << original.GetHash() << original.GetWitnessHash()).GetHash();
    auto cursor = GetPaymasterConflictScanPosition(wallet.GetDatabase(), scan_key);
    size_t disk_blocks{0}, disk_bytes{0};
    // Indexed parents and full blocks share one conservative I/O allowance.
    // Reserve the maximum serialized block before a read, so even the last
    // valid block/transaction cannot exceed the byte budget.
    const auto can_read = [&] { return disk_blocks < 16 && disk_bytes + MAX_BLOCK_SERIALIZED_SIZE <= 8 * 1024 * 1024; };
    std::map<uint256, std::shared_ptr<CBlock>> blocks;
    const auto read_block = [&](const uint256& hash) -> std::shared_ptr<CBlock> {
        const auto cached = blocks.find(hash);
        if (cached != blocks.end()) return cached->second;
        if (!can_read()) return {};
        const CBlockIndex* index{nullptr};
        {
            LOCK(cs_main);
            index = node->chainman->m_blockman.LookupBlockIndex(hash);
            if (!index || !node->chainman->ActiveChain().Contains(index)) return {};
        }
        auto block = std::make_shared<CBlock>();
        if (!node->chainman->m_blockman.ReadBlockFromDisk(*block, *index)) {
            error = "PAYMASTER_CONFLICT_BLOCK_UNAVAILABLE";
            return {};
        }
        ++disk_blocks;
        disk_bytes += GetSerializeSize(*block, ::PROTOCOL_VERSION);
        blocks.emplace(hash, block);
        return block;
    };
    // A wallet conflict state is only a disk locator. Read the block and prove
    // the actual competing input; foreign spenders need not be in mapWallet.
    const auto* known = wallet.GetWalletTx(original.GetHash());
    if (known && known->tx && known->tx->GetWitnessHash() != original.GetWitnessHash()) {
        error = "PAYMASTER_CONFLICT_ORIGINAL_MISMATCH";
        return std::nullopt;
    }
    if (known && known->state<TxStateConflicted>()) {
        const auto* conflict = known->state<TxStateConflicted>();
        const auto block = read_block(conflict->conflicting_block_hash);
        if (block) {
            auto proof = make_proof(*block);
            if (proof || !error.empty()) return proof;
        }
        if (!error.empty()) return std::nullopt;
    }
    if (known && wallet.GetTxDepthInMainChain(*known) > 0) return std::nullopt;
    // A confirmed competitor may defeat an ancestor rather than a direct
    // input. Every hop proves an exact parent txid and existing output index;
    // a wallet conflict enum alone never substitutes for that dependency.
    std::set<uint256> visited{original.GetHash()};
    WalletBatch records{wallet.GetDatabase()};
    std::function<std::optional<PaymasterConflictClosure>(const CTransaction&, size_t)> ancestor_conflict;
    size_t examined{0};
    ancestor_conflict = [&](const CTransaction& child, size_t depth) -> std::optional<PaymasterConflictClosure> {
        if (depth >= 256) return std::nullopt;
        for (size_t i{0}; i < child.vin.size() && examined < 1024; ++i) {
            const auto& input = child.vin[(i + (depth == 0 ? cursor.next_input : 0)) % child.vin.size()];
            ++examined;
            PaymasterConflictClosure parent_record;
            const auto parent_status = records.ReadPaymasterConflictClosureWithStatus(input.prevout.hash, parent_record);
            if (parent_status != DatabaseReadStatus::FOUND && parent_status != DatabaseReadStatus::NOT_FOUND) {
                error = "PAYMASTER_CONFLICT_DATABASE_READ";
                return std::nullopt;
            }
            if (parent_status == DatabaseReadStatus::FOUND) {
                PaymasterConflictClosure extended;
                if (ExtendPaymasterConflictInclusion(child, parent_record, extended)) return extended;
            }
            const auto* parent = wallet.GetWalletTx(input.prevout.hash);
            if (!parent || !parent->tx || parent->tx->GetHash() != input.prevout.hash ||
                input.prevout.n >= parent->tx->vout.size() || wallet.GetTxDepthInMainChain(*parent) > 0 ||
                visited.size() >= 256 || !visited.insert(input.prevout.hash).second) continue;
            std::optional<PaymasterConflictClosure> proof;
            if (const auto* conflict = parent->state<TxStateConflicted>(); conflict && disk_blocks < 4) {
                const auto block = read_block(conflict->conflicting_block_hash);
                if (block && BuildPaymasterConflictInclusion(*block, *parent->tx, parent_record)) proof = parent_record;
                if (!error.empty()) return std::nullopt;
            }
            if (!proof) proof = ancestor_conflict(*parent->tx, depth + 1);
            if (!error.empty()) return std::nullopt;
            if (proof) {
                PaymasterConflictClosure extended;
                if (ExtendPaymasterConflictInclusion(child, *proof, extended)) return extended;
            }
        }
        return std::nullopt;
    };
    if (auto inherited = ancestor_conflict(original, 0)) {
        inherited->genesis_hash = Params().GenesisBlock().GetHash();
        inherited->provider_id = provider;
        inherited->authority_hash = authority;
        inherited->closed_at = std::max(now, inherited->closed_at);
        return VerifyPaymasterInputConflict(wallet, original, provider, authority, *inherited, error);
    }
    if (!error.empty()) return std::nullopt;
    if (!original.vin.empty()) cursor.next_input = (cursor.next_input + 1) % original.vin.size();
    {
        LOCK(cs_main);
        const auto& chain = node->chainman->ActiveChain();
        if (cursor.next_height < 0) cursor = {};
        if (cursor.next_height > 0) {
            const auto* previous = node->chainman->m_blockman.LookupBlockIndex(cursor.previous_block);
            if (!previous || previous->nHeight != cursor.next_height - 1) cursor = {};
            else if (!chain.Contains(previous)) {
                const auto* fork = chain.FindFork(previous);
                cursor.next_height = fork ? fork->nHeight + 1 : 0;
                cursor.previous_block = fork ? fork->GetBlockHash() : uint256{};
            }
        }
    }
    if (!cursor.anchored && cursor.next_height == 0 && g_txindex && !original.vin.empty()) {
        // A spend cannot precede the earliest creation of any exact input.
        // Use the minimum, never the newest parent's height: the competitor
        // may spend an older client input before another input was created.
        std::map<uint256, uint32_t> parents;
        for (const auto& input : original.vin) parents[input.prevout.hash] = std::max(parents[input.prevout.hash], input.prevout.n);
        bool unknown{parents.size() > 1024 || cursor.parent_blocks.size() > parents.size()};
        auto input = parents.begin();
        if (!unknown) std::advance(input, cursor.parent_blocks.size());
        while (!unknown && input != parents.end() && can_read()) {
            uint256 block_hash;
            CTransactionRef parent;
            ++disk_blocks;
            if (!g_txindex->FindTx(input->first, block_hash, parent) || !parent ||
                parent->GetHash() != input->first || input->second >= parent->vout.size()) {
                unknown = true;
                break;
            }
            disk_bytes += GetSerializeSize(*parent, ::PROTOCOL_VERSION);
            cursor.parent_blocks.push_back(block_hash);
            ++input;
        }
        if (!unknown && cursor.parent_blocks.size() != parents.size()) {
            if (!SetPaymasterConflictScanPosition(wallet.GetDatabase(), scan_key, cursor)) error = "PAYMASTER_CONFLICT_SCAN_WRITE";
            return std::nullopt;
        }
        if (!unknown) {
            LOCK(cs_main);
            const auto& chain = node->chainman->ActiveChain();
            int first = chain.Height() + 1;
            for (const auto& hash : cursor.parent_blocks) {
                const auto* parent = node->chainman->m_blockman.LookupBlockIndex(hash);
                if (!parent || !chain.Contains(parent)) { first = 0; break; }
                first = std::min(first, parent->nHeight);
            }
            cursor.next_height = first;
            cursor.previous_block = first > 0 ? chain[first - 1]->GetBlockHash() : uint256{};
        }
        cursor.anchored = true;
        cursor.parent_blocks.clear();
    }
    // Missing old anchors fall back to bounded history, never an absence-based
    // release. Pruned/unavailable history keeps the original authority protected.
    for (size_t count{0}; count < 16 && can_read(); ++count) {
        const CBlockIndex* index{nullptr};
        {
            LOCK(cs_main);
            const auto& chain = node->chainman->ActiveChain();
            if (cursor.next_height > chain.Height()) break;
            index = chain[cursor.next_height];
        }
        if (!index) { error = "PAYMASTER_CONFLICT_CHAIN_CHANGED"; return std::nullopt; }
        const auto block = read_block(index->GetBlockHash());
        if (!block) { if (!error.empty()) return std::nullopt; break; }
        auto proof = make_proof(*block);
        if (proof || !error.empty()) {
            if (!SetPaymasterConflictScanPosition(wallet.GetDatabase(), scan_key, cursor)) error = "PAYMASTER_CONFLICT_SCAN_WRITE";
            return proof;
        }
        {
            LOCK(cs_main);
            const auto& chain = node->chainman->ActiveChain();
            if (!chain.Contains(index)) { error = "PAYMASTER_CONFLICT_CHAIN_CHANGED"; return std::nullopt; }
        }
        ++cursor.next_height;
        cursor.previous_block = block->GetHash();
    }
    if (!SetPaymasterConflictScanPosition(wallet.GetDatabase(), scan_key, cursor)) error = "PAYMASTER_CONFLICT_SCAN_WRITE";
    return std::nullopt;
}

bool ReconcilePaymasterProviderConflicts(CWallet& wallet, int64_t now, size_t& closed, std::string& error)
{
    closed = 0;
    error.clear();
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ProviderIdentityRecord identity;
    const auto identity_status = batch.ReadPaymasterIdentityWithStatus(identity);
    if (identity_status == DatabaseReadStatus::NOT_FOUND) return true;
    if (identity_status != DatabaseReadStatus::FOUND || !CheckPaymasterProviderRestoreGuard(wallet, error)) return false;
    PaymasterScanPage page{wallet.GetDatabase(), PaymasterScan::PROVIDER_CONFLICTS};
    std::vector<ProviderCommitRecord> commits;
    uint256 next;
    if (!batch.ListPaymasterProviderCommitsPage(page.after.record, commits, next)) { error = "PAYMASTER_PROVIDER_COMMIT_DATABASE_READ"; return false; }
    for (const auto& commit : commits) {
        if (commit.provider_id != identity.provider_id) { error = "PAYMASTER_PROVIDER_COMMIT_IDENTITY_CONFLICT"; return false; }
        PaymasterConflictClosure closure;
        const auto closure_status = batch.ReadPaymasterConflictClosureWithStatus(commit.final_txid, closure);
        if (closure_status != DatabaseReadStatus::FOUND && closure_status != DatabaseReadStatus::NOT_FOUND) {
            error = "PAYMASTER_CONFLICT_DATABASE_READ";
            return false;
        }
        if (closure_status == DatabaseReadStatus::FOUND) {
            bool settled{false};
            if (!ReadSettledPaymasterConflict(wallet, batch, commit.final_txid, commit.provider_id,
                    (HashWriter{} << commit).GetHash(), settled, error) || !settled) return false;
            continue;
        }
        const auto* known = wallet.GetWalletTx(commit.final_txid);
        if (known && (wallet.GetTxDepthInMainChain(*known) > 0 || known->InMempool() || wallet.chain().isInStempool(commit.final_txid))) continue;
        CMutableTransaction decoded;
        try {
            SpanReader stream{::PROTOCOL_VERSION, commit.final_transaction};
            stream >> decoded;
            if (!stream.empty() || decoded.GetHash() != commit.final_txid ||
                Hash(commit.final_transaction) != commit.raw_transaction_hash) throw std::ios_base::failure("invalid commit");
        } catch (const std::exception&) { error = "PAYMASTER_INVALID_PROVIDER_COMMIT"; return false; }
        const auto proof = ObservePaymasterInputConflict(wallet, CTransaction{decoded}, commit.provider_id,
            (HashWriter{} << commit).GetHash(), now, error);
        if (!proof && error == "PAYMASTER_CONFLICT_PROOF_NOT_SETTLED") error.clear();
        if (!error.empty()) return false;
        if (proof) {
            page.Complete(commit.commit_key); // A dependent unresolved commit must not starve independent work.
            if (!PaymasterStore{wallet}.SettleProviderConflict(commit, *proof, now, error)) return false;
            ++closed;
        }
        // At most one historical disk scan per tick, across this whole wallet.
        // Completed immutable records above are cheap bounded point reads.
        page.Complete(commit.commit_key);
        return true;
    }
    page.Complete(next);
    return true;
}

DurablePaymasterCommitRecovery RecoverDurablePaymasterCommit(
    CWallet& wallet,
    const ProviderCommitRecord& commit,
    int64_t now,
    ExactFinalBroadcastMode broadcast_mode)
{
    DurablePaymasterCommitRecovery result;
    if (now <= 0) {
        result.error = "PAYMASTER_INVALID_RECOVERY_TIME";
        return result;
    }

    PaymasterStore store{wallet};
    {
        LOCK(wallet.cs_wallet);
        WalletBatch batch{wallet.GetDatabase()};
        if (!PaymasterConflictClosureIsAbsent(batch, commit.final_txid, result.error)) return result;
    }
    ProviderAttempt attempt;
    // A wall-clock rollback cannot revoke an already durable signature.
    const int64_t recovery_now = std::max(now, commit.committed_at);
    CMutableTransaction decoded;
    if (store.GetAttemptByTemplateCommitment(commit.template_commitment,
                                             attempt)) {
        if (!ValidateProviderCommitForExecution(
                attempt, commit, recovery_now, decoded, result.error)) {
            return result;
        }
        if (!store.ValidateProviderBudgetAuthorization(
                attempt, BudgetReservationState::SPENT,
                /*allow_historical_policy=*/true, result.error)) {
            return result;
        }
        if (attempt.provider_manifest.manifest_id.IsNull() ||
            !ValidateProviderAuthorizationOwnership(
                wallet, attempt.provider_manifest, result.error)) {
            if (result.error.empty()) {
                result.error = "PAYMASTER_PROVIDER_AUTH_MANIFEST_REQUIRED";
            }
            return result;
        }
    } else {
        // Alternative-provider recoveries deliberately do not create an
        // ordinary ProviderAttempt. Their final record is nevertheless a
        // complete, immutable authority artifact and is indexed by the same
        // durable provider commit.
        AlternativeRecoveryRecord alternative;
        if (!store.GetProviderAlternativeRecoveryByCommit(
                commit, alternative, result.error)) {
            return result;
        }
        try {
            SpanReader stream{::PROTOCOL_VERSION, commit.final_transaction};
            stream >> decoded;
            if (!stream.empty()) {
                throw std::ios_base::failure(
                    "trailing alternative recovery transaction data");
            }
        } catch (const std::ios_base::failure&) {
            result.error = "PAYMASTER_INVALID_PROVIDER_RECOVERY_COMMIT";
            return result;
        }

        const CTransaction exact_final{decoded};
        const CTransactionRef exact_final_ref = MakeTransactionRef(decoded);
        ExactFinalTransactionPreflight authority_preflight;
        if (!PreflightExactPaymasterFinalTransaction(
                wallet, exact_final_ref, ExactFinalTxIndexMode::NONBLOCKING,
                authority_preflight, result.error)) {
            return result;
        }
        const auto* final_proof = authority_preflight.final_proof ? &*authority_preflight.final_proof : nullptr;
        node::NodeContext* node = wallet.chain().context();
        if (!node || !node->chainman ||
            alternative.recovery_response.created_at <= 0 ||
            alternative.recovery_response.expires_at <=
                alternative.recovery_response.created_at ||
            commit.committed_at < alternative.recovery_response.created_at ||
            commit.committed_at >= alternative.recovery_response.expires_at) {
            result.error = "PAYMASTER_INVALID_PROVIDER_RECOVERY_AUTHORITY_TIME";
            return result;
        }
        const int64_t authorization_time = commit.committed_at;

        AlternativeRecoveryParameters parameters;
        AlternativeRecoveryTemplate trusted;
        PartiallySignedTransaction unsigned_psbt;
        if (!BuildAlternativeRecoveryParametersFromRecord(
                wallet, alternative, parameters, result.error) ||
            !ValidateAuthorizedAlternativeRecoveryResponseTemplateAgainstChainstate(
                alternative.recovery_response,
                alternative.recovery_request,
                alternative.recovery_provider_identity_key, parameters,
                Params(), *node->chainman, authorization_time, recovery_now,
                final_proof, trusted, unsigned_psbt, result.error)) {
            return result;
        }

        AlternativeRecoverySubmit submit;
        submit.genesis_hash = parameters.genesis_hash;
        submit.request_id = alternative.request_id;
        submit.session_id = alternative.session_id;
        submit.recovery_id = alternative.recovery_id;
        submit.recovery_provider_id = alternative.recovery_provider_id;
        submit.recovery_request_hash = alternative.recovery_request_hash;
        submit.recovery_commit_key =
            alternative.recovery_response.recovery_commit_key;
        submit.template_commitment =
            alternative.recovery_response.manifest.template_commitment;
        submit.user_psbt = alternative.user_signed_psbt;
        PartiallySignedTransaction user_psbt;
        if (!ValidateAuthorizedAlternativeRecoverySubmitAgainstChainstate(
                submit, alternative.recovery_response, trusted, parameters,
                Params(), *node->chainman, authorization_time, recovery_now,
                final_proof, user_psbt, result.error)) {
            return result;
        }

        AlternativeRecoveryResultMessage result_message;
        result_message.request_id = alternative.request_id;
        result_message.session_id = alternative.session_id;
        result_message.recovery_id = alternative.recovery_id;
        result_message.recovery_request_hash =
            alternative.recovery_request_hash;
        result_message.result = alternative.signed_result;
        if (!ValidateDurableAlternativeRecoveryResultAgainstChainstate(
                result_message, alternative.recovery_response,
                alternative.recovery_provider_identity_key, 1, trusted,
                parameters, Params(), *node->chainman, authorization_time,
                std::max(recovery_now,
                         alternative.signed_result.updated_at),
                final_proof, result.error)) {
            return result;
        }
    }

    const CTransactionRef transaction = MakeTransactionRef(decoded);
    ExactFinalTransactionPreflight preflight;
    if (!PreflightExactPaymasterFinalTransaction(
            wallet, transaction, ExactFinalTxIndexMode::NONBLOCKING,
            preflight, result.error)) {
        return result;
    }

    if (!ApplyExactPaymasterFinalObservation(
            wallet, transaction, preflight, result.error)) {
        return result;
    }

    // Close the preflight-to-wallet race before deciding whether a broadcast
    // is needed. A reorg can turn CONFIRMED into NONE, while a peer can move
    // NONE into an exact pool entry.
    ExactFinalTransactionPreflight observed;
    if (!PreflightExactPaymasterFinalTransaction(
            wallet, transaction, ExactFinalTxIndexMode::NONBLOCKING,
            observed, result.error) ||
        !ApplyExactPaymasterFinalObservation(
            wallet, transaction, observed, result.error)) {
        return result;
    }
    if (observed.presence == ExactFinalTransactionPresence::CONFIRMED) {
        if (!ReconcileDurableFinalObservation(
                store, transaction, observed, recovery_now, result.error)) {
            return result;
        }
        result.broadcast = true;
        result.already_confirmed = true;
        return result;
    }
    if ((observed.presence == ExactFinalTransactionPresence::MEMPOOL ||
         observed.presence == ExactFinalTransactionPresence::STEMPOOL) &&
        (broadcast_mode != ExactFinalBroadcastMode::RELAY || !ExactFinalRelayIsEnabled(wallet))) {
        if (!ReconcileDurableFinalObservation(
                store, transaction, observed, recovery_now, result.error)) {
            return result;
        }
        result.broadcast = true;
        return result;
    }

    node::NodeContext* node = wallet.chain().context();
    if (!node) {
        result.error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE";
        return result;
    }
    const TransactionError broadcast = BroadcastExactDurableTransaction(
        wallet, *node, transaction, result.error, broadcast_mode);
    result.already_confirmed =
        broadcast == TransactionError::ALREADY_IN_CHAIN;
    result.broadcast = broadcast == TransactionError::OK ||
                       result.already_confirmed;
    if (result.broadcast) {
        observed = {};
        std::string observed_error;
        if (!PreflightExactPaymasterFinalTransaction(
                wallet, transaction, ExactFinalTxIndexMode::NONBLOCKING,
                observed, observed_error)) {
            result.error = std::move(observed_error);
            result.broadcast = false;
            return result;
        }
        if (!ApplyExactPaymasterFinalObservation(
                wallet, transaction, observed,
                result.error) ||
            !ReconcileDurableFinalObservation(
                store, transaction, observed, recovery_now, result.error)) {
            result.broadcast = false;
            return result;
        }
        result.already_confirmed =
            observed.presence == ExactFinalTransactionPresence::CONFIRMED;
    }
    return result;
}

DurablePaymasterRecoveryReport RecoverDurablePaymasterCommits(
    CWallet& wallet,
    int64_t now)
{
    return RecoverDurablePaymasterCommits(wallet, now, false);
}

DurablePaymasterRecoveryReport RecoverDurablePaymasterCommits(
    CWallet& wallet, int64_t now, bool bounded,
    ExactFinalBroadcastMode broadcast_mode)
{
    LOG_TIME_MILLIS_WITH_CATEGORY("Paymaster durable transaction recovery", BCLog::BENCH);
    DurablePaymasterRecoveryReport report;
    PaymasterStore store{wallet};
    const bool relay_scan = bounded && broadcast_mode == ExactFinalBroadcastMode::RELAY;
    if (relay_scan) BeginPaymasterRelayRound(wallet.GetDatabase());
    auto round = GetPaymasterRelayRound(wallet.GetDatabase());
    bool wrapped{false};
    std::vector<ProviderCommitRecord> commits;
    if (!relay_scan || !round.provider_commits_complete) {
        if (!store.ListProviderCommits(commits, bounded, relay_scan, wrapped)) {
            report.errors.emplace_back("PAYMASTER_COMMIT_DATABASE_READ");
            commits.clear();
        } else if (relay_scan) round.provider_commits_complete = wrapped;
    }
    std::vector<ProviderAttempt> provider_signed_attempts;
    if (!relay_scan || !round.signed_attempts_complete) {
        if (!store.ListProviderSignedAttemptsWithoutCommit(provider_signed_attempts, bounded, relay_scan, wrapped)) {
            report.errors.emplace_back("PAYMASTER_PROVIDER_SIGNED_ATTEMPT_DATABASE_READ");
            provider_signed_attempts.clear();
        } else if (relay_scan) round.signed_attempts_complete = wrapped;
    }
    std::set<uint256> provider_txids;
    report.candidates = commits.size() + provider_signed_attempts.size();
    for (const ProviderCommitRecord& commit : commits) {
        provider_txids.insert(commit.final_txid);
        DurablePaymasterCommitRecovery recovered =
            RecoverDurablePaymasterCommit(wallet, commit, now, broadcast_mode);
        if (recovered.broadcast) ++report.recovered;
        if (recovered.already_confirmed) ++report.already_confirmed;
        if (!recovered.error.empty()) {
            report.errors.push_back(std::move(recovered.error));
        }
    }
    for (const ProviderAttempt& attempt : provider_signed_attempts) {
        ProviderCommitRecord promoted;
        std::string promotion_error;
        if (!PromoteProviderSignedAttempt(
                wallet, attempt, now, promoted, promotion_error)) {
            report.errors.push_back(
                promotion_error.empty() ? "PAYMASTER_PROVIDER_SIGNED_PROMOTION_FAILED" : std::move(promotion_error));
            continue;
        }
        provider_txids.insert(promoted.final_txid);
        DurablePaymasterCommitRecovery recovered =
            RecoverDurablePaymasterCommit(wallet, promoted, now, broadcast_mode);
        if (recovered.broadcast) ++report.recovered;
        if (recovered.already_confirmed) ++report.already_confirmed;
        if (!recovered.error.empty()) {
            report.errors.push_back(std::move(recovered.error));
        }
    }

    std::vector<CTransactionRef> client_finals;
    std::string list_error;
    if (!relay_scan || !round.client_finals_complete) {
        if (!store.ListClientDurableFinalTransactions(client_finals, list_error, bounded, relay_scan, wrapped)) {
            report.errors.push_back(list_error.empty() ? "PAYMASTER_CLIENT_FINAL_DATABASE_READ" : std::move(list_error));
            client_finals.clear();
        } else if (relay_scan) round.client_finals_complete = wrapped;
    }
    for (const CTransactionRef& transaction : client_finals) {
        if (!transaction || provider_txids.count(transaction->GetHash()) != 0) {
            continue;
        }
        ++report.candidates;
        bool already_confirmed{false};
        try {
            const auto* node = wallet.chain().context();
            const auto execution = paymaster_app::ExecuteDurableClientFinal(
                wallet, transaction->GetHash(), now, node ? node->paymaster.get() : nullptr,
                ExactFinalTxIndexMode::NONBLOCKING, broadcast_mode);
            already_confirmed = execution.already_confirmed;
        } catch (const ApplicationError& failure) {
            report.errors.push_back(failure.what());
            continue;
        }
        ++report.recovered;
        if (already_confirmed) ++report.already_confirmed;
    }
    if (relay_scan) SetPaymasterRelayRound(wallet.GetDatabase(), round);
    return report;
}

bool SetPaymasterProviderPolicy(CWallet& wallet,
                                const ProviderPolicy& policy,
                                int64_t now,
                                std::string& error)
{
    error.clear();
    if (!CheckNewSponsorshipScope(policy.sponsorship_scope, error)) return false;
    LOCK(wallet.cs_wallet);
    if (!CheckPaymasterProviderWallet(wallet, error)) return false;
    if (!ValidateProviderPolicy(policy, error)) return false;
    ProviderIdentityRecord identity;
    WalletBatch batch{wallet.GetDatabase()};
    if (!batch.ReadPaymasterIdentity(identity)) {
        error = "PAYMASTER_IDENTITY_NOT_FOUND";
        return false;
    }
    if (now <= 0) {
        error = "PAYMASTER_INVALID_TIME";
        return false;
    }
    ProviderSafetyPolicy safety_policy;
    const auto safety_status = batch.ReadPaymasterProviderSafetyPolicyWithStatus(safety_policy);
    if (safety_status != DatabaseReadStatus::FOUND && safety_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_INVALID_SAFETY_POLICY";
        return false;
    }
    if (safety_status == DatabaseReadStatus::FOUND) {
        // Keep the currently readable policy/safety pair readable: all
        // candidate-policy validation must finish before either DB write.
        std::string safety_error;
        if (!ValidateProviderSafetyPolicy(safety_policy, policy,
                                          safety_error)) {
            error = "PAYMASTER_PROVIDER_SAFETY_POLICY_CONFLICT";
            return false;
        }
    }
    ProviderSettings settings;
    const auto settings_status = batch.ReadPaymasterSettingsWithStatus(settings);
    if (settings_status != DatabaseReadStatus::FOUND && settings_status != DatabaseReadStatus::NOT_FOUND) {
        error = PersistedVersionError(
            "ProviderSettings", settings.version,
            ProviderSettings::CURRENT_VERSION,
            "PAYMASTER_INVALID_PROVIDER_SETTINGS");
        return false;
    }
    ProviderPolicy previous_policy;
    const bool policy_changed =
        !batch.ReadPaymasterPolicy(previous_policy) ||
        GetProviderPolicyHash(previous_policy) != GetProviderPolicyHash(policy);
    settings.policy_hash = GetProviderPolicyHash(policy);
    settings.updated_at = now;
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterPolicy(policy) ||
        !batch.WritePaymasterSettings(settings) ||
        (policy_changed &&
         !WritePaymasterProviderBackupReminder(batch, identity, now, error))) {
        return Abort(batch, error);
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool SetPaymasterProviderEnabled(CWallet& wallet, bool enabled, int64_t now, std::string& error)
{
    error.clear();
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ProviderSettings settings;
    if (!batch.ReadPaymasterSettings(settings) &&
        batch.HasPaymasterSettings()) {
        error = PersistedVersionError(
            "ProviderSettings", settings.version,
            ProviderSettings::CURRENT_VERSION,
            "PAYMASTER_INVALID_PROVIDER_SETTINGS");
        return false;
    }
    ProviderIdentityRecord identity;
    const bool have_identity = batch.ReadPaymasterIdentity(identity);
    if (enabled) {
        if (!CheckPaymasterProviderWallet(wallet, error)) return false;
        ProviderPolicy policy;
        if (!have_identity) {
            error = "PAYMASTER_IDENTITY_NOT_FOUND";
            return false;
        }
        if (!batch.ReadPaymasterPolicy(policy)) {
            error = "PAYMASTER_POLICY_NOT_FOUND";
            return false;
        }
        ProviderSafetyPolicy safety;
        ProviderBudgetLedger ledger;
        if (!batch.ReadPaymasterProviderSafetyPolicy(safety)) {
            error = batch.HasPaymasterProviderSafetyPolicy() ? "PAYMASTER_INVALID_SAFETY_POLICY" : "PAYMASTER_SAFETY_POLICY_NOT_FOUND";
            return false;
        }
        if (!batch.ReadPaymasterProviderBudgetLedger(ledger)) {
            error = batch.HasPaymasterProviderBudgetLedger() ? "PAYMASTER_INVALID_PROVIDER_BUDGET_LEDGER" : "PAYMASTER_PROVIDER_BUDGET_LEDGER_NOT_FOUND";
            return false;
        }
        const uint256 policy_hash = GetProviderPolicyHash(policy);
        if (settings.policy_hash != policy_hash) {
            error = "PAYMASTER_POLICY_BINDING_MISMATCH";
            return false;
        }
    }
    if (now <= 0) {
        error = "PAYMASTER_INVALID_TIME";
        return false;
    }
    const bool settings_changed = settings.enabled != enabled;
    settings.enabled = enabled;
    settings.updated_at = now;
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterSettings(settings) ||
        (settings_changed && have_identity &&
         !WritePaymasterProviderBackupReminder(batch, identity, now, error))) {
        return Abort(batch, error);
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool PausePaymasterProvider(CWallet& wallet, bool pause_setup, int64_t now, std::string& error)
{
    error.clear();
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ProviderSettings settings;
    if (!batch.ReadPaymasterSettings(settings)) {
        error = batch.HasPaymasterSettings() ? "PAYMASTER_INVALID_PROVIDER_SETTINGS" : "PAYMASTER_PROVIDER_SETTINGS_NOT_FOUND";
        return false;
    }
    if (now <= 0) {
        error = "PAYMASTER_INVALID_TIME";
        return false;
    }
    const bool changed = settings.autostart || (pause_setup && settings.enabled);
    settings.autostart = false;
    if (pause_setup) settings.enabled = false;
    settings.updated_at = now;
    ProviderIdentityRecord identity;
    const bool have_identity = batch.ReadPaymasterIdentity(identity);
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterSettings(settings) ||
        (changed && have_identity && !WritePaymasterProviderBackupReminder(batch, identity, now, error))) return Abort(batch, error);
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool SetPaymasterProviderRuntimeSettings(CWallet& wallet,
                                         ProviderOperationMode operation_mode,
                                         bool autostart,
                                         int64_t now,
                                         std::string& error)
{
    error.clear();
    if (static_cast<uint8_t>(operation_mode) >
            static_cast<uint8_t>(ProviderOperationMode::MANUAL)) {
        error = "PAYMASTER_INVALID_OPERATION_MODE";
        return false;
    }
    if (now <= 0) {
        error = "PAYMASTER_INVALID_TIME";
        return false;
    }

    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ProviderSettings settings;
    if (!batch.ReadPaymasterSettings(settings)) {
        error = batch.HasPaymasterSettings()
                    ? PersistedVersionError(
                          "ProviderSettings", settings.version,
                          ProviderSettings::CURRENT_VERSION,
                          "PAYMASTER_INVALID_PROVIDER_SETTINGS")
                    : "PAYMASTER_PROVIDER_SETTINGS_NOT_FOUND";
        return false;
    }
    ProviderIdentityRecord identity;
    const bool have_identity = batch.ReadPaymasterIdentity(identity);
    const bool settings_changed =
        settings.operation_mode != operation_mode ||
        settings.autostart != autostart;
    settings.version = ProviderSettings::CURRENT_VERSION;
    settings.operation_mode = operation_mode;
    settings.autostart = autostart;
    settings.updated_at = now;
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterSettings(settings) ||
        (settings_changed && have_identity &&
         !WritePaymasterProviderBackupReminder(batch, identity, now, error))) {
        return Abort(batch, error);
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool GetPaymasterProviderPolicy(const CWallet& wallet, ProviderPolicy& policy)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterPolicy(policy);
}

bool GetPaymasterProviderSettings(const CWallet& wallet, ProviderSettings& settings)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterSettings(settings);
}

DatabaseReadStatus PaymasterPolicyLedgerStatus(DatabaseReadStatus policy, DatabaseReadStatus ledger,
                                               bool allow_existing_setup_history)
{
    if (policy == DatabaseReadStatus::UNSUPPORTED_VERSION || ledger == DatabaseReadStatus::UNSUPPORTED_VERSION) return DatabaseReadStatus::UNSUPPORTED_VERSION;
    // Finite setup can establish maintenance history before recurring policy.
    // Preserve that history on first policy enrollment; never initialize over it.
    if (ledger == DatabaseReadStatus::FOUND &&
        (policy == DatabaseReadStatus::FOUND ||
         (allow_existing_setup_history && policy == DatabaseReadStatus::NOT_FOUND))) return DatabaseReadStatus::FOUND;
    if (policy == DatabaseReadStatus::NOT_FOUND && ledger == DatabaseReadStatus::NOT_FOUND) return DatabaseReadStatus::NOT_FOUND;
    return DatabaseReadStatus::READ_ERROR;
}

DatabaseReadStatus ReadPaymasterMaintenanceState(WalletBatch& batch,
    ProviderLiquidityPolicy& policy, ProviderMaintenanceLedger& ledger)
{
    const auto policy_status = batch.ReadPaymasterLiquidityPolicyWithStatus(policy);
    const auto ledger_status = batch.ReadPaymasterMaintenanceLedgerWithStatus(ledger);
    return PaymasterPolicyLedgerStatus(policy_status, ledger_status, /*allow_existing_setup_history=*/true);
}

bool SetPaymasterProviderSafetyPolicy(CWallet& wallet,
                                      const ProviderSafetyPolicy& policy,
                                      int64_t now,
                                      std::string& error)
{
    error.clear();
    if (now <= 0) {
        error = "PAYMASTER_INVALID_TIME";
        return false;
    }
    LOCK(wallet.cs_wallet);
    if (!CheckPaymasterProviderWallet(wallet, error)) return false;

    WalletBatch batch{wallet.GetDatabase()};
    ProviderIdentityRecord identity;
    if (!batch.ReadPaymasterIdentity(identity)) {
        error = "PAYMASTER_IDENTITY_NOT_FOUND";
        return false;
    }
    ProviderPolicy advertised;
    if (!batch.ReadPaymasterPolicy(advertised)) {
        error = "PAYMASTER_POLICY_NOT_FOUND";
        return false;
    }
    ProviderBudgetLedger ledger;
    const auto ledger_status = batch.ReadPaymasterProviderBudgetLedgerWithStatus(ledger);
    ProviderSafetyPolicy previous_policy;
    const auto previous_status = batch.ReadPaymasterProviderSafetyPolicyWithStatus(previous_policy);
    const auto pair_status = PaymasterPolicyLedgerStatus(previous_status, ledger_status);
    if (pair_status != DatabaseReadStatus::FOUND && pair_status != DatabaseReadStatus::NOT_FOUND) {
        error = previous_status != DatabaseReadStatus::FOUND && previous_status != DatabaseReadStatus::NOT_FOUND
            ? "PAYMASTER_INVALID_SAFETY_POLICY" : "PAYMASTER_INVALID_PROVIDER_BUDGET_LEDGER";
        return false;
    }
    if (ledger_status == DatabaseReadStatus::NOT_FOUND) {
        ledger.recipient_bucket_secret = GetRandHash();
    }
    const int64_t effective_now = std::max(now, ledger.accounting_time_high_water);
    ledger.accounting_time_high_water = effective_now;

    ProviderSafetyPolicy persisted{policy};
    persisted.updated_at = effective_now;
    if (!ValidateProviderSafetyPolicy(persisted, advertised, error)) return false;
    const bool had_previous_policy = previous_status == DatabaseReadStatus::FOUND;
    if (had_previous_policy) previous_policy.updated_at = persisted.updated_at;
    const bool policy_changed = !had_previous_policy ||
        GetProviderSafetyPolicyHash(previous_policy) !=
            GetProviderSafetyPolicyHash(persisted);
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterProviderSafetyPolicy(persisted) ||
        !batch.WritePaymasterProviderBudgetLedger(ledger) ||
        (policy_changed && !WritePaymasterProviderBackupReminder(
                               batch, identity, effective_now, error))) {
        return Abort(batch, error);
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool GetPaymasterProviderSafetyPolicy(const CWallet& wallet,
                                      ProviderSafetyPolicy& policy)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterProviderSafetyPolicy(policy);
}

bool GetPaymasterProviderBudgetLedger(const CWallet& wallet,
                                      ProviderBudgetLedger& ledger)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterProviderBudgetLedger(ledger);
}

bool SetPaymasterProviderLiquidityPolicy(
    CWallet& wallet,
    const ProviderLiquidityPolicy& policy,
    int64_t now,
    std::string& error)
{
    error.clear();
    if (now <= 0 || policy.updated_at != now ||
        !ValidateProviderLiquidityPolicy(policy, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_LIQUIDITY_POLICY";
        return false;
    }
    LOCK(wallet.cs_wallet);
    if (!CheckPaymasterProviderWallet(wallet, error)) return false;
    WalletBatch batch{wallet.GetDatabase()};
    ProviderIdentityRecord identity;
    if (!batch.ReadPaymasterIdentity(identity)) {
        error = "PAYMASTER_IDENTITY_NOT_FOUND";
        return false;
    }
    ProviderPolicy advertised;
    if (!batch.ReadPaymasterPolicy(advertised)) {
        error = "PAYMASTER_POLICY_NOT_FOUND";
        return false;
    }
    ProviderMaintenanceLedger ledger;
    ProviderLiquidityPolicy previous_policy;
    const auto ledger_status = ReadPaymasterMaintenanceState(batch, previous_policy, ledger);
    if (ledger_status != DatabaseReadStatus::FOUND && ledger_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_INVALID_MAINTENANCE_LEDGER";
        return false;
    }
    // New targets must be complete for the advertised offer. RELEASE_SLOT may
    // have stored a USER_PAID offer without operational carriers; editing other
    // settings keeps exactly those released carrier targets, never new ones.
    const bool user_paid = PolicyAllowsFundingModel(advertised, FundingModel::USER_PAID);
    const bool keeps_released_carriers = user_paid && previous_policy.updated_at > 0 &&
        previous_policy.target_admission_carriers >= REQUIRED_ADMISSION_SLOTS &&
        policy.target_admission_carriers == previous_policy.target_admission_carriers &&
        policy.target_operational_carriers == previous_policy.target_operational_carriers;
    if (!keeps_released_carriers &&
        !CheckProviderTargets(ProviderLiquidityTargets(policy), user_paid,
                              ProviderTargetRule::CONFIGURATION, error)) {
        return false;
    }
    if (ledger_status == DatabaseReadStatus::NOT_FOUND) {
        ledger.accounting_time_high_water = now;
    }
    if (!ValidateProviderMaintenanceLedger(ledger, error)) return false;
    ledger.accounting_time_high_water = std::max(
        ledger.accounting_time_high_water, now);
    const bool had_previous_policy = previous_policy.updated_at > 0;
    if (had_previous_policy) previous_policy.updated_at = policy.updated_at;
    const bool policy_changed = !had_previous_policy ||
        GetProviderLiquidityPolicyStorageHash(previous_policy) !=
            GetProviderLiquidityPolicyStorageHash(policy);
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterLiquidityPolicy(policy) ||
        !batch.WritePaymasterMaintenanceLedger(ledger) ||
        (policy_changed &&
         !WritePaymasterProviderBackupReminder(batch, identity, now, error))) {
        batch.TxnAbort();
        if (error.empty()) error = "PAYMASTER_DATABASE_WRITE";
        return false;
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool GetPaymasterProviderLiquidityPolicy(
    const CWallet& wallet,
    ProviderLiquidityPolicy& policy)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterLiquidityPolicy(policy);
}

bool GetPaymasterProviderMaintenanceLedger(
    const CWallet& wallet,
    ProviderMaintenanceLedger& ledger)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterMaintenanceLedger(ledger);
}

bool SetPaymasterClientSafetyPolicy(CWallet& wallet,
                                    const ClientSafetyPolicy& policy,
                                    int64_t now,
                                    std::string& error)
{
    error.clear();
    if (now <= 0) {
        error = "PAYMASTER_INVALID_TIME";
        return false;
    }
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ClientFeeLedger ledger;
    const auto ledger_status = batch.ReadPaymasterClientFeeLedgerWithStatus(ledger);
    ClientSafetyPolicy previous;
    const auto previous_status = batch.ReadPaymasterClientSafetyPolicyWithStatus(previous);
    const auto pair_status = PaymasterPolicyLedgerStatus(previous_status, ledger_status);
    if (pair_status != DatabaseReadStatus::FOUND && pair_status != DatabaseReadStatus::NOT_FOUND) {
        error = previous_status != DatabaseReadStatus::FOUND && previous_status != DatabaseReadStatus::NOT_FOUND
            ? "PAYMASTER_INVALID_CLIENT_SAFETY_POLICY" : "PAYMASTER_INVALID_CLIENT_FEE_LEDGER";
        return false;
    }
    if (ledger_status == DatabaseReadStatus::NOT_FOUND) {
        ledger.accounting_time_high_water = now;
    }
    const int64_t effective_now =
        std::max(now, ledger.accounting_time_high_water);
    ledger.accounting_time_high_water = effective_now;

    ClientSafetyPolicy persisted{policy};
    persisted.updated_at = effective_now;
    if (!ValidateClientSafetyPolicy(persisted, error)) return false;
    // Older RPC callers updating absolute limits must not remove a percentage cap.
    if (persisted.maximum_service_fee_bps < 0) {
        persisted.maximum_service_fee_bps = previous.maximum_service_fee_bps;
    }
    persisted.version = ClientSafetyPolicy::CURRENT_VERSION;
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterClientSafetyPolicy(persisted) ||
        !batch.WritePaymasterClientFeeLedger(ledger)) {
        return Abort(batch, error);
    }
    if (!batch.TxnCommit()) {
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool CaptureClientFeeBudget(const CWallet& wallet, int64_t now,
                            ClientFeeBudgetSnapshot& snapshot, std::string& error)
{
    LOCK(wallet.cs_wallet);
    snapshot = {};
    error.clear();
    WalletBatch batch{wallet.GetDatabase()};
    ClientFeeBudgetSnapshot result;
    ClientFeeLedger ledger;
    const auto policy_status = batch.ReadPaymasterClientSafetyPolicyWithStatus(result.policy);
    const auto ledger_status = batch.ReadPaymasterClientFeeLedgerWithStatus(ledger);
    const auto pair_status = PaymasterPolicyLedgerStatus(policy_status, ledger_status);
    if (pair_status != DatabaseReadStatus::FOUND && pair_status != DatabaseReadStatus::NOT_FOUND) {
        error = policy_status == DatabaseReadStatus::UNSUPPORTED_VERSION || ledger_status == DatabaseReadStatus::UNSUPPORTED_VERSION
            ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
        return false;
    }
    result.have_policy = policy_status == DatabaseReadStatus::FOUND;
    result.have_ledger = ledger_status == DatabaseReadStatus::FOUND;
    if (result.have_ledger) result.accounting_time_high_water = ledger.accounting_time_high_water;
    if (result.have_policy && result.have_ledger &&
        !ObserveClientFeeBudget(ledger, result.policy, now, result.budget, error)) return false;
    snapshot = std::move(result);
    return true;
}

bool GetPaymasterClientSafetyPolicy(const CWallet& wallet,
                                    ClientSafetyPolicy& policy)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterClientSafetyPolicy(policy);
}

bool GetPaymasterClientFeeLedger(const CWallet& wallet,
                                 ClientFeeLedger& ledger)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterClientFeeLedger(ledger);
}

bool CheckPaymasterClientServiceFee(const CWallet& wallet, DDCents recipient_amount,
                                   DDCents service_fee, std::string& error)
{
    ClientSafetyPolicy policy;
    if (!GetPaymasterClientSafetyPolicy(wallet, policy)) {
        error = "PAYMASTER_CLIENT_SAFETY_POLICY_REQUIRED";
        return false;
    }
    return CheckClientServiceFee(policy, recipient_amount, service_fee, error);
}

bool CheckPaymasterRecoveryServiceFee(const CWallet& wallet,
                                     const AlternativeRecoveryManifest& manifest, std::string& error)
{
    int64_t returned{0};
    for (const auto& output : manifest.wallet_returns) {
        if (output.amount.value <= 0 || output.amount.value > std::numeric_limits<int64_t>::max() / 10000 - returned) {
            error = "PAYMASTER_INVALID_RECOVERY_RETURN_AMOUNT";
            return false;
        }
        returned += output.amount.value;
    }
    return CheckPaymasterClientServiceFee(wallet, DDCents{returned}, manifest.service_fee, error);
}

bool SetPaymasterProviderPoolEntries(CWallet& wallet,
                                     const std::vector<ProviderPoolEntry>& entries,
                                     std::string& error)
{
    error.clear();
    LOCK(wallet.cs_wallet);
    if (!CheckPaymasterProviderWallet(wallet, error)) return false;
    ProviderIdentityRecord identity;
    WalletBatch batch{wallet.GetDatabase()};
    if (!batch.ReadPaymasterIdentity(identity)) {
        error = "PAYMASTER_IDENTITY_NOT_FOUND";
        return false;
    }
    if (!ValidateProviderPoolEntries(entries, error)) return false;
    std::vector<ProviderPoolEntry> existing;
    const auto existing_status = batch.ReadPaymasterProviderPoolWithStatus(existing);
    if (existing_status != DatabaseReadStatus::FOUND && existing_status != DatabaseReadStatus::NOT_FOUND) {
        error = ProviderPoolReadError(existing);
        return false;
    }
    if (existing_status == DatabaseReadStatus::FOUND) {
        std::map<COutPoint, const ProviderPoolEntry*> replacements;
        for (const ProviderPoolEntry& entry : entries)
            replacements.emplace(entry.outpoint, &entry);
        for (const ProviderPoolEntry& entry : existing) {
            if (entry.state != PoolEntryState::RESERVED &&
                entry.state != PoolEntryState::PENDING_SUCCESSOR &&
                entry.state != PoolEntryState::COMMITTED) continue;
            const auto replacement = replacements.find(entry.outpoint);
            if (replacement == replacements.end() || replacement->second->purpose != entry.purpose ||
                replacement->second->asset != entry.asset || replacement->second->state != entry.state ||
                replacement->second->script_pub_key != entry.script_pub_key ||
                !(replacement->second->dgb_value == entry.dgb_value) ||
                !(replacement->second->carrier_value == entry.carrier_value) ||
                replacement->second->reservation_id != entry.reservation_id) {
                error = "PAYMASTER_ACTIVE_POOL_ENTRY_CONFLICT";
                return false;
            }
        }
    }
    if (!batch.WritePaymasterProviderPool(entries)) {
        error = "PAYMASTER_DATABASE_WRITE";
        return false;
    }
    return true;
}

static bool ProviderPoolInputIsLocked(const CWallet& wallet, const ProviderPoolEntry& entry);

const char* PoolEntryReleaseBlocker(const CWallet& wallet, WalletBatch& batch,
                                    const ProviderPoolEntry& entry, bool check_manual_lock)
{
    LOCK(wallet.cs_wallet);
    // INVALIDATED is ambiguous too: do not drop conflict/reorg evidence.
    if (entry.state != PoolEntryState::AVAILABLE || !entry.reservation_id.IsNull())
        return "PAYMASTER_CAPITAL_RESERVED_OR_UNRESOLVED";
    InputReservation reservation;
    if (batch.ReadPaymasterReservationWithStatus(entry.outpoint, reservation) != DatabaseReadStatus::NOT_FOUND)
        return "PAYMASTER_CAPITAL_INPUT_RESERVED_OR_UNREADABLE";
    const auto* tx = wallet.GetWalletTx(entry.outpoint.hash);
    if (!tx || entry.outpoint.n >= tx->tx->vout.size() || wallet.GetTxDepthInMainChain(*tx) <= 0 ||
        entry.confirmation_height <= 0 || wallet.IsSpent(entry.outpoint) ||
        tx->tx->vout[entry.outpoint.n].scriptPubKey != entry.script_pub_key)
        return "PAYMASTER_CAPITAL_OUTPUT_NOT_CONFIRMED_UNSPENT";
    // Same per-asset rule as readiness and slot selection: internal DD
    // protection of a carrier is not an operator veto.
    if (check_manual_lock && ProviderPoolInputIsLocked(wallet, entry)) return "PAYMASTER_CAPITAL_COIN_MANUALLY_LOCKED";
    if (!(wallet.IsMine(entry.script_pub_key) & ISMINE_SPENDABLE) ||
        (entry.asset == PoolAsset::DGB && tx->tx->vout[entry.outpoint.n].nValue != entry.dgb_value.value))
        return "PAYMASTER_CAPITAL_OUTPUT_MISMATCH";
    if (entry.asset == PoolAsset::DD_CARRIER &&
        (!wallet.GetDDWallet() || wallet.GetDDWallet()->GetDDFromUTXO(entry.outpoint) != entry.carrier_value.value))
        return "PAYMASTER_CAPITAL_CARRIER_MISMATCH";
    return nullptr;
}

bool ReleasePaymasterCapital(CWallet& wallet, bool execute, const uint256& expected_plan,
                            int64_t now, PaymasterCapitalRelease& result, std::string& error,
                            bool recovery, bool cancel_uncreated, bool checkpoint_lost)
{
    LOCK(wallet.cs_wallet);
    result = {};
    error.clear();
    if (recovery && cancel_uncreated) {
        error = "PAYMASTER_CAPITAL_RECOVERY_CANNOT_CANCEL_MAINTENANCE";
        return false;
    }
    if (checkpoint_lost && !recovery) {
        error = "PAYMASTER_CAPITAL_LOST_CHECKPOINT_REQUIRES_RECOVERY";
        return false;
    }
    uint256 checkpoint_revision;
    if (recovery) {
        // Without a usable checkpoint the revision is the observed evidence.
        if (checkpoint_lost ? !CheckPaymasterLostCheckpointRecovery(wallet.GetDatabase(), checkpoint_revision, error)
                            : !CheckPaymasterCapitalRecoveryCheckpoint(wallet.GetDatabase(), checkpoint_revision, error)) return false;
        result.recovery_release = true;
        result.checkpoint_lost = checkpoint_lost;
    } else if (!CheckPaymasterProviderRestoreGuard(wallet, error)) {
        return false;
    }
    const auto fail = [&](const char* code) { error = code; return false; };
    if (now <= 0) return fail("PAYMASTER_INVALID_TIME");
    WalletBatch batch{wallet.GetDatabase()};
    ProviderIdentityRecord identity;
    ProviderSettings settings;
    ProviderLiquidityPolicy liquidity;
    std::vector<ProviderPoolEntry> pool;
    if (!batch.ReadPaymasterIdentity(identity) || !batch.ReadPaymasterSettings(settings) ||
        !batch.ReadPaymasterProviderPool(pool)) return fail("PAYMASTER_CAPITAL_DATABASE_READ");
    if (settings.enabled || settings.autostart) return fail("PAYMASTER_CAPITAL_REQUIRES_PERSISTENT_STOP");
    ProviderMaintenanceLedger maintenance;
    const auto liquidity_status = batch.ReadPaymasterLiquidityPolicyWithStatus(liquidity);
    const auto maintenance_status = PaymasterPolicyLedgerStatus(liquidity_status,
        batch.ReadPaymasterMaintenanceLedgerWithStatus(maintenance), /*allow_existing_setup_history=*/true);
    if (maintenance_status != DatabaseReadStatus::FOUND && maintenance_status != DatabaseReadStatus::NOT_FOUND) {
        return fail("PAYMASTER_CAPITAL_DATABASE_READ");
    }
    bool drain_work{false};
    if (!PaymasterStore{wallet}.HasProviderDrainWork(identity.provider_id, drain_work, error)) return false;
    if (drain_work) return fail("PAYMASTER_CAPITAL_OPEN_PAYMENTS");

    ProviderBudgetLedger budgets;
    const auto budget_status = batch.ReadPaymasterProviderBudgetLedgerWithStatus(budgets);
    if (budget_status != DatabaseReadStatus::FOUND && budget_status != DatabaseReadStatus::NOT_FOUND)
        return fail("PAYMASTER_CAPITAL_DATABASE_READ");
    for (const auto& reservation : budgets.reservations)
        if (reservation.state == BudgetReservationState::RESERVED) return fail("PAYMASTER_CAPITAL_RESERVED");
    for (const auto& admission : budgets.capacity_admissions)
        if (admission.state == CapacityAdmissionState::RESERVED) return fail("PAYMASTER_CAPITAL_RESERVED");

    std::vector<PaymasterInputConflictProof> conflict_proofs;
    const auto confirmed = [&](const uint256& txid) {
        const auto* tx = wallet.GetWalletTx(txid);
        return tx && wallet.GetTxDepthInMainChain(*tx) > 0;
    };
    std::vector<ProviderCommitRecord> commits;
    if (!batch.ListPaymasterProviderCommits(commits)) return fail("PAYMASTER_CAPITAL_DATABASE_READ");
    for (const auto& commit : commits) {
        if (commit.provider_id != identity.provider_id || confirmed(commit.final_txid)) continue;
        bool settled{false};
        std::optional<PaymasterInputConflictProof> snapshot;
        if (!ReadSettledPaymasterConflict(wallet, batch, commit.final_txid, identity.provider_id,
                (HashWriter{} << commit).GetHash(), settled, error, &snapshot)) return false;
        if (!settled) return fail("PAYMASTER_CAPITAL_UNCONFIRMED_PAYMENT");
        conflict_proofs.push_back(std::move(*snapshot));
    }
    std::vector<uint256> uncreated_maintenance;
    for (const auto& record : maintenance.records) {
        if (cancel_uncreated && record.state == ProviderMaintenanceState::PLANNED &&
            record.transaction_id.IsNull() && record.actual_fee.value == 0 &&
            record.source_inputs.empty() && !record.outputs.empty() &&
            (record.kind == ProviderMaintenanceKind::REPLENISH_DGB ||
             record.kind == ProviderMaintenanceKind::REPLENISH_CARRIER || record.IsPreparation())) {
            uncreated_maintenance.push_back(record.operation_id);
            continue;
        }
        if (!record.IsClosed())
            return fail("PAYMASTER_CAPITAL_OPEN_MAINTENANCE");
        if (!record.transaction_id.IsNull() && !confirmed(record.transaction_id)) {
            bool settled{false};
            std::optional<PaymasterInputConflictProof> snapshot;
            if (record.state != ProviderMaintenanceState::CONFLICT_SETTLED ||
                !ReadSettledPaymasterConflict(wallet, batch, record.transaction_id, identity.provider_id,
                    GetPaymasterMaintenanceConflictAuthority(record), settled, error, &snapshot) || !settled)
                return error.empty() ? fail("PAYMASTER_CAPITAL_UNCONFIRMED_MAINTENANCE") : false;
            conflict_proofs.push_back(std::move(*snapshot));
        }
    }
    ProviderMaintenanceLedger cancelled_maintenance;
    int64_t released_maintenance_fee{0};
    if (!uncreated_maintenance.empty() &&
        !PreparePaymasterMaintenanceCancellation(wallet, maintenance, uncreated_maintenance, now,
            cancelled_maintenance, released_maintenance_fee, error)) {
        if (error == "PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS") error = "PAYMASTER_CAPITAL_UNCONFIRMED_MAINTENANCE";
        return false;
    }
    for (const auto& entry : pool) {
        if (entry.state == PoolEntryState::SPENT || entry.state == PoolEntryState::RELEASED) continue;
        if (const char* blocker = PoolEntryReleaseBlocker(wallet, batch, entry, /*check_manual_lock=*/true))
            return fail(blocker);
        if (entry.dgb_value.value < 0 || entry.carrier_value.value < 0 ||
            entry.dgb_value.value > std::numeric_limits<int64_t>::max() - result.dgb_satoshis ||
            entry.carrier_value.value > std::numeric_limits<int64_t>::max() - result.dd_cents)
            return fail("PAYMASTER_CAPITAL_AMOUNT_OVERFLOW");
        result.dgb_satoshis += entry.dgb_value.value;
        result.dd_cents += entry.carrier_value.value;
        ++result.entries;
    }
    // Bind the exact persisted state, identity, network and wallet. No preview
    // record or authorization is written; all prerequisites are rechecked above.
    result.uncreated_maintenance = uncreated_maintenance.size();
    HashWriter plan_hasher;
    plan_hasher << std::string{"DigiByte Paymaster capital release v3"}
        << Params().GenesisBlock().GetHash() << wallet.GetName() << identity.provider_id
        << settings << liquidity << pool << maintenance << budgets
        << recovery << checkpoint_revision << cancel_uncreated;
    // A release without a usable checkpoint is a separately reviewed action.
    if (checkpoint_lost) plan_hasher << std::string{"lost checkpoint"};
    result.plan_id = plan_hasher.GetHash();
    if (!execute) return true;
    if (expected_plan.IsNull() || expected_plan != result.plan_id) return fail("PAYMASTER_CAPITAL_PLAN_CHANGED");
    if (!uncreated_maintenance.empty()) maintenance = std::move(cancelled_maintenance);
    for (auto& entry : pool) {
        if (entry.state != PoolEntryState::AVAILABLE) continue;
        entry.state = PoolEntryState::RELEASED;
        entry.updated_at = std::max(entry.updated_at, now);
    }
    // Keep targets and identity for an explicit future setup, but revoke
    // recurring paid-maintenance consent. Stop/enable alone cannot refill it.
    if (liquidity_status == DatabaseReadStatus::FOUND) {
        if (liquidity.updated_at == std::numeric_limits<int64_t>::max())
            return fail("PAYMASTER_LIQUIDITY_POLICY_TIME_EXHAUSTED");
        liquidity.automatic_replenishment = false;
        liquidity.paid_maintenance_approved = false;
        liquidity.updated_at = std::max(now, liquidity.updated_at + 1);
    }
    std::unique_lock<RecursiveMutex> chain_lock{cs_main, std::defer_lock};
    if (!conflict_proofs.empty()) {
        chain_lock.lock();
        for (const auto& proof : conflict_proofs) if (!proof.Recheck(wallet, error)) return false;
    }
    if (!batch.TxnBegin()) return fail("PAYMASTER_DATABASE_BEGIN");
    // Recheck the independently retained revision under its OS/in-process
    // lock. Retirement advances before this release commits, fencing other
    // copies of the identity. No restoration/signing guard is cleared.
    // Without a usable checkpoint, recheck the evidence, guard this wallet
    // and retire only its own copy before any other write.
    if (recovery && !(checkpoint_lost ? batch.RetireLostPaymasterCheckpoint(checkpoint_revision)
                                      : batch.RetirePaymasterCheckpoint(checkpoint_revision))) {
        batch.TxnAbort();
        return fail("PAYMASTER_CAPITAL_RECOVERY_CHECKPOINT_CHANGED");
    }
    if (!batch.WritePaymasterProviderPool(pool) ||
        (!uncreated_maintenance.empty() && !batch.WritePaymasterMaintenanceLedger(maintenance)) ||
        (liquidity_status == DatabaseReadStatus::FOUND && !batch.WritePaymasterLiquidityPolicy(liquidity)) ||
        !WritePaymasterProviderBackupReminder(batch, identity, now, error)) {
        batch.TxnAbort();
        if (error.empty()) error = "PAYMASTER_DATABASE_WRITE";
        return false;
    }
    if (!batch.TxnCommit()) {
        batch.TxnAbort();
        return fail("PAYMASTER_DATABASE_COMMIT");
    }
    return true;
}

bool PreparePaymasterMaintenanceRelease(
    CWallet& wallet, const ProviderMaintenanceLedger& current,
    const std::vector<ProviderPoolEntry>& pool,
    const std::vector<uint256>& operation_ids, PaymasterMaintenanceReleaseKind kind,
    int64_t now, PaymasterMaintenanceRelease& released, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    error.clear();
    const auto fail = [&](const char* code) { error = code; return false; };
    const std::set<uint256> selected{operation_ids.begin(), operation_ids.end()};
    if (now <= 0 || selected.empty() || selected.size() > 256 ||
        selected.size() != operation_ids.size() || selected.count(uint256{}) ||
        (kind != PaymasterMaintenanceReleaseKind::RESERVE_FUNDING &&
         kind != PaymasterMaintenanceReleaseKind::CARRIER_WITHDRAWAL))
        return fail("PAYMASTER_INVALID_MAINTENANCE_SELECTION");
    if (!ValidateProviderMaintenanceLedger(current, error) ||
        !ValidateProviderPoolEntries(pool, error)) return false;
    PaymasterMaintenanceExecution execution;
    const auto execution_status = WalletBatch{wallet.GetDatabase()}.ReadPaymasterMaintenanceExecutionWithStatus(execution);
    if (execution_status != DatabaseReadStatus::NOT_FOUND)
        return fail("PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
    PaymasterMaintenanceRelease next{current, pool, 0};
    const auto& ledger = current;
    std::set<CScript> scripts;
    std::set<COutPoint> sources;
    size_t found{0};
    for (const auto& record : ledger.records) {
        if (!selected.count(record.operation_id)) continue;
        ++found;
        if (record.state != ProviderMaintenanceState::PLANNED || !record.transaction_id.IsNull() ||
            record.actual_fee.value != 0 || record.outputs.empty())
            return fail("PAYMASTER_MAINTENANCE_NOT_CANCELLABLE");
        if (kind == PaymasterMaintenanceReleaseKind::RESERVE_FUNDING) {
            if (!record.source_inputs.empty() ||
                (!record.IsPreparation() && record.kind != ProviderMaintenanceKind::REPLENISH_DGB &&
                 record.kind != ProviderMaintenanceKind::REPLENISH_CARRIER))
                return fail("PAYMASTER_MAINTENANCE_NOT_CANCELLABLE");
        } else {
            if (record.kind != ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS ||
                record.source_inputs.empty() || record.withdrawal_excess_script_pub_key.empty())
                return fail("PAYMASTER_MAINTENANCE_NOT_CANCELLABLE");
            scripts.insert(record.withdrawal_excess_script_pub_key);
            for (const auto& source : record.source_inputs) {
                const auto entry = std::find_if(next.pool.begin(), next.pool.end(),
                    [&](const auto& candidate) { return candidate.outpoint == source; });
                if (!sources.insert(source).second || entry == next.pool.end() ||
                    entry->asset != PoolAsset::DD_CARRIER || entry->reservation_id != record.operation_id ||
                    (entry->state != PoolEntryState::RESERVED && entry->state != PoolEntryState::COMMITTED) ||
                    wallet.IsSpent(source)) return fail("PAYMASTER_MAINTENANCE_SOURCE_CONFLICT");
                entry->state = PoolEntryState::AVAILABLE;
                entry->reservation_id.SetNull();
                entry->updated_at = now;
            }
            for (const auto& entry : pool) {
                if (entry.reservation_id == record.operation_id && !sources.count(entry.outpoint))
                    return fail("PAYMASTER_MAINTENANCE_SOURCE_CONFLICT");
            }
        }
        if (record.maximum_fee.value < 0 ||
            record.maximum_fee.value > std::numeric_limits<int64_t>::max() - next.released_fee_budget)
            return fail("PAYMASTER_MAINTENANCE_AMOUNT_OVERFLOW");
        next.released_fee_budget += record.maximum_fee.value;
        for (const auto& output : record.outputs) scripts.insert(output.script_pub_key);
    }
    if (found != selected.size()) return fail("PAYMASTER_MAINTENANCE_OPERATION_NOT_FOUND");
    // A retained signed sibling using one of the same scripts is ambiguous
    // even if its wallet transaction is currently unavailable.
    for (const auto& record : ledger.records) {
        if (selected.count(record.operation_id) || record.transaction_id.IsNull()) continue;
        for (const auto& output : record.outputs)
            if (scripts.count(output.script_pub_key)) return fail("PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
        if (scripts.count(record.withdrawal_excess_script_pub_key))
            return fail("PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
        for (const auto& source : record.source_inputs)
            if (sources.count(source)) return fail("PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
    }
    // A lost reply may have left a signed transaction without a journal txid.
    // Any matching output, even with another amount or conflicted/abandoned,
    // keeps the entire requested cancellation closed. No signature is erased.
    for (const auto& [txid, tx] : wallet.mapWallet) {
        if (!tx.tx) return fail("PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
        for (const auto& input : tx.tx->vin)
            if (sources.count(input.prevout)) return fail("PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
        for (const auto& output : tx.tx->vout)
            if (scripts.count(output.scriptPubKey)) return fail("PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
    }
    for (const auto& id : operation_ids) {
        if (!ReleaseProviderMaintenanceBudget(next.ledger, id, now, error)) return false;
        for (auto& record : next.ledger.records) {
            if (record.operation_id == id) record.preparation_error.clear();
        }
    }
    released = std::move(next);
    return true;
}

bool PreparePaymasterMaintenanceCancellation(
    CWallet& wallet, const ProviderMaintenanceLedger& current,
    const std::vector<uint256>& operation_ids, int64_t now,
    ProviderMaintenanceLedger& cancelled, int64_t& released_fee_budget, std::string& error)
{
    released_fee_budget = 0;
    PaymasterMaintenanceRelease released;
    if (!PreparePaymasterMaintenanceRelease(wallet, current, {}, operation_ids,
            PaymasterMaintenanceReleaseKind::RESERVE_FUNDING, now, released, error)) return false;
    cancelled = std::move(released.ledger);
    released_fee_budget = released.released_fee_budget;
    return true;
}

bool CancelPaymasterMaintenance(CWallet& wallet, const std::vector<uint256>& operation_ids,
                               bool execute, const uint256& expected_plan, int64_t now,
                               PaymasterMaintenanceCancellation& result, std::string& error)
{
    LOCK(wallet.cs_wallet);
    result = {};
    error.clear();
    const auto fail = [&](const char* code) { error = code; return false; };
    const std::set<uint256> selected{operation_ids.begin(), operation_ids.end()};
    if (now <= 0 || selected.empty() || selected.size() > 256 ||
        selected.size() != operation_ids.size() || selected.count(uint256{}))
        return fail("PAYMASTER_INVALID_MAINTENANCE_SELECTION");
    if (!CheckPaymasterProviderRestoreGuard(wallet, error)) return false;
    WalletBatch batch{wallet.GetDatabase()};
    ProviderIdentityRecord identity;
    ProviderMaintenanceLedger ledger;
    ProviderLiquidityPolicy liquidity;
    if (!batch.ReadPaymasterIdentity(identity) ||
        batch.ReadPaymasterMaintenanceLedgerWithStatus(ledger) != DatabaseReadStatus::FOUND)
        return fail("PAYMASTER_MAINTENANCE_DATABASE_READ");
    const auto liquidity_status = batch.ReadPaymasterLiquidityPolicyWithStatus(liquidity);
    if (liquidity_status != DatabaseReadStatus::FOUND && liquidity_status != DatabaseReadStatus::NOT_FOUND)
        return fail("PAYMASTER_MAINTENANCE_DATABASE_READ");
    ProviderMaintenanceLedger cancelled;
    if (!PreparePaymasterMaintenanceCancellation(wallet, ledger, operation_ids, now,
            cancelled, result.released_fee_budget, error)) return false;
    result.plan_id = (HashWriter{} << std::string{"DigiByte Paymaster maintenance cancellation v1"}
        << Params().GenesisBlock().GetHash() << wallet.GetName() << identity.provider_id
        << operation_ids << ledger << liquidity).GetHash();
    if (!execute) return true;
    if (expected_plan.IsNull() || expected_plan != result.plan_id)
        return fail("PAYMASTER_MAINTENANCE_PLAN_CHANGED");
    ledger = std::move(cancelled);
    if (liquidity_status == DatabaseReadStatus::FOUND) {
        if (liquidity.updated_at == std::numeric_limits<int64_t>::max())
            return fail("PAYMASTER_LIQUIDITY_POLICY_TIME_EXHAUSTED");
        liquidity.automatic_replenishment = false;
        liquidity.updated_at = std::max(now, liquidity.updated_at + 1);
    }
    if (!batch.TxnBegin()) return fail("PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterMaintenanceLedger(ledger) ||
        (liquidity_status == DatabaseReadStatus::FOUND && !batch.WritePaymasterLiquidityPolicy(liquidity)) ||
        !WritePaymasterProviderBackupReminder(batch, identity, now, error)) {
        batch.TxnAbort();
        if (error.empty()) error = "PAYMASTER_DATABASE_WRITE";
        return false;
    }
    if (!batch.TxnCommit()) {
        batch.TxnAbort();
        return fail("PAYMASTER_DATABASE_COMMIT");
    }
    return true;
}

bool AdoptPaymasterBackup(CWallet& wallet, bool execute, const uint256& expected_plan,
                         int64_t now, PaymasterCapitalRelease& result, std::string& error)
{
    LOCK(wallet.cs_wallet);
    // Read-only reuse of the conservative recovery review: no open payments,
    // reserved fees/inputs, unfinished maintenance or ambiguous pool outputs.
    if (!ReleasePaymasterCapital(wallet, false, {}, now, result, error, true)) return false;
    uint256 revision;
    if (!CheckPaymasterCapitalRecoveryCheckpoint(wallet.GetDatabase(), revision, error)) return false;
    if (!CheckPaymasterCheckpoint(wallet.GetDatabase(), error)) return false;
    WalletBatch records{wallet.GetDatabase()};
    ProviderPolicy policy;
    ProviderSafetyPolicy safety;
    ProviderBudgetLedger budgets;
    ProviderLiquidityPolicy liquidity;
    // A release may tolerate absent, unused configuration. Restoring signing
    // authority must never turn a missing budget ledger into a fresh allowance.
    if (records.ReadPaymasterPolicyWithStatus(policy) != DatabaseReadStatus::FOUND ||
        records.ReadPaymasterProviderSafetyPolicyWithStatus(safety) != DatabaseReadStatus::FOUND ||
        records.ReadPaymasterProviderBudgetLedgerWithStatus(budgets) != DatabaseReadStatus::FOUND ||
        records.ReadPaymasterLiquidityPolicyWithStatus(liquidity) != DatabaseReadStatus::FOUND) {
        error = "PAYMASTER_BACKUP_INCOMPLETE_RECORDS";
        return false;
    }
    result.recovery_release = false;
    result.plan_id = (HashWriter{} << std::string{"DigiByte Paymaster backup adoption v1"}
        << result.plan_id << revision << policy << safety).GetHash();
    if (!execute) return true;
    if (expected_plan.IsNull() || expected_plan != result.plan_id) {
        error = "PAYMASTER_BACKUP_PLAN_CHANGED";
        return false;
    }
    WalletBatch batch{wallet.GetDatabase()};
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.AdoptPaymasterCheckpoint(revision)) {
        batch.TxnAbort();
        error = "PAYMASTER_BACKUP_CHECKPOINT_CHANGED";
        return false;
    }
    ProviderIdentityRecord identity;
    if (!batch.ReadPaymasterIdentity(identity) ||
        !WritePaymasterProviderBackupReminder(batch, identity, now, error) || !batch.TxnCommit()) {
        batch.TxnAbort();
        if (error.empty()) error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    return true;
}

bool GetPaymasterProviderPoolEntries(const CWallet& wallet,
                                     std::vector<ProviderPoolEntry>& entries)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterProviderPool(entries);
}

static bool ReadProtectedMaintenanceInputs(
    const CWallet& wallet, std::set<COutPoint>& sources, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    ProviderMaintenanceLedger maintenance;
    WalletBatch batch{wallet.GetDatabase()};
    const auto status = batch.ReadPaymasterMaintenanceLedgerWithStatus(maintenance);
    if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_INVALID_MAINTENANCE_LEDGER";
        return false;
    }
    for (const auto& record : maintenance.records) {
        if (!record.ProtectsSourceInputs()) continue;
        sources.insert(record.source_inputs.begin(), record.source_inputs.end());
    }
    return true;
}

bool CheckPaymasterMaintenanceInputsAvailable(
    const CWallet& wallet, const std::vector<COutPoint>& inputs,
    std::string& error)
{
    LOCK(wallet.cs_wallet);
    std::set<COutPoint> protected_inputs;
    if (!ReadProtectedMaintenanceInputs(wallet, protected_inputs, error)) return false;
    for (const auto& input : inputs) {
        if (protected_inputs.count(input) != 0) {
            error = "PAYMASTER_MAINTENANCE_SOURCE_CONFLICT";
            return false;
        }
    }
    return true;
}

static bool ProviderPoolInputIsLocked(const CWallet& wallet, const ProviderPoolEntry& entry)
{
    AssertLockHeld(wallet.cs_wallet);
    return entry.asset == PoolAsset::DD_CARRIER ? wallet.IsManuallyLockedCoin(entry.outpoint)
                                               : wallet.IsOrdinaryLockedCoin(entry.outpoint);
}

ProviderPoolReadiness GetPaymasterProviderPoolReadiness(
    const CWallet& wallet, const std::vector<ProviderPoolEntry>& entries,
    const ProviderPolicy& policy, int32_t tip_height,
    int32_t minimum_confirmations)
{
    LOCK(wallet.cs_wallet);
    std::set<COutPoint> unavailable_inputs;
    std::string error;
    if (!ReadProtectedMaintenanceInputs(wallet, unavailable_inputs, error)) {
        ProviderPoolReadiness result;
        result.errors.push_back(error);
        return result;
    }
    for (const ProviderPoolEntry& entry : entries) {
        if (ProviderPoolInputIsLocked(wallet, entry))
            unavailable_inputs.insert(entry.outpoint);
    }
    return EvaluateProviderPoolReadiness(entries, policy, tip_height,
                                         minimum_confirmations, unavailable_inputs);
}

bool PaymasterStore::ReserveOperationalSlotForLegacyFixture(CWallet& wallet,
                                     const uint256& reservation_id,
                                     bool require_carrier,
                                     int32_t tip_height,
                                     int32_t minimum_confirmations,
                                     int64_t now,
                                     std::vector<ProviderPoolEntry>& reserved,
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

    std::set<COutPoint> maintenance_sources;
    if (!ReadProtectedMaintenanceInputs(wallet, maintenance_sources, error)) return false;
    const auto confirmed_available = [&](const ProviderPoolEntry& entry) {
        return entry.purpose == PoolPurpose::OPERATIONAL &&
               maintenance_sources.count(entry.outpoint) == 0 &&
               !ProviderPoolInputIsLocked(wallet, entry) &&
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

bool BuildPaymasterCapacityProof(CWallet& wallet,
                                 const ProviderIdentityRecord& identity,
                                 const PaymasterCapacityRequest& request,
                                 const std::vector<ProviderPoolEntry>& selected_entries,
                                 const uint256& expected_genesis,
                                 const uint256& reference_block,
                                 int64_t now,
                                 PaymasterCapacityProof& proof,
                                 std::string& error)
{
    error.clear();
    proof = {};
    if (now <= 0 || expected_genesis.IsNull() || reference_block.IsNull() ||
        !ValidateProviderIdentityRecord(identity) ||
        identity.provider_id != request.provider_id) {
        error = "PAYMASTER_INVALID_CAPACITY_PARAMETERS";
        return false;
    }
    if (!ValidateCapacityRequestEnvelope(request, expected_genesis, now, error)) return false;
    if (selected_entries.empty() || selected_entries.size() > MAX_CAPACITY_DGB_INPUTS + 1 ||
        !ValidateProviderPoolEntries(selected_entries, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CAPACITY_SLOT";
        return false;
    }
    if (wallet.IsLocked()) {
        error = "PAYMASTER_WALLET_LOCKED";
        return false;
    }

    std::vector<const ProviderPoolEntry*> dgb_entries;
    const ProviderPoolEntry* carrier_entry{nullptr};
    std::set<COutPoint> selected_outpoints;
    for (const ProviderPoolEntry& entry : selected_entries) {
        const bool selected_available{entry.state == PoolEntryState::AVAILABLE};
        const bool selected_reserved{entry.state == PoolEntryState::RESERVED &&
                                     entry.reservation_id == request.client_nonce};
        if (entry.purpose != PoolPurpose::OPERATIONAL ||
            (!selected_available && !selected_reserved) || entry.confirmation_height <= 0 ||
            !selected_outpoints.insert(entry.outpoint).second) {
            error = "PAYMASTER_CAPACITY_SLOT_NOT_AVAILABLE";
            return false;
        }
        if (entry.asset == PoolAsset::DGB) {
            dgb_entries.push_back(&entry);
        } else if (carrier_entry != nullptr) {
            error = "PAYMASTER_INVALID_CAPACITY_SLOT";
            return false;
        } else {
            carrier_entry = &entry;
        }
    }
    if (dgb_entries.empty() || dgb_entries.size() > MAX_CAPACITY_DGB_INPUTS ||
        (carrier_entry != nullptr) != request.requires_carrier) {
        error = "PAYMASTER_INVALID_CAPACITY_SLOT";
        return false;
    }
    std::sort(dgb_entries.begin(), dgb_entries.end(), [](const auto* lhs, const auto* rhs) {
        return lhs->outpoint < rhs->outpoint;
    });

    CKey identity_key;
    ProviderIdentityRecord stored_identity;
    if (!GetPaymasterIdentityKey(wallet, identity_key, stored_identity, error) ||
        stored_identity.provider_id != identity.provider_id ||
        stored_identity.identity_key != identity.identity_key) {
        if (error.empty()) error = "PAYMASTER_IDENTITY_BINDING_MISMATCH";
        return false;
    }

    proof.version = request.version;
    proof.genesis_hash = expected_genesis;
    proof.provider_id = identity.provider_id;
    proof.request_id = request.request_id;
    proof.session_id = request.session_id;
    proof.client_nonce = request.client_nonce;
    proof.funding_model = request.funding_model;
    proof.requires_carrier = request.requires_carrier;
    // Request time is part of the deterministic snapshot. This makes an exact
    // retry after a crash produce the same proof from the durable reservation.
    proof.created_at = request.created_at;
    proof.expires_at = std::min(
        request.expires_at,
        SaturatingAddSeconds(proof.created_at, MAX_DIRECT_MESSAGE_TTL_SECONDS));

    PaymasterLiquiditySlot slot;
    slot.dgb_inputs.reserve(dgb_entries.size());
    {
        LOCK(wallet.cs_wallet);
        for (const ProviderPoolEntry* entry : dgb_entries) {
            const CWalletTx* creating_tx{wallet.GetWalletTx(entry->outpoint.hash)};
            if (!creating_tx || entry->outpoint.n >= creating_tx->tx->vout.size() ||
                creating_tx->tx->vout[entry->outpoint.n].scriptPubKey != entry->script_pub_key ||
                creating_tx->tx->vout[entry->outpoint.n].nValue != entry->dgb_value.value) {
                error = "PAYMASTER_CAPACITY_DGB_PREVOUT_MISMATCH";
                return false;
            }
            CapacityDGBInput input;
            input.input.outpoint = entry->outpoint;
            input.input.creating_tx = CMutableTransaction{*creating_tx->tx};
            input.input.value = entry->dgb_value;
            input.control_proof.reference_block = reference_block;
            input.control_proof.expires_at = proof.expires_at;
            slot.dgb_inputs.push_back(std::move(input));
        }
        if (carrier_entry != nullptr) {
            const CWalletTx* creating_tx{wallet.GetWalletTx(carrier_entry->outpoint.hash)};
            if (!creating_tx || carrier_entry->outpoint.n >= creating_tx->tx->vout.size() ||
                creating_tx->tx->vout[carrier_entry->outpoint.n].scriptPubKey !=
                    carrier_entry->script_pub_key) {
                error = "PAYMASTER_CAPACITY_CARRIER_PREVOUT_MISMATCH";
                return false;
            }
            CapacityDDCarrier carrier;
            carrier.carrier.outpoint = carrier_entry->outpoint;
            carrier.carrier.creating_tx = CMutableTransaction{*creating_tx->tx};
            carrier.carrier.value = carrier_entry->carrier_value;
            carrier.control_proof.reference_block = reference_block;
            carrier.control_proof.expires_at = proof.expires_at;
            slot.carrier = std::move(carrier);
        }
        proof.liquidity_slots.push_back(std::move(slot));
        proof.snapshot_id = GetCapacitySnapshotId(proof);
        if (proof.snapshot_id.IsNull()) {
            error = "PAYMASTER_INVALID_CAPACITY_SNAPSHOT";
            return false;
        }

        for (size_t index = 0; index < dgb_entries.size(); ++index) {
            CapacityDGBInput& input{proof.liquidity_slots.front().dgb_inputs[index]};
            Bip86ControlSignature signed_control;
            if (SignPaymasterBip86Control(
                    wallet, dgb_entries[index]->outpoint, dgb_entries[index]->script_pub_key,
                    GetCapacityControlHash(proof, input.input.outpoint,
                                           input.control_proof.expires_at),
                    signed_control) != Bip86ControlSigningError::NONE) {
                error = "PAYMASTER_CAPACITY_DGB_SIGNING_FAILED";
                return false;
            }
            input.control_proof.signature = std::move(signed_control.signature);
        }
        if (carrier_entry != nullptr) {
            CapacityDDCarrier& carrier{*proof.liquidity_slots.front().carrier};
            Bip86ControlSignature signed_control;
            if (SignPaymasterBip86Control(
                    wallet, carrier_entry->outpoint, carrier_entry->script_pub_key,
                    GetCapacityControlHash(proof, carrier.carrier.outpoint,
                                           carrier.control_proof.expires_at),
                    signed_control) != Bip86ControlSigningError::NONE) {
                error = "PAYMASTER_CAPACITY_CARRIER_SIGNING_FAILED";
                return false;
            }
            carrier.control_proof.signature = std::move(signed_control.signature);
        }
    }

    proof.identity_signature.resize(64);
    if (!identity_key.SignSchnorr(GetCapacityProofSignatureHash(proof),
                                  proof.identity_signature, nullptr,
                                  GetRandHash())) {
        error = "PAYMASTER_CAPACITY_IDENTITY_SIGNING_FAILED";
        return false;
    }
    if (!ValidateCapacityProofEnvelope(proof, request, now, error)) return false;
    error.clear();
    return true;
}

bool ReserveAndBuildPaymasterCapacityProof(
    CWallet& wallet,
    const ProviderIdentityRecord& identity,
    const PaymasterCapacityRequest& request,
    const uint256& expected_genesis,
    const uint256& reference_block,
    int32_t tip_height,
    int32_t minimum_confirmations,
    const std::vector<unsigned char>& canonical_netgroup,
    int64_t now,
    PaymasterCapacityProof& proof,
    std::vector<ProviderPoolEntry>& reserved,
    std::string& error)
{
    error.clear();
    proof = {};
    reserved.clear();
    if (tip_height < 0 || minimum_confirmations <= 0 || now <= 0 ||
        !ValidateCapacityRequestEnvelope(request, expected_genesis, now, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CAPACITY_RESERVATION";
        return false;
    }
    const std::vector<unsigned char> request_bytes{CanonicalBytes(request)};
    const uint256 request_hash{Hash(request_bytes)};
    const uint256 session_key{GetCapacitySessionKey(request)};
    if (request_hash.IsNull() || session_key.IsNull()) {
        error = "PAYMASTER_INVALID_CAPACITY_REQUEST_HASH";
        return false;
    }

    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ProviderPolicy policy;
    ProviderSafetyPolicy safety_policy;
    ProviderBudgetLedger budget_ledger;
    std::vector<ProviderPoolEntry> entries;
    if (!batch.ReadPaymasterPolicy(policy)) {
        error = "PAYMASTER_POLICY_NOT_FOUND";
        return false;
    }
    if (!batch.ReadPaymasterProviderPool(entries)) {
        error = "PAYMASTER_POOLS_NOT_PREPARED";
        return false;
    }
    if (!batch.ReadPaymasterProviderSafetyPolicy(safety_policy)) {
        error = batch.HasPaymasterProviderSafetyPolicy() ? "PAYMASTER_INVALID_SAFETY_POLICY" : "PAYMASTER_SAFETY_POLICY_NOT_FOUND";
        return false;
    }
    if (!batch.ReadPaymasterProviderBudgetLedger(budget_ledger)) {
        error = batch.HasPaymasterProviderBudgetLedger() ? "PAYMASTER_INVALID_PROVIDER_BUDGET_LEDGER" : "PAYMASTER_PROVIDER_BUDGET_LEDGER_NOT_FOUND";
        return false;
    }
    if (!CheckNewSponsorshipScope(policy.sponsorship_scope, error) ||
        !ValidateProviderPolicy(policy, error) ||
        !ValidateProviderSafetyPolicy(safety_policy, policy, error) ||
        !PolicyAllowsFundingModel(policy, request.funding_model) ||
        !ValidateProviderPoolEntries(entries, error)) {
        if (error.empty()) error = "PAYMASTER_FUNDING_MODEL_NOT_ALLOWED";
        return false;
    }

    uint256 nonce_request_hash;
    const bool have_nonce{batch.ReadPaymasterCapacityNonce(request.client_nonce,
                                                           nonce_request_hash)};
    if (have_nonce && nonce_request_hash != request_hash) {
        error = "PAYMASTER_CAPACITY_REQUEST_CONFLICT";
        return false;
    }
    uint256 session_request_hash;
    const bool have_session{
        batch.ReadPaymasterCapacitySession(session_key, session_request_hash)};
    if (have_session && session_request_hash != request_hash) {
        error = "PAYMASTER_CAPACITY_SESSION_CONFLICT";
        return false;
    }
    std::vector<unsigned char> persisted_response;
    const bool have_response{
        batch.ReadPaymasterCapacityResponse(request_hash, persisted_response)};
    if (have_response) {
        if (!have_nonce || nonce_request_hash != request_hash ||
            !have_session || session_request_hash != request_hash) {
            error = "PAYMASTER_CAPACITY_RESPONSE_INDEX_MISMATCH";
            return false;
        }
        return DecodeStoredCapacityResponse(persisted_response, request, identity,
                                            entries, expected_genesis, now,
                                            proof, reserved, error);
    }
    if (have_nonce || have_session) {
        error = "PAYMASTER_CAPACITY_RESPONSE_MISSING";
        return false;
    }

    std::set<COutPoint> maintenance_sources;
    if (!ReadProtectedMaintenanceInputs(wallet, maintenance_sources, error)) return false;

    const uint256 admission_key = GetProviderRequestSlotKey(
        request.provider_id, request.request_id, request.session_id);
    const uint256 netgroup_bucket = GetNetgroupBudgetBucket(
        budget_ledger, canonical_netgroup);
    if (admission_key.IsNull() || netgroup_bucket.IsNull()) {
        error = "PAYMASTER_NETGROUP_BUCKET_UNAVAILABLE";
        return false;
    }
    if (!ReserveProviderCapacityAdmission(
            budget_ledger, safety_policy, admission_key, request_hash,
            netgroup_bucket, request.funding_model, request.requires_carrier,
            request.expires_at, now, error)) {
        return false;
    }

    const bool require_carrier{request.requires_carrier};
    std::vector<size_t> reserved_indexes;
    for (size_t index = 0; index < entries.size(); ++index) {
        if (entries[index].reservation_id == request.client_nonce) {
            reserved_indexes.push_back(index);
        }
    }
    if (!reserved_indexes.empty()) {
        error = "PAYMASTER_CAPACITY_RESERVATION_WITHOUT_RESPONSE";
        return false;
    }
    std::vector<size_t> candidates(entries.size());
    for (size_t index = 0; index < entries.size(); ++index)
        candidates[index] = index;
    std::sort(candidates.begin(), candidates.end(), [&](size_t lhs, size_t rhs) {
        return entries[lhs].outpoint < entries[rhs].outpoint;
    });
    std::optional<size_t> dgb_index;
    std::optional<size_t> carrier_index;
    for (const size_t index : candidates) {
        const ProviderPoolEntry& entry{entries[index]};
        const bool confirmed{entry.confirmation_height > 0 &&
                             entry.confirmation_height <= tip_height &&
                             tip_height - entry.confirmation_height + 1 >= minimum_confirmations};
        // Proofs retain the request's start time. A delayed/backdated request
        // must not overlap the previous claim's released window.
        if (entry.purpose != PoolPurpose::OPERATIONAL ||
            entry.state != PoolEntryState::AVAILABLE || !confirmed ||
            entry.updated_at > request.created_at ||
            maintenance_sources.count(entry.outpoint) != 0 ||
            ProviderPoolInputIsLocked(wallet, entry)) {
            continue;
        }
        if (!dgb_index && entry.asset == PoolAsset::DGB &&
            IsProviderOperationalDGBValue(entry.dgb_value, policy.maximum_network_fee)) {
            dgb_index = index;
        } else if (require_carrier && !carrier_index &&
                   entry.asset == PoolAsset::DD_CARRIER &&
                   IsProviderCarrierUsable(entry.carrier_value, &policy)) {
            carrier_index = index;
        }
    }
    if (!dgb_index || (require_carrier && !carrier_index)) {
        error = "PAYMASTER_OPERATIONAL_SLOT_MISSING";
        return false;
    }
    reserved_indexes.push_back(*dgb_index);
    if (carrier_index) reserved_indexes.push_back(*carrier_index);
    for (const size_t index : reserved_indexes) {
        entries[index].state = PoolEntryState::RESERVED;
        entries[index].reservation_id = request.client_nonce;
        entries[index].updated_at = now;
    }

    reserved.reserve(reserved_indexes.size());
    for (const size_t index : reserved_indexes)
        reserved.push_back(entries[index]);
    std::sort(reserved.begin(), reserved.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.asset != rhs.asset) return lhs.asset == PoolAsset::DGB;
        return lhs.outpoint < rhs.outpoint;
    });

    if (!BuildPaymasterCapacityProof(wallet, identity, request, reserved,
                                     expected_genesis, reference_block, now,
                                     proof, error)) {
        proof = {};
        reserved.clear();
        return false;
    }
    const std::vector<unsigned char> response_bytes{CanonicalBytes(proof)};
    if (response_bytes.empty() || response_bytes.size() > MAX_DIRECT_MESSAGE_BYTES) {
        proof = {};
        reserved.clear();
        error = "PAYMASTER_INVALID_CAPACITY_RESPONSE_SIZE";
        return false;
    }
    if (!batch.TxnBegin()) {
        proof = {};
        reserved.clear();
        error = "PAYMASTER_DATABASE_BEGIN";
        return false;
    }
    if (!batch.WritePaymasterProviderPool(entries) ||
        !batch.WritePaymasterProviderBudgetLedger(budget_ledger) ||
        !batch.WritePaymasterCapacityNonce(request.client_nonce, request_hash) ||
        !batch.WritePaymasterCapacitySession(session_key, request_hash) ||
        !batch.WritePaymasterCapacityResponse(request_hash, response_bytes)) {
        Abort(batch, error);
        proof = {};
        reserved.clear();
        return false;
    }
    if (!batch.TxnCommit()) {
        proof = {};
        reserved.clear();
        error = "PAYMASTER_DATABASE_COMMIT";
        return false;
    }
    error.clear();
    return true;
}

bool BuildPaymasterAnnouncement(CWallet& wallet,
                                const ProviderIdentityRecord& identity,
                                const ProviderPolicy& policy,
                                const std::vector<ProviderPoolEntry>& pool_entries,
                                const CService& endpoint,
                                const uint256& genesis_hash,
                                const uint256& reference_block,
                                int64_t now,
                                uint8_t permitted_funding_models,
                                Announcement& announcement,
                                std::string& error)
{
    error.clear();
    announcement = {};
    if (!ValidateProviderIdentityRecord(identity) || !ValidateProviderPolicy(policy, error) ||
        (permitted_funding_models & ~FUNDING_MODEL_ALL) != 0 ||
        !IsSupportedPaymasterEndpoint(endpoint, Params().GetChainType() == ChainType::REGTEST) || genesis_hash.IsNull() || reference_block.IsNull() || now <= 0) {
        if (error.empty()) error = "PAYMASTER_INVALID_ANNOUNCEMENT_PARAMETERS";
        return false;
    }
    if (!GetProviderNetworkFee(policy, error)) return false;
    if (wallet.IsLocked()) {
        error = "PAYMASTER_WALLET_LOCKED";
        return false;
    }

    const uint256 policy_hash{GetProviderPolicyHash(policy)};
    const uint8_t effective_models = policy.funding_models & permitted_funding_models;
    if ((effective_models & FUNDING_MODEL_USER_PAID) != 0) {
        announcement.offers.push_back({GetOfferId(identity, policy_hash, FundingModel::USER_PAID), policy_hash,
                                       FundingModel::USER_PAID, SponsorshipScope::PUBLIC, policy.fee_rate_bps,
                                       policy.min_payment, policy.max_payment,
                                       policy.maximum_user_paid_service_fee});
    }
    if ((effective_models & FUNDING_MODEL_SPONSORED) != 0 &&
        policy.sponsorship_scope == SponsorshipScope::PUBLIC) {
        announcement.offers.push_back({GetOfferId(identity, policy_hash, FundingModel::SPONSORED), policy_hash,
                                       FundingModel::SPONSORED, SponsorshipScope::PUBLIC, 0,
                                       policy.min_payment, policy.max_payment});
    }
    if (announcement.offers.empty()) {
        error = "PAYMASTER_NO_PUBLIC_OFFER";
        return false;
    }

    LOCK(wallet.cs_wallet);
    std::set<COutPoint> maintenance_inputs;
    if (!ReadProtectedMaintenanceInputs(wallet, maintenance_inputs, error)) return false;
    std::vector<const ProviderPoolEntry*> dgb_entries;
    std::vector<const ProviderPoolEntry*> carrier_entries;
    for (const ProviderPoolEntry& entry : pool_entries) {
        if (entry.purpose != PoolPurpose::ADMISSION || entry.state != PoolEntryState::AVAILABLE ||
            entry.confirmation_height <= 0 || maintenance_inputs.count(entry.outpoint) != 0 ||
            ProviderPoolInputIsLocked(wallet, entry)) continue;
        if (entry.asset == PoolAsset::DGB) dgb_entries.push_back(&entry);
        if (entry.asset == PoolAsset::DD_CARRIER) carrier_entries.push_back(&entry);
    }
    const auto by_outpoint = [](const ProviderPoolEntry* lhs, const ProviderPoolEntry* rhs) {
        return lhs->outpoint < rhs->outpoint;
    };
    std::sort(dgb_entries.begin(), dgb_entries.end(), by_outpoint);
    std::sort(carrier_entries.begin(), carrier_entries.end(), by_outpoint);
    const bool needs_carriers{(effective_models & FUNDING_MODEL_USER_PAID) != 0};
    if (dgb_entries.size() < REQUIRED_ADMISSION_SLOTS ||
        (needs_carriers && carrier_entries.size() < REQUIRED_ADMISSION_SLOTS)) {
        error = "PAYMASTER_ADMISSION_SLOTS_MISSING";
        return false;
    }

    CKey identity_key;
    ProviderIdentityRecord stored_identity;
    if (!GetPaymasterIdentityKey(wallet, identity_key, stored_identity, error) ||
        stored_identity.provider_id != identity.provider_id ||
        stored_identity.identity_key != identity.identity_key) {
        if (error.empty()) error = "PAYMASTER_IDENTITY_BINDING_MISMATCH";
        return false;
    }

    uint64_t sequence{0};
    {
        LOCK(wallet.cs_wallet);
        WalletBatch batch{wallet.GetDatabase()};
        uint64_t previous{0};
        const auto status = batch.ReadPaymasterAnnouncementSequenceWithStatus(previous);
        if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
            error = "PAYMASTER_ANNOUNCEMENT_SEQUENCE_DATABASE_READ";
            return false;
        }
        if (previous == std::numeric_limits<uint64_t>::max()) {
            error = "PAYMASTER_ANNOUNCEMENT_SEQUENCE_EXHAUSTED";
            return false;
        }
        sequence = previous + 1;
        if (!batch.WritePaymasterAnnouncementSequence(sequence)) {
            error = "PAYMASTER_ANNOUNCEMENT_SEQUENCE_DATABASE_WRITE";
            return false;
        }
    }

    announcement.version = DigiDollar::Paymaster::PROTOCOL_VERSION;
    announcement.genesis_hash = genesis_hash;
    announcement.identity_key = identity.identity_key;
    announcement.display_name = identity.display_name;
    announcement.sequence = sequence;
    announcement.created_at = now;
    announcement.expires_at = SaturatingAddSeconds(now, ANNOUNCEMENT_TTL_SECONDS);
    announcement.endpoint = endpoint;
    announcement.min_confirmations = 1;
    announcement.capability_flags = 0;
    announcement.admission_slots.reserve(REQUIRED_ADMISSION_SLOTS);

    for (size_t index = 0; index < REQUIRED_ADMISSION_SLOTS; ++index) {
        const ProviderPoolEntry& dgb_entry{*dgb_entries[index]};
        const CWalletTx* dgb_tx{wallet.GetWalletTx(dgb_entry.outpoint.hash)};
        if (!dgb_tx || dgb_entry.outpoint.n >= dgb_tx->tx->vout.size() ||
            dgb_tx->tx->vout[dgb_entry.outpoint.n].scriptPubKey != dgb_entry.script_pub_key ||
            dgb_tx->tx->vout[dgb_entry.outpoint.n].nValue != dgb_entry.dgb_value.value) {
            error = "PAYMASTER_ADMISSION_PREVOUT_MISMATCH";
            return false;
        }
        AdmissionSlotProof slot;
        slot.dgb_outpoint = dgb_entry.outpoint;
        slot.dgb_creating_tx = CMutableTransaction{*dgb_tx->tx};
        slot.dgb_value = dgb_entry.dgb_value;
        slot.reference_block = reference_block;
        slot.expires_at = announcement.expires_at;
        Bip86ControlSignature signed_dgb_control;
        if (SignPaymasterBip86Control(wallet, dgb_entry.outpoint, dgb_entry.script_pub_key,
                                  GetAdmissionControlHash(identity.provider_id, sequence,
                                                          reference_block, slot.dgb_outpoint, slot.expires_at, false),
                                  signed_dgb_control) != Bip86ControlSigningError::NONE) {
            error = "PAYMASTER_ADMISSION_DGB_SIGNING_FAILED";
            return false;
        }
        slot.dgb_control_signature = std::move(signed_dgb_control.signature);
        if (needs_carriers) {
            const ProviderPoolEntry& carrier_entry{*carrier_entries[index]};
            const CWalletTx* carrier_tx{wallet.GetWalletTx(carrier_entry.outpoint.hash)};
            if (!carrier_tx || carrier_entry.outpoint.n >= carrier_tx->tx->vout.size() ||
                carrier_tx->tx->vout[carrier_entry.outpoint.n].scriptPubKey != carrier_entry.script_pub_key) {
                error = "PAYMASTER_ADMISSION_CARRIER_MISMATCH";
                return false;
            }
            slot.carrier_outpoint = carrier_entry.outpoint;
            slot.carrier_creating_tx = CMutableTransaction{*carrier_tx->tx};
            slot.carrier_value = carrier_entry.carrier_value;
            Bip86ControlSignature signed_carrier_control;
            if (SignPaymasterBip86Control(wallet, carrier_entry.outpoint, carrier_entry.script_pub_key,
                                      GetAdmissionControlHash(identity.provider_id, sequence,
                                                              reference_block, slot.carrier_outpoint, slot.expires_at, true),
                                      signed_carrier_control) != Bip86ControlSigningError::NONE) {
                error = "PAYMASTER_ADMISSION_CARRIER_SIGNING_FAILED";
                return false;
            }
            slot.carrier_control_signature = std::move(signed_carrier_control.signature);
        }
        announcement.admission_slots.push_back(std::move(slot));
    }
    // Publish the one canonical encoding receivers store and relay; creating
    // transactions are bound by txid, so their witnesses carry no evidence.
    NormalizeAnnouncementTransport(announcement);
    announcement.identity_signature.resize(64);
    if (!ValidateAnnouncementSize(announcement, error)) return false;
    if (!identity_key.SignSchnorr(GetAnnouncementSignatureHash(announcement),
                                  announcement.identity_signature, nullptr, GetRandHash())) {
        error = "PAYMASTER_ANNOUNCEMENT_SIGNING_FAILED";
        return false;
    }
    return true;
}

bool BuildRestrictedServiceDescriptor(
    CWallet& wallet,
    const ProviderIdentityRecord& identity,
    const ProviderPolicy& policy,
    const std::vector<ProviderPoolEntry>& pool_entries,
    const CService& endpoint,
    const XOnlyPubKey& sponsor_authorization_key,
    const std::string& sponsor_display_name,
    const uint256& genesis_hash,
    const uint256& reference_block,
    int64_t now,
    int64_t expires_at,
    RestrictedServiceDescriptor& descriptor,
    std::string& error)
{
    descriptor = {};
    // Retained extension code; no descriptor/signature/sequence may be issued
    // while restricted sponsorship is unavailable.
    if (!CheckNewSponsorshipScope(SponsorshipScope::RESTRICTED, error)) return false;
    if (policy.sponsorship_scope != SponsorshipScope::RESTRICTED ||
        policy.funding_models != FUNDING_MODEL_SPONSORED || policy.fee_rate_bps != 0 ||
        !sponsor_authorization_key.IsFullyValid() ||
        !IsValidPaymasterDisplayName(sponsor_display_name) || expires_at <= now ||
        TimeDeltaExceeds(expires_at, now, ANNOUNCEMENT_TTL_SECONDS)) {
        error = "PAYMASTER_INVALID_RESTRICTED_DESCRIPTOR_PARAMETERS";
        return false;
    }

    // Reuse the public admission proof builder, but never publish the
    // resulting announcement. Control signatures bind the durable sequence;
    // the descriptor signature then binds those proofs to the restricted
    // policy, endpoint, and sponsor key.
    ProviderPolicy proof_policy = policy;
    proof_policy.sponsorship_scope = SponsorshipScope::PUBLIC;
    Announcement proof;
    if (!BuildPaymasterAnnouncement(wallet, identity, proof_policy, pool_entries, endpoint,
                                    genesis_hash, reference_block, now,
                                    proof_policy.funding_models, proof, error)) {
        return false;
    }

    descriptor.genesis_hash = genesis_hash;
    descriptor.provider_id = identity.provider_id;
    descriptor.p2p_endpoint = endpoint;
    descriptor.policy_hash = GetProviderPolicyHash(policy);
    descriptor.offer_id = GetOfferId(identity, descriptor.policy_hash, FundingModel::SPONSORED);
    descriptor.sponsor_authorization_key = sponsor_authorization_key;
    descriptor.sponsor_display_name = sponsor_display_name;
    descriptor.expires_at = expires_at;
    descriptor.admission_sequence = proof.sequence;
    descriptor.min_confirmations = proof.min_confirmations;
    descriptor.minimum_liquidity_proof = std::move(proof.admission_slots);

    CKey identity_key;
    ProviderIdentityRecord stored_identity;
    descriptor.provider_identity_signature.resize(64);
    if (!GetPaymasterIdentityKey(wallet, identity_key, stored_identity, error) ||
        stored_identity.provider_id != identity.provider_id ||
        !identity_key.SignSchnorr(GetRestrictedDescriptorSignatureHash(descriptor),
                                  descriptor.provider_identity_signature, nullptr, GetRandHash())) {
        if (error.empty()) error = "PAYMASTER_RESTRICTED_DESCRIPTOR_SIGNING_FAILED";
        return false;
    }
    error.clear();
    return true;
}

} // namespace wallet
