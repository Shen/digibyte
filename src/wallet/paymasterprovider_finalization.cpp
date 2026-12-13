// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Exact wallet transaction finalization, conflict evidence and durable commit recovery. */

#include <wallet/paymasterprovider.h>

#include <chainparams.h>
#include <index/txindex.h>
#include <logging/timer.h>
#include <node/context.h>
#include <node/transaction.h>
#include <paymaster/error.h>
#include <paymaster/psbt.h>
#include <paymaster/validation.h>
#include <primitives/block.h>
#include <tinyformat.h>
#include <validation.h>
#include <wallet/digidollarwallet.h>
#include <wallet/paymasterapplication_internal.h>
#include <wallet/paymasterconflicts.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterprovider_internal.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/paymastersessionindex.h>
#include <wallet/paymasterstore.h>
#include <wallet/paymasterstore_internal.h>
#include <wallet/transaction.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

namespace wallet {
using namespace DigiDollar::Paymaster;
namespace {

using paymaster_provider::CanonicalBytes;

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

bool PersistWalletRecord(CWallet& wallet, const CWalletTx& saved, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    const auto& transaction = saved.tx;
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
        CanonicalBytes(durable) == CanonicalBytes(saved);
    if (!persisted && !WalletBatch{wallet.GetDatabase()}.WriteTx(saved)) {
        error = "PAYMASTER_WALLET_TRANSACTION_DATABASE_WRITE";
        return false;
    }
    return true;
}

bool PersistExactWalletRecord(CWallet& wallet,
    const CTransactionRef& transaction, std::string& error,
    const uint256& consensus_wtxid)
{
    AssertLockHeld(wallet.cs_wallet);
    const auto* saved = transaction ? wallet.GetWalletTx(transaction->GetHash()) : nullptr;
    if (!saved || !MatchWalletFinalRecord(*saved, transaction, consensus_wtxid, error)) {
        if (!saved) error = "PAYMASTER_FINAL_TRANSACTION_MISSING";
        return false;
    }
    return PersistWalletRecord(wallet, *saved, error);
}

bool UpdateWalletDDState(CWallet& wallet, const CTransactionRef& transaction, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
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
            return PersistExactWalletRecord(wallet, transaction, error, consensus_wtxid);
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
    return PersistExactWalletRecord(wallet, transaction, error, consensus_wtxid);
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
    {
        // AddToWallet also runs the incoming DD hook for new or changed
        // rows. Respect its recursive wallet -> DD -> chain lock order.
        auto* dd_wallet = wallet.GetDDWallet();
        LOCK(dd_wallet && IsDigiDollarTransaction(*transaction) ? &dd_wallet->cs_dd_wallet : nullptr);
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
    }
    // cs_wallet still serializes wallet callbacks. DD processing can
    // itself inspect the chain, so take its lock outside the pool locks.
    if (!UpdateWalletDDState(wallet, transaction, error)) return false;
    if (failure) *failure = PaymasterFinalizationFailure::NONE;
    return true;
}

bool PersistExactPaymasterWalletTransaction(CWallet& wallet,
    const CTransactionRef& transaction, std::string& error,
    const uint256& consensus_wtxid)
{
    LOCK(wallet.cs_wallet);
    return PersistExactWalletRecord(wallet, transaction, error, consensus_wtxid) &&
        UpdateWalletDDState(wallet, transaction, error);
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
    PaymasterFinalizationFailure* failure, bool& relay_submitted, const PaymentSession* client_payment)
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
    const auto submit = [&] {
        return BroadcastExactDurableTransaction(wallet, *node, transaction, error, broadcast_mode);
    };
    TransactionError broadcast;
    if (client_payment) {
        // A return can be signed while the original is being preflighted.
        // Serialize its last veto with local submission. The node does not
        // wait for callbacks here. Keep chain/index waits outside this lock.
        LOCK(wallet.cs_wallet);
        if (!paymaster_store::internal::ClientPaymentRelayAllowed(PaymasterStore{wallet}, *client_payment, error)) {
            if (!error.empty()) return false;
            if (preflight.presence == ExactFinalTransactionPresence::MEMPOOL ||
                preflight.presence == ExactFinalTransactionPresence::STEMPOOL) {
                if (failure) *failure = PaymasterFinalizationFailure::NONE;
                return true;
            }
            error = "PAYMASTER_FINAL_BROADCAST_DEFERRED";
            return false;
        }
        broadcast = submit();
    } else {
        broadcast = submit();
    }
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
static bool ReconcileUncommittedProviderAttempt(
    CWallet& wallet,
    const ProviderAttempt& attempt,
    int64_t now,
    bool& settled,
    std::string& error)
{
    settled = false;
    PaymasterStore store{wallet};
    if (attempt.version == ProviderAttempt::PROVIDER_FIRST_VERSION) {
        CMutableTransaction original;
        uint256 authority;
        if (!paymaster_store::internal::LoadProviderFirstSignedTemplate(attempt, now, original, authority, error)) return false;
        PaymasterFeeReplacementHistory history;
        std::vector<uint256> variants;
        WalletBatch batch{wallet.GetDatabase()};
        if (!paymaster_store::internal::LoadFeeReplacementHistory(batch, attempt, now, history, variants, error)) return false;
        variants.insert(variants.begin(), attempt.unsigned_txid);
        CTransactionRef observed_original;
        for (const auto& txid : variants) {
            const auto transaction = paymaster_app::FindLocalPaymasterFinal(wallet, txid);
            if (!transaction) continue;
            if (txid == attempt.unsigned_txid) observed_original = transaction;
            ExactFinalTransactionPreflight observed;
            std::string observation_error;
            if (PreflightExactPaymasterFinalTransaction(wallet, transaction, ExactFinalTxIndexMode::NONBLOCKING,
                    observed, observation_error) && observed.presence == ExactFinalTransactionPresence::CONFIRMED) {
                settled = store.RecordConfirmedProviderFirstPayment(attempt.attempt_id, transaction, observed, now, error);
                return settled;
            }
        }
        // The wallet can already hold the client's fully signed original,
        // even though no confirmation has created a provider commit. Prove
        // that exact copy and reauthenticate its witnesses at settlement.
        if (!observed_original) observed_original = MakeTransactionRef(original);
        const auto proof = ObservePaymasterInputConflict(wallet, *observed_original, attempt.provider_id,
                                                        authority, now, error);
        if (!proof) {
            if (error == "PAYMASTER_CONFLICT_PROOF_NOT_SETTLED") error.clear();
            return error.empty();
        }
        if (variants.size() > 1 &&
            !paymaster_store::internal::IsExternalPaymasterConflict(*proof, variants, error)) return error.empty();
        settled = store.SettleProviderFirstConflict(attempt.attempt_id, *proof, now, error);
        return settled;
    }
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
        if (!ReconcileUncommittedProviderAttempt(wallet, attempt, now, settled, attempt_error)) {
            wallet.WalletLogPrintf("Paymaster provider-signed reconciliation deferred: %s\n", attempt_error);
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
    const auto* index = node && node->chainman ? node->chainman->m_blockman.LookupBlockIndex(m_inclusion.block_hash) : nullptr;
    if (!node || !node->chainman || !node->chainman->ActiveChain().Tip() ||
        node->chainman->ActiveChain().Tip()->GetBlockHash() != m_tip ||
        !wallet.HasLastBlockHeight() || wallet.GetLastBlockHash() != m_tip ||
        !index || index->nTx != m_inclusion.transactions || !node->chainman->ActiveChain().Contains(index) ||
        node->chainman->ActiveChain().Height() - index->nHeight + 1 < DEFAULT_REORG_SAFETY_DEPTH) {
        error = "PAYMASTER_CONFLICT_CHAIN_CHANGED";
        return false;
    }
    error.clear();
    return true;
}

bool PaymasterInputConflictProof::RecordClientSpends(CWallet& wallet, Span<const COutPoint> inputs, std::string& error) const
{
    AssertLockHeld(wallet.cs_wallet);
    // A prior AddToWallet failure can leave a confirmed row only in
    // memory. Recheck all distinct spenders, including those recovered
    // on earlier passes, before the reservation checkpoint can advance.
    std::set<uint256> checked;
    const COutPoint shared{m_record.shared_input_hash, m_record.shared_input_index};
    const bool spends_user = std::find(inputs.begin(), inputs.end(), shared) != inputs.end();
    if (spends_user) checked.insert(Winner());
    for (const auto& input : inputs) {
        const auto* spender = wallet.GetSpendingTx(input, /*confirmed_only=*/true);
        if (spender && checked.insert(spender->GetHash()).second &&
            !PersistWalletRecord(wallet, *spender, error)) return false;
    }
    if (!spends_user) return true;
    const auto* saved = wallet.GetWalletTx(Winner());
    const auto* confirmed = saved ? saved->state<TxStateConfirmed>() : nullptr;
    if (confirmed) {
        // AddToWallet requires a confirmed row to agree with its block and
        // position. Leave conflicting observations for wallet synchronization.
        if (confirmed->confirmed_block_hash != m_inclusion.block_hash ||
            confirmed->position_in_block != static_cast<int>(m_inclusion.position)) {
            error = "PAYMASTER_CONFLICT_CHAIN_CHANGED";
            return false;
        }
        return PersistWalletRecord(wallet, *saved, error);
    }

    // Older wallets could miss a transfer with neither an owned output
    // nor a positive DGB debit. Insert the actual block transaction,
    // including its witness, before releasing the corresponding DD hold.
    CBlock block;
    int height{-1};
    bool active{false};
    interfaces::FoundBlock found;
    found.height(height).inActiveChain(active);
    // Reuse the block scan's witness. Only previously archived evidence
    // needs a disk read, since a Merkle branch binds the txid alone.
    if (!m_block_winner) found.data(block);
    if (!wallet.chain().findBlock(m_inclusion.block_hash, found) || !active || height < 0 ||
        (!m_block_winner && m_inclusion.position >= block.vtx.size())) {
        error = "PAYMASTER_CONFLICT_BLOCK_UNAVAILABLE";
        return false;
    }
    const auto& winner = m_block_winner ? m_block_winner : block.vtx[m_inclusion.position];
    if (!winner || winner->GetHash() != Winner()) {
        error = "PAYMASTER_CONFLICT_PROOF_INVALID";
        return false;
    }
    if (!Recheck(wallet, error)) return false;
    const TxStateConfirmed state{m_inclusion.block_hash, height, static_cast<int>(m_inclusion.position)};
    const auto* observed = wallet.AddToWallet(winner, state);
    if (!observed) {
        error = "PAYMASTER_WALLET_TRANSACTION_DATABASE_WRITE";
        return false;
    }
    return PersistWalletRecord(wallet, *observed, error);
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
    const uint256& authority, int64_t now, std::string& error, Span<const COutPoint> direct_inputs)
{
    error.clear();
    LOCK(wallet.cs_wallet);
    auto* node = wallet.chain().context();
    if (!node || !node->chainman || now <= 0) { error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE"; return std::nullopt; }
    PaymasterConflictClosure saved;
    const auto status = WalletBatch{wallet.GetDatabase()}.ReadPaymasterConflictClosureWithStatus(original.GetHash(), saved);
    if (status == DatabaseReadStatus::FOUND) {
        const COutPoint shared{saved.shared_input_hash, saved.shared_input_index};
        if (!direct_inputs.empty() && (!saved.blocked_ancestors.empty() ||
            std::find(direct_inputs.begin(), direct_inputs.end(), shared) == direct_inputs.end())) return std::nullopt;
        return VerifyPaymasterInputConflict(wallet, original, provider, authority, saved, error);
    }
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
        if (!BuildPaymasterConflictInclusion(block, original, record, direct_inputs)) return std::nullopt;
        auto proof = VerifyPaymasterInputConflict(wallet, original, provider, authority, record, error);
        if (proof) proof->m_block_winner = block.vtx.at(proof->m_inclusion.position);
        return proof;
    };
    const uint256 scan_key = PaymasterConflictScanKey(authority, original.GetHash(), original.GetWitnessHash(), !direct_inputs.empty());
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
    if (auto inherited = direct_inputs.empty() ? ancestor_conflict(original, 0) : std::nullopt) {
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

bool paymaster_store::internal::IsExternalPaymasterConflict(const PaymasterInputConflictProof& proof,
    const std::vector<uint256>& family, std::string& error)
{
    error.clear();
    return std::find(family.begin(), family.end(), proof.Winner()) == family.end();
}

static bool ReconcileCommittedReplacementBudget(CWallet& wallet, WalletBatch& batch,
    const ProviderCommitRecord& commit, const PaymasterFeeReplacementHistory& history, int64_t now,
    std::vector<uint256>& conflict_candidates, std::string& error)
{
    using namespace paymaster_store::internal;
    AssertLockHeld(wallet.cs_wallet);
    conflict_candidates.clear();
    uint256 attempt_id;
    ProviderAttempt attempt;
    ProviderCommitArtifacts artifacts;
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse quote;
    CollaborativePSBTTemplate original;
    std::vector<uint256> variants;
    if (batch.ReadPaymasterTemplateWithStatus(commit.template_commitment, attempt_id) != DatabaseReadStatus::FOUND ||
        batch.ReadPaymasterAttemptWithStatus(attempt_id, attempt) != DatabaseReadStatus::FOUND ||
        !ValidateProviderCommitArtifacts(attempt, commit, artifacts, error) ||
        !LoadAttemptAuthorizationArtifacts(attempt, request, quote, original, error) ||
        !ValidatePaymasterFeeReplacementHistory(history, request.intent, quote.quote, original,
            attempt.provider_identity_key, now, variants, error) ||
        !history.variants.back().response ||
        (commit.HasReplacementAuthorization() && std::find(variants.begin(), variants.end(), commit.final_txid) == variants.end())) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
        return false;
    }

    LOCK(cs_main);
    ExactFinalArtifact selected;
    ExactFinalObservation observation;
    if (!DecodeExactFinalArtifact(commit.final_transaction, commit.final_txid, selected, error) ||
        !ObserveExactWalletArtifact(wallet, selected, observation, error)) return false;
    std::optional<DGBSatoshis> confirmed_fee;
    if (observation.confirmation_depth > 0) {
        if (!IsActiveChainFinalCopy(wallet, wallet.GetWalletTx(commit.final_txid), CTransaction{artifacts.final_transaction})) {
            error = "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH";
            return false;
        }
        confirmed_fee = artifacts.network_fee;
    } else {
        variants.insert(variants.begin(), attempt.unsigned_txid);
        for (const auto& txid : variants) {
            if (txid == commit.final_txid) continue;
            const auto candidate = paymaster_app::FindLocalPaymasterFinal(wallet, txid);
            if (!candidate) continue;
            ExactFinalTransactionPreflight current;
            std::string observation_error;
            if (PreflightExactPaymasterFinalTransaction(wallet, candidate, ExactFinalTxIndexMode::NONBLOCKING,
                    current, observation_error) && current.presence == ExactFinalTransactionPresence::CONFIRMED) {
                return PaymasterStore{wallet}.RecordConfirmedProviderFirstPayment(attempt_id, candidate, current, now, error);
            }
        }
        // A disconnected payment can also lose to an unrelated spender.
        // Defer the bounded disk scan until cs_main is released.
        if (!observation.in_mempool) conflict_candidates = std::move(variants);
    }

    ProviderBudgetLedger ledger;
    if (!batch.ReadPaymasterProviderBudgetLedger(ledger) || !ValidateProviderBudgetLedger(ledger, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_PROVIDER_BUDGET_STATE";
        return false;
    }
    const auto entry = std::find_if(ledger.reservations.begin(), ledger.reservations.end(),
        [&](const ProviderBudgetReservation& reservation) { return reservation.commit_key == commit.commit_key; });
    if (entry == ledger.reservations.end() || !entry->HasReplacementLiability() ||
        entry->OutstandingNetworkFee() != history.variants.back().approval.terms.network_fee.value) {
        error = "PAYMASTER_REPLACEMENT_BUDGET_BINDING";
        return false;
    }
    if ((confirmed_fee && entry->state == BudgetReservationState::SPENT && entry->SettledNetworkFee() == confirmed_fee->value) ||
        (!confirmed_fee && entry->state == BudgetReservationState::RESERVED)) return true;
    if (!UpdateProviderReplacementBudget(ledger, commit.commit_key, confirmed_fee, now, error)) return false;
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterProviderBudgetLedger(ledger)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    return CommitWithPaymasterAuthorizationProtection(wallet, batch, true, error);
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
        PaymasterFeeReplacementHistory replacements;
        std::vector<uint256> conflict_candidates;
        const auto replacement_status = batch.ReadPaymasterFeeReplacementHistory(commit.commit_key, replacements);
        if (replacement_status == DatabaseReadStatus::FOUND) {
            if (!ReconcileCommittedReplacementBudget(wallet, batch, commit, replacements, now, conflict_candidates, error)) return false;
            if (conflict_candidates.empty()) {
                page.Complete(commit.commit_key);
                return true;
            }
        } else if (replacement_status != DatabaseReadStatus::NOT_FOUND || commit.HasReplacementAuthorization()) {
            error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
            return false;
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
            if (!conflict_candidates.empty() &&
                !paymaster_store::internal::IsExternalPaymasterConflict(*proof, conflict_candidates, error)) return error.empty();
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
    bool provider_first{false};
    if (store.GetAttemptByTemplateCommitment(commit.template_commitment,
                                             attempt)) {
        provider_first = attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST;
        if (provider_first) broadcast_mode = ExactFinalBroadcastMode::OBSERVE_ONLY;
        if (provider_first && commit.HasReplacementAuthorization()) {
            ProviderCommitArtifacts artifacts;
            if (!ValidateProviderCommitArtifacts(attempt, commit, artifacts, result.error)) return result;
            decoded = std::move(artifacts.final_transaction);
        } else if (!ValidateProviderCommitForExecution(attempt, commit, recovery_now, decoded, result.error)) {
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
    if (provider_first) return result;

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

} // namespace wallet
