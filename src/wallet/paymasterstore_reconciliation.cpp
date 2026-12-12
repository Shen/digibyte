// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Durable final rebroadcast, wallet reconciliation, reorgs, and pruning. */

#include <wallet/paymasterstore.h>
#include <wallet/paymastersessionindex.h>

#include <logging/timer.h>
#include <wallet/paymasterstore_internal.h>
#include <wallet/digidollarwallet.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterprovider.h>
#include <wallet/paymasterconflicts.h>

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
#include <txmempool.h>
#include <util/time.h>
#include <version.h>
#include <validation.h>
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

bool paymaster_store::internal::IsNodeValidatedFinalCopy(const CWallet& wallet,
    const CWalletTx* record, const CTransaction& copy)
{
    AssertLockHeld(cs_main);
    const auto* node = wallet.chain().context();
    if (!node || !node->chainman) return false;
    const uint256 txid{copy.GetHash()};
    const uint256 wtxid{copy.GetWitnessHash()};
    for (const CTxMemPool* pool : {node->mempool.get(), node->stempool.get()}) {
        if (!pool) continue;
        const CTransactionRef pooled = pool->get(txid);
        if (pooled && pooled->GetWitnessHash() == wtxid) return true;
    }
    return IsActiveChainFinalCopy(wallet, record, copy);
}

bool paymaster_store::internal::IsActiveChainFinalCopy(const CWallet& wallet,
    const CWalletTx* record, const CTransaction& copy)
{
    AssertLockHeld(cs_main);
    const auto* node = wallet.chain().context();
    if (!node || !node->chainman) return false;
    // A block never changes its transactions, so the copy in the active-chain
    // block that the wallet row names is the one consensus accepted.
    const auto* confirmed = record ? record->state<TxStateConfirmed>() : nullptr;
    if (!confirmed) return false;
    const CBlockIndex* index = node->chainman->ActiveChain()[confirmed->confirmed_block_height];
    if (!index || index->GetBlockHash() != confirmed->confirmed_block_hash) return false;
    CBlock block;
    if (!node->chainman->m_blockman.ReadBlockFromDisk(block, *index)) return false;
    return std::any_of(block.vtx.begin(), block.vtx.end(), [&](const CTransactionRef& included) {
        return included->GetHash() == copy.GetHash() && included->GetWitnessHash() == copy.GetWitnessHash();
    });
}

bool paymaster_store::internal::ObserveExactWalletArtifact(const CWallet& wallet,
                                const ExactFinalArtifact& artifact,
                                ExactFinalObservation& observation,
                                std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    observation = {};
    if (artifact.txid.IsNull()) return true;
    const auto wallet_tx = wallet.mapWallet.find(artifact.txid);
    if (wallet_tx == wallet.mapWallet.end()) return true;
    const CTransactionRef& record = wallet_tx->second.tx;
    const bool exact = record && CanonicalBytes(*record) == artifact.bytes &&
                       record->GetWitnessHash() == artifact.wtxid;
    if (!record || (!exact && !IsSamePaymasterFinalTemplate(*record, CTransaction{artifact.transaction}))) {
        error = "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH";
        return false;
    }
    const auto* node = wallet.chain().context();
    if (!node || !node->chainman) {
        error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE";
        return false;
    }
    LOCK(cs_main);
    // The wallet keeps the first bytes it saw for a txid. Another witness for
    // the same template is the same payment only while the node holds exactly
    // that copy; an unvalidated local witness is never payment evidence.
    if (!exact && !IsNodeValidatedFinalCopy(wallet, &wallet_tx->second, *record)) {
        error = "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH";
        return false;
    }
    const auto& chain = node->chainman->ActiveChain();
    // Native wallet state may lag a disconnect or contain an interrupted old
    // observation. Height arithmetic alone is not current confirmation evidence.
    if (const auto* confirmed = wallet_tx->second.state<TxStateConfirmed>()) {
        const auto* block = chain[confirmed->confirmed_block_height];
        if (block && block->GetBlockHash() == confirmed->confirmed_block_hash)
            observation.confirmation_depth = chain.Height() - block->nHeight + 1;
    } else if (const auto* conflicted = wallet_tx->second.state<TxStateConflicted>()) {
        const auto* block = chain[conflicted->conflicting_block_height];
        if (block && block->GetBlockHash() == conflicted->conflicting_block_hash)
            observation.confirmation_depth = -(chain.Height() - block->nHeight + 1);
    }
    observation.in_mempool = wallet_tx->second.InMempool();
    if (observation.confirmation_depth == 0 && !observation.in_mempool) {
        const auto* node = wallet.chain().context();
        if (node && node->stempool) {
            const CTransactionRef stem_transaction = node->stempool->get(artifact.txid);
            if (stem_transaction) {
                // A stem entry passed the node's own admission checks.
                if (!IsSamePaymasterFinalTemplate(*stem_transaction, CTransaction{artifact.transaction})) {
                    error = "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH";
                    return false;
                }
                // RefreshMempoolStatus uses the same accepted-pool semantics:
                // a current stem entry is accepted without being confirmed.
                observation.in_mempool = true;
            }
        }
    }
    error.clear();
    return true;
}

bool paymaster_store::internal::ValidateExactObservedTransaction(const CWallet& wallet,
                                      const CTransaction& transaction,
                                      const ExactFinalArtifact& artifact,
                                      std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    if (artifact.txid.IsNull() || transaction.GetHash() != artifact.txid) {
        return false;
    }
    if (CanonicalBytes(transaction) != artifact.bytes ||
        transaction.GetWitnessHash() != artifact.wtxid) {
        const auto record = wallet.mapWallet.find(artifact.txid);
        if (!IsSamePaymasterFinalTemplate(transaction, CTransaction{artifact.transaction}) ||
            !WITH_LOCK(cs_main, return IsNodeValidatedFinalCopy(wallet,
                record == wallet.mapWallet.end() ? nullptr : &record->second, transaction))) {
            error = "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH";
            return false;
        }
    }
    error.clear();
    return true;
}

static bool MatchesClientSignature(const ProviderAttempt& attempt, const UserAuthorizationRecord& authorization)
{
    return authorization.version == UserAuthorizationRecord::CURRENT_VERSION &&
           authorization.commit_key == attempt.commit_key &&
           authorization.attempt_id == attempt.attempt_id &&
           authorization.canonical_psbt_hash == Hash(attempt.user_signed_psbt) &&
           authorization.accepted_at > 0 &&
           authorization.accepted_at >= attempt.client_manifest_accepted_at &&
           authorization.retry_until == attempt.retry_until;
}

bool paymaster_store::internal::ValidatePrunedClientFinalFee(WalletBatch& batch, const PaymentSession& session,
    const ProviderAttempt& attempt, const ClientFeeLedger& ledger, std::string& error)
{
    // Both signing orders persist the final and spend its fee in one
    // transaction. The ledger clock, not the current wall clock, controls
    // pruning. Never use an incoming result to stand in for that prior final.
    UserAuthorizationRecord authorization;
    if (session.final_txid.IsNull() || session.final_txid != attempt.final_txid ||
        session.session_id != attempt.session_id ||
        attempt.client_manifest.request_id != session.request_id ||
        attempt.client_manifest.canonical_request_hash != session.canonical_request_hash ||
        attempt.client_manifest.user_dd_inputs != session.user_inputs ||
        !batch.ReadPaymasterUserAuthorization(attempt.commit_key, authorization) ||
        !MatchesClientSignature(attempt, authorization) ||
        (attempt.client_manifest.service_fee.value != 0 &&
            !TimeDeltaExceeds(ledger.accounting_time_high_water, authorization.accepted_at, PROVIDER_BUDGET_WINDOW_SECONDS))) {
        error = "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING";
        return false;
    }
    CMutableTransaction final_transaction;
    return ValidateClientFinalForObservation(attempt, Hash(attempt.final_transaction), final_transaction, error);
}

static bool LoadClientSignedTemplate(const ProviderAttempt& attempt, CMutableTransaction& transaction,
    std::string& error, const CTransactionRef& known_final = {})
{
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse response;
    CollaborativePSBTTemplate trusted;
    PartiallySignedTransaction signed_psbt;
    std::string decode_error;
    if (!LoadAttemptAuthorizationArtifacts(attempt, request, response, trusted, error) ||
        !ValidateClientAuthorizationManifest(attempt.client_manifest, request.intent,
            response.quote, attempt.capacity_snapshot, trusted, error) ||
        !DecodeRawPSBT(signed_psbt, MakeByteSpan(attempt.user_signed_psbt), decode_error) ||
        CanonicalBytes(signed_psbt) != attempt.user_signed_psbt || !signed_psbt.tx ||
        !ValidateCollaborativePSBT(signed_psbt, trusted, CollaborativeSignatureStage::USER_SIGNED, error)) {
        if (error.empty()) error = "PAYMASTER_CLIENT_FEE_AUTHORIZATION_MISMATCH";
        return false;
    }
    if (known_final) {
        transaction = CMutableTransaction{*known_final};
        return ValidateFinalCollaborativeTransaction(transaction, attempt.unsigned_txid,
                                                     known_final->GetWitnessHash(), trusted, error);
    }
    transaction = std::move(*signed_psbt.tx);
    return true;
}

bool paymaster_store::internal::RestoreClientRecoveryFeeReservations(
    WalletBatch& batch, ClientFeeLedger& ledger, int64_t now,
    bool& changed, std::string& error, const PaymentSession* recovery_session)
{
    if (now <= 0 || !ValidateClientFeeLedger(ledger, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
        return false;
    }
    std::vector<PaymentSession> sessions;
    if (recovery_session) {
        sessions.push_back(*recovery_session);
    } else if (!batch.ListPaymasterSessions(sessions)) {
        error = "PAYMASTER_SESSION_DATABASE_READ";
        return false;
    }
    for (const PaymentSession& session : sessions) {
        if (session.provider_side || session.recovery_txid.IsNull() || session.user_inputs.empty()) continue;
        bool recovery_validated{false};
        for (const uint256& attempt_id : session.attempt_ids) {
            ProviderAttempt attempt;
            if (batch.ReadPaymasterAttemptWithStatus(attempt_id, attempt) != DatabaseReadStatus::FOUND ||
                attempt.session_id != session.session_id) {
                error = "PAYMASTER_CLIENT_FEE_ATTEMPT_MISSING";
                return false;
            }
            // Unsigned abandoned offers are not liabilities. Already spent
            // fees keep their accounting date and must never be charged twice.
            if (attempt.user_signed_psbt.empty()) continue;
            const auto entry = std::find_if(ledger.reservations.begin(), ledger.reservations.end(),
                [&](const ClientFeeReservation& fee) { return fee.commit_key == attempt.commit_key; });
            if (entry != ledger.reservations.end() && entry->state != BudgetReservationState::RELEASED) continue;
            if (!recovery_validated) {
                ExactFinalArtifact recovery;
                if (!LoadRecoveryFinalArtifact(batch, session, recovery, error)) return false;
                recovery_validated = true;
            }

            // A provider-first client only signs a complete final. A user-first
            // final may also have been stored before the recovery. Neither
            // spent fee becomes an open reservation when its row ages out.
            if (attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST ||
                (entry == ledger.reservations.end() && !attempt.final_txid.IsNull())) {
                if (entry != ledger.reservations.end()) {
                    error = "PAYMASTER_CLIENT_FEE_RESERVATION_CONFLICT";
                    return false;
                }
                if (!ValidatePrunedClientFinalFee(batch, session, attempt, ledger, error)) return false;
                continue;
            }

            if (attempt.accepted_client_manifest_id.IsNull() ||
                attempt.accepted_client_manifest_id != attempt.client_manifest.manifest_id ||
                attempt.client_manifest_accepted_at <= 0 ||
                attempt.client_manifest.request_id != session.request_id ||
                attempt.client_manifest.session_id != session.session_id ||
                attempt.client_manifest.canonical_request_hash != session.canonical_request_hash ||
                attempt.client_manifest.user_dd_inputs != session.user_inputs) {
                error = "PAYMASTER_CLIENT_FEE_AUTHORIZATION_MISMATCH";
                return false;
            }
            const DDCents fee = attempt.client_manifest.service_fee;
            // Older user-first clients released this fee at one confirmation.
            // Reconstruct the open liability from the accepted user signature.
            CMutableTransaction transaction;
            if (!LoadClientSignedTemplate(attempt, transaction, error)) return false;
            const int64_t effective_now = std::max({now, ledger.accounting_time_high_water,
                                                  attempt.client_manifest_accepted_at});
            if (entry != ledger.reservations.end()) {
                if (entry->service_fee != fee) {
                    error = "PAYMASTER_CLIENT_FEE_RESERVATION_CONFLICT";
                    return false;
                }
                entry->state = BudgetReservationState::RESERVED;
                entry->updated_at = effective_now;
            } else {
                ledger.reservations.push_back({ClientFeeReservation::CURRENT_VERSION,
                    attempt.commit_key, fee, BudgetReservationState::RESERVED,
                    attempt.client_manifest_accepted_at, effective_now});
            }
            // Reinstating an existing signature may exceed a newly lowered cap.
            // Keep that exposure visible; ReserveClientFee then denies any new
            // allowance. Never use the cap to discard an existing liability.
            ledger.accounting_time_high_water = effective_now;
            if (!ValidateClientFeeLedger(ledger, error)) return false;
            changed = true;
        }
    }
    return ValidateClientFeeLedger(ledger, error);
}

bool PaymasterSessionObservation::PaymentConfirmed(SessionState state) const
{
    const bool verified_recipients = payment.recipient_vout.has_value() ||
        (payment.recipient_script.empty() && payment.recipient_amount.value > 0);
    return state != SessionState::FAILED && state != SessionState::CONFLICTED &&
           state != SessionState::CANCELED_SAFE && payment.details_available &&
           verified_recipients && payment.observation_available &&
           payment.confirmations > 0 && recovery.confirmations <= 0;
}

ClientPaymentOutcome PaymasterSessionObservation::Outcome(SessionState state, bool observed) const
{
    if (state == SessionState::FAILED || state == SessionState::CONFLICTED) return ClientPaymentOutcome::ATTENTION;
    if (state == SessionState::CANCELED_SAFE) {
        return observed && !recovery.txid.IsNull() && recovery.details_available && recovery.observation_available && recovery.confirmations > 0
            ? ClientPaymentOutcome::RECOVERED : ClientPaymentOutcome::CANCELED;
    }
    if (!observed) return ClientPaymentOutcome::UNKNOWN;
    if ((state == SessionState::MEMPOOL || state == SessionState::CONFIRMED) &&
        !payment.txid.IsNull() && PaymentConfirmed(state)) {
        return ClientPaymentOutcome::PAID;
    }
    return ClientPaymentOutcome::PENDING;
}

std::string_view ClientPaymentOutcomeName(ClientPaymentOutcome outcome)
{
    switch (outcome) {
    case ClientPaymentOutcome::UNKNOWN: return "unknown";
    case ClientPaymentOutcome::PENDING: return "pending";
    case ClientPaymentOutcome::PAID: return "paid";
    case ClientPaymentOutcome::RECOVERED: return "recovered";
    case ClientPaymentOutcome::CANCELED: return "canceled";
    case ClientPaymentOutcome::ATTENTION: return "attention";
    }
    return "unknown";
}

std::string_view PaymasterSessionObservation::Status(SessionState state) const
{
    if (state == SessionState::CONFLICTED) return "conflicted";
    if (state == SessionState::FAILED) return "failed";
    // A confirmed recovery normally conflicts with the original payment.
    if (state == SessionState::CANCELED_SAFE || recovery.confirmations > 0) return "canceled";
    if (payment.confirmations < 0) return "conflicted";
    return PaymentConfirmed(state) ? "success" : "pending";
}

namespace {
bool ObserveClientPaymentAlternatives(const CWallet& wallet, WalletBatch& batch, const ProviderAttempt& attempt,
    ExactFinalArtifact& payment, ExactFinalObservation& observation, std::optional<DGBSatoshis>& replacement_fee,
    int64_t now, std::string& error, bool* replacement_family = nullptr)
{
    AssertLockHeld(wallet.cs_wallet);
    AssertLockHeld(cs_main);
    replacement_fee.reset();
    PaymasterFeeReplacementHistory history;
    std::vector<uint256> variants;
    if (!LoadFeeReplacementHistory(batch, attempt, now, history, variants, error)) return false;
    if (replacement_family) *replacement_family = !variants.empty();
    if (!ObserveExactWalletArtifact(wallet, payment, observation, error)) return false;
    for (size_t i{0}; i < variants.size(); ++i) {
        const auto& variant = history.variants[i];
        if (variant.final_transaction.empty()) continue;
        ExactFinalArtifact artifact;
        ExactFinalObservation candidate;
        if (!DecodeExactFinalArtifact(variant.final_transaction, variants[i], artifact, error) ||
            !ObserveExactWalletArtifact(wallet, artifact, candidate, error)) return false;
        if (candidate.confirmation_depth == 0) {
            const auto* node = wallet.chain().context();
            const auto in_pool = [&](const CTxMemPool* pool) {
                if (!pool) return false;
                const auto transaction = pool->get(artifact.txid);
                return transaction && transaction->GetWitnessHash() == artifact.wtxid;
            };
            candidate.in_mempool = node && (in_pool(node->mempool.get()) || in_pool(node->stempool.get()));
        }
        if (candidate.confirmation_depth > 0) {
            if (!IsActiveChainFinalCopy(wallet, wallet.GetWalletTx(artifact.txid), CTransaction{artifact.transaction})) {
                error = "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH";
                return false;
            }
            if (observation.confirmation_depth > 0) {
                error = "PAYMASTER_MUTUALLY_EXCLUSIVE_FINALS_CONFIRMED";
                return false;
            }
        } else if (observation.confirmation_depth > 0 || !candidate.in_mempool) {
            continue;
        }
        payment = std::move(artifact);
        observation = candidate;
        replacement_fee = variant.approval.terms.network_fee;
    }
    return true;
}

// ObserveClientPaymentAlternatives authenticates each replacement against
// the original terms. Validate the original client authorization with its
// own witness, then apply those unchanged DD terms to the observed winner.
bool RecordObservedClientPaymentHistory(CWallet& wallet, const PaymentSession& session,
    const ProviderAttempt& attempt, const uint256& original_wtxid, const uint256& selected_txid,
    std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    auto* dd_wallet = wallet.GetDDWallet();
    if (!dd_wallet) return true;
    const auto* wallet_tx = wallet.GetWalletTx(selected_txid);
    if (wallet_tx && (wallet_tx->isAbandoned() || wallet.GetTxDepthInMainChain(*wallet_tx) < 0 ||
        (session.state != SessionState::STEMPOOL && session.state != SessionState::MEMPOOL &&
         session.state != SessionState::CONFIRMED))) return true;

    CMutableTransaction validated;
    const auto& manifest = attempt.client_manifest;
    if (attempt.session_id != session.session_id ||
        manifest.canonical_request_hash != session.canonical_request_hash ||
        !ValidateClientFinalForExecution(attempt, original_wtxid, validated, error)) {
        if (error.empty()) error = "PAYMASTER_CLIENT_HISTORY_ARTIFACTS_INVALID";
        return false;
    }
    if (!wallet_tx) {
        // A pool observation can precede wallet insertion. Only the original,
        // exact single-recipient row is eligible for legacy phantom cleanup.
        return selected_txid != session.final_txid || IsSponsoredBatchQuoteRequest(attempt.quote_request) ||
            dd_wallet->EraseUnsubmittedPaymasterSendHistory(selected_txid, manifest.recipient_script,
                manifest.recipient_amount.value + manifest.service_fee.value, error);
    }
    return RecordValidatedClientSend(wallet, session, attempt, selected_txid, error);
}
} // namespace

bool paymaster_store::internal::RecordValidatedClientSend(CWallet& wallet, const PaymentSession& session,
                                                         const ProviderAttempt& attempt, const uint256& txid,
                                                         std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    auto* dd_wallet = wallet.GetDDWallet();
    if (!dd_wallet) return true;
    const auto& manifest = attempt.client_manifest;
    if (session.provider_side || attempt.session_id != session.session_id ||
        manifest.canonical_request_hash != session.canonical_request_hash) {
        error = "PAYMASTER_CLIENT_HISTORY_ARTIFACTS_INVALID";
        return false;
    }
    return dd_wallet->RecordPaymasterSendHistory(txid, manifest.recipient_script,
        manifest.recipient_amount.value + manifest.service_fee.value, error,
        /*comment=*/{}, /*multiple_recipients=*/IsSponsoredBatchQuoteRequest(attempt.quote_request));
}

bool PaymasterStore::GetSessionObservation(
    const PaymentSession& session, PaymasterSessionObservation& observation,
    std::string& error) const
{
    observation = {};
    error.clear();
    LOCK(m_wallet.cs_wallet);
    LOCK(cs_main);
    // A wallet that has not processed a block yet has no tip to report.
    if (m_wallet.HasLastBlockHeight()) {
        observation.tip_hash = m_wallet.GetLastBlockHash();
        observation.tip_height = m_wallet.GetLastBlockHeight();
    }
    if (const auto* node = m_wallet.chain().context(); node && node->chainman) {
        if (const auto* tip = node->chainman->ActiveChain().Tip()) {
            observation.tip_hash = tip->GetBlockHash();
            observation.tip_height = tip->nHeight;
        }
    }
    observation.payment.txid = session.final_txid;
    observation.recovery.txid = session.recovery_txid;
    // Tombstones deliberately retain no payment proof. A stored terminal
    // state or transaction id alone must never become a receipt.
    if (session.provider_side || session.attempt_ids.empty()) return true;

    WalletBatch batch{m_wallet.GetDatabase()};
    ExactFinalArtifact payment;
    ExactFinalArtifact recovery;
    std::optional<ProviderAttempt> attempt;
    if (!LoadPaymentFinalArtifact(batch, session, payment, attempt, error) ||
        !LoadRecoveryFinalArtifact(batch, session, recovery, error)) return false;

    if (attempt) {
        CMutableTransaction validated;
        if (attempt->session_id != session.session_id ||
            attempt->client_manifest.canonical_request_hash != session.canonical_request_hash ||
            !ValidateClientFinalForObservation(*attempt, payment.wtxid, validated, error)) {
            if (error.empty()) error = "PAYMASTER_FINAL_SESSION_BINDING_MISMATCH";
            return false;
        }
        const auto& manifest = attempt->client_manifest;
        // Final validation already checks the exact DD outputs and order for a batch.
        if (!IsSponsoredBatchQuoteRequest(attempt->quote_request)) {
            const CTransaction transaction{validated};
            constexpr uint32_t recipient_index{0};
            CAmount amount{0};
            if (transaction.vout.empty() ||
                transaction.vout[recipient_index].scriptPubKey != manifest.recipient_script ||
                !DigiDollar::ExtractDDAmountFromTransaction(
                    transaction, COutPoint{payment.txid, recipient_index}, amount) ||
                amount != manifest.recipient_amount.value) {
                error = "PAYMASTER_RECIPIENT_OUTPUT_MISMATCH";
                return false;
            }
            observation.payment.recipient_vout = recipient_index;
            observation.payment.recipient_script = manifest.recipient_script;
        }
        observation.payment.recipient_amount = manifest.recipient_amount;
    }
    const auto observe = [&](const ExactFinalArtifact& artifact, const ExactFinalObservation& exact,
                             PaymasterTransactionObservation& result) {
        if (artifact.txid.IsNull()) return;
        result.txid = artifact.txid;
        result.details_available = true;
        const auto it = m_wallet.mapWallet.find(artifact.txid);
        result.observation_available = exact.in_mempool || it != m_wallet.mapWallet.end();
        result.confirmations = exact.confirmation_depth;
        result.in_mempool = exact.in_mempool;
        if (exact.confirmation_depth > 0 && it != m_wallet.mapWallet.end()) {
            if (const auto* confirmed = it->second.state<TxStateConfirmed>()) {
                result.block_hash = confirmed->confirmed_block_hash;
                result.block_height = confirmed->confirmed_block_height;
            }
        }
    };
    ExactFinalObservation payment_observation;
    ExactFinalObservation recovery_observation;
    if ((attempt && !ObserveClientPaymentAlternatives(m_wallet, batch, *attempt, payment, payment_observation,
            observation.payment.replacement_network_fee, GetTime(), error)) ||
        !ObserveExactWalletArtifact(m_wallet, recovery, recovery_observation, error)) return false;
    observe(payment, payment_observation, observation.payment);
    observe(recovery, recovery_observation, observation.recovery);
    return true;
}

bool PaymasterStore::ReconcileClientPaymentHistory(const std::string& request_id, std::string& error)
{
    error.clear();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    if (batch.ReadPaymasterSessionWithStatus(request_id, session) != DatabaseReadStatus::FOUND ||
        session.provider_side) {
        error = "PAYMASTER_CLIENT_HISTORY_SESSION_UNAVAILABLE";
        return false;
    }
    if (session.final_txid.IsNull() || !m_wallet.GetDDWallet()) return true;
    ExactFinalArtifact artifact;
    std::optional<ProviderAttempt> attempt;
    if (!LoadPaymentFinalArtifact(batch, session, artifact, attempt, error) || !attempt) {
        if (error.empty()) error = "PAYMASTER_CLIENT_HISTORY_ARTIFACTS_INVALID";
        return false;
    }
    const uint256 original_wtxid = artifact.wtxid;
    {
        LOCK(cs_main);
        ExactFinalObservation observation;
        std::optional<DGBSatoshis> replacement_fee;
        if (!ObserveClientPaymentAlternatives(m_wallet, batch, *attempt, artifact, observation,
                replacement_fee, GetTime(), error)) return false;
    }
    return RecordObservedClientPaymentHistory(m_wallet, session, *attempt, original_wtxid, artifact.txid, error);
}

bool paymaster_store::internal::ClientPaymentRelayAllowed(const PaymasterStore& store, const PaymentSession& session,
                                                        std::string& error)
{
    error.clear();
    AlternativeRecoveryRecord recovery;
    const auto status = store.GetAlternativeRecoveryWithStatus(session.request_id, recovery);
    if (status == DatabaseReadStatus::NOT_FOUND) return true;
    if (status != DatabaseReadStatus::FOUND || recovery.session_id != session.session_id ||
        !ValidateAlternativeRecoveryRecordShape(recovery, error)) {
        if (error.empty()) error = "PAYMASTER_RECOVERY_DATABASE_READ";
        return false;
    }
    return recovery.phase < AlternativeRecoveryPhase::USER_SIGNED;
}

bool PaymasterStore::ListClientDurableFinalTransactions(
    std::vector<CTransactionRef>& transactions,
    std::string& error) const
{
    return ListClientDurableFinalTransactions(transactions, error, false);
}

bool PaymasterStore::ListClientDurableFinalTransactions(
    std::vector<CTransactionRef>& transactions, std::string& error, bool bounded) const
{
    bool wrapped{false};
    return ListClientDurableFinalTransactions(transactions, error, bounded, false, wrapped);
}

bool PaymasterStore::ListClientDurableFinalTransactions(
    std::vector<CTransactionRef>& transactions, std::string& error, bool bounded, bool relay_scan, bool& wrapped) const
{
    wrapped = false;
    transactions.clear();
    error.clear();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    std::vector<PaymentSession> sessions;
    PaymasterScanPage page{m_wallet.GetDatabase(), relay_scan ? PaymasterScan::RELAY_CLIENT_FINALS : PaymasterScan::CLIENT_FINALS};
    std::string next;
    if (bounded ? !batch.ListPaymasterSessionsPage(page.after.request,
            PAYMASTER_BACKGROUND_SESSION_ROWS, PAYMASTER_BACKGROUND_SESSION_BYTES, sessions, next)
                : !batch.ListPaymasterSessions(sessions)) {
        error = "PAYMASTER_SESSION_DATABASE_READ";
        return false;
    }
    std::set<uint256> unique_wtxids;
    for (const PaymentSession& session : sessions) {
        if (session.provider_side || session.state == SessionState::FAILED ||
            (session.final_txid.IsNull() && session.recovery_txid.IsNull())) {
            continue;
        }
        ExactFinalArtifact payment_artifact;
        ExactFinalArtifact recovery_artifact;
        std::optional<ProviderAttempt> observed_attempt;
        if (!LoadPaymentFinalArtifact(batch, session, payment_artifact,
                                      observed_attempt, error) ||
            !LoadRecoveryFinalArtifact(batch, session, recovery_artifact,
                                       error)) {
            return false;
        }
        // A user-first payment observed on chain without a signed result
        // is observation-only. Provider-first commits use a separate signed
        // response, checked with the user authorization before submission in
        // ValidateClientDurableFinalForBroadcast.
        if (recovery_artifact.txid.IsNull() && observed_attempt &&
            observed_attempt->SigningOrder() != CollaborativeSigningOrder::PROVIDER_FIRST &&
            !batch.HasPaymasterResult(observed_attempt->commit_key)) continue;
        if (recovery_artifact.txid.IsNull() && !ClientPaymentRelayAllowed(*this, session, error)) {
            if (!error.empty()) return false;
            continue;
        }
        const ExactFinalArtifact& selected =
            !recovery_artifact.txid.IsNull() ? recovery_artifact : payment_artifact;
        if (selected.txid.IsNull() ||
            !unique_wtxids.insert(selected.wtxid).second) {
            continue;
        }
        transactions.push_back(MakeTransactionRef(selected.transaction));
    }
    if (bounded) page.Complete(next);
    wrapped = !bounded || next.empty();
    return true;
}

static bool ValidateStoredProviderFirstFinal(WalletBatch& batch, const PaymentSession& session,
    const ProviderAttempt& attempt, const CMutableTransaction& transaction, int64_t now, std::string& error)
{
    ProviderFirstSignatureResponse response;
    PaymasterQuoteRequest quote_request;
    PaymasterQuoteResponse quote_response;
    CollaborativePSBTTemplate trusted;
    PartiallySignedTransaction provider_psbt;
    if (attempt.privacy_profile == PrivacyProfile::HIGH ||
        batch.ReadPaymasterProviderFirstResponse(attempt.commit_key, response) != DatabaseReadStatus::FOUND ||
        !ValidateClientProviderFirstResponse(batch, session, attempt, response, std::max(now, attempt.updated_at),
            quote_request, quote_response, trusted, error) ||
        !DecodeRawPSBT(provider_psbt, MakeByteSpan(response.provider_psbt), error) ||
        !ValidateProviderFirstFinalWitnesses(transaction, trusted, provider_psbt, error)) {
        if (error.empty()) error = "PAYMASTER_PROVIDER_FIRST_CLIENT_FINAL_AUTHORITY";
        return false;
    }
    return true;
}

static bool ValidateStoredClientResult(const PaymasterResult& result, const ProviderAttempt& attempt,
    const uint256& txid, const uint256& wtxid, const std::vector<unsigned char>& bytes, std::string& error)
{
    if (!ValidatePaymasterResult(result, Params().GenesisBlock().GetHash(), attempt.provider_id,
            attempt.commit_key, attempt.provider_identity_key, 1, error) ||
        (result.status != PaymasterResultStatus::FINAL_COMMITTED &&
         result.status != PaymasterResultStatus::BROADCAST_ATTEMPTED) ||
        !result.txid || *result.txid != txid || !result.raw_transaction_hash || *result.raw_transaction_hash != wtxid ||
        !result.final_transaction || CanonicalBytes(*result.final_transaction) != bytes) {
        if (error.empty()) error = "PAYMASTER_FINAL_RESULT_BINDING_MISMATCH";
        return false;
    }
    return true;
}

bool PaymasterStore::ValidateClientDurableFinalForBroadcast(
    const CTransaction& transaction,
    int64_t now,
    const ExactFinalTransactionProof* final_proof,
    std::string& error) const
{
    error.clear();
    if (final_proof) {
        const auto* node = m_wallet.chain().context();
        if (!node || !node->chainman || !final_proof->Matches(transaction, *node->chainman, error)) {
            if (error.empty()) error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE";
            return false;
        }
    }
    const uint256 txid{transaction.GetHash()};
    const uint256 wtxid{transaction.GetWitnessHash()};
    const std::vector<unsigned char> final_bytes{CanonicalBytes(transaction)};
    if (txid.IsNull() || wtxid.IsNull() || now <= 0) {
        error = "PAYMASTER_CLIENT_FINAL_AUTHORIZATION_REQUIRED";
        return false;
    }

    std::optional<ProviderAttempt> payment_attempt;
    std::optional<PaymentSession> payment_session;
    std::optional<UserAuthorizationRecord> user_authorization;
    std::optional<PaymasterResult> persisted_payment_result;
    std::optional<AlternativeRecoveryRecord> alternative_recovery;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        std::vector<PaymentSession> sessions;
        if (!ListPaymasterFinalSessions(batch, m_wallet.GetDatabase(), txid, sessions)) {
            error = "PAYMASTER_SESSION_DATABASE_READ";
            return false;
        }

        size_t matching_bindings{0};
        for (const PaymentSession& session : sessions) {
            if (session.provider_side || session.state == SessionState::FAILED ||
                (session.final_txid.IsNull() && session.recovery_txid.IsNull())) {
                continue;
            }
            ExactFinalArtifact payment_artifact;
            ExactFinalArtifact recovery_artifact;
            std::optional<ProviderAttempt> observed_attempt;
            if (!LoadPaymentFinalArtifact(batch, session, payment_artifact,
                                          observed_attempt, error) ||
                !LoadRecoveryFinalArtifact(batch, session, recovery_artifact,
                                           error)) {
                return false;
            }
            const bool selected_recovery = !recovery_artifact.txid.IsNull();
            const ExactFinalArtifact& selected =
                selected_recovery ? recovery_artifact : payment_artifact;
            if (selected.txid != txid || selected.wtxid != wtxid ||
                selected.bytes != final_bytes) {
                continue;
            }
            if (++matching_bindings != 1) {
                error = "PAYMASTER_CLIENT_FINAL_AUTHORIZATION_CONFLICT";
                return false;
            }

            if (!selected_recovery) {
                if (!observed_attempt) {
                    error = "PAYMASTER_CLIENT_FINAL_AUTHORIZATION_REQUIRED";
                    return false;
                }
                if (observed_attempt->SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST) {
                    if (!ValidateStoredProviderFirstFinal(batch, session, *observed_attempt,
                            selected.transaction, now, error)) return false;
                } else {
                    PaymasterResult persisted_result;
                    if (!batch.ReadPaymasterResult(
                            observed_attempt->commit_key,
                            persisted_result)) {
                        error = batch.HasPaymasterResult(
                                    observed_attempt->commit_key) ?
                                    "PAYMASTER_PERSISTED_RESULT_CORRUPT" :
                                    "PAYMASTER_FINAL_RESULT_MISSING";
                        return false;
                    }
                    persisted_payment_result = std::move(persisted_result);
                }
                UserAuthorizationRecord authorization;
                if (!batch.ReadPaymasterUserAuthorization(
                        observed_attempt->commit_key, authorization)) {
                    error = "PAYMASTER_USER_AUTHORIZATION_MISSING";
                    return false;
                }
                user_authorization = std::move(authorization);
                payment_session = session;
                payment_attempt = std::move(*observed_attempt);
                continue;
            }

            uint256 alternative_id;
            AlternativeRecoveryRecord recovery;
            if (!batch.ReadPaymasterAlternativeRecoveryRequest(
                    session.request_id, alternative_id) ||
                !batch.ReadPaymasterAlternativeRecovery(alternative_id,
                                                        recovery) ||
                recovery.provider_side ||
                recovery.version != AlternativeRecoveryRecord::CURRENT_VERSION ||
                recovery.phase != AlternativeRecoveryPhase::FINAL_COMMITTED ||
                recovery.request_id != session.request_id ||
                recovery.session_id != session.session_id ||
                recovery.final_transaction != final_bytes ||
                recovery.expected_wtxid != wtxid) {
                error = "PAYMASTER_RECOVERY_AUTHORIZATION_REQUIRED";
                return false;
            }
            alternative_recovery = std::move(recovery);
        }
        if (matching_bindings != 1) {
            error = "PAYMASTER_CLIENT_FINAL_AUTHORIZATION_REQUIRED";
            return false;
        }
    }

    node::NodeContext* node = m_wallet.chain().context();
    if (!node || !node->chainman) {
        error = "PAYMASTER_NODE_CONTEXT_UNAVAILABLE";
        return false;
    }

    if (payment_attempt) {
        if (persisted_payment_result && !ValidateStoredClientResult(*persisted_payment_result,
                *payment_attempt, txid, wtxid, final_bytes, error)) return false;
        if (!user_authorization) {
            error = "PAYMASTER_USER_AUTHORIZATION_MISSING";
            return false;
        }
        CMutableTransaction validated_final;
        if (!ValidateClientFinalForExecution(
                *payment_attempt, wtxid, validated_final, error) ||
            CTransaction{validated_final} != transaction) {
            if (error.empty()) {
                error = "PAYMASTER_CLIENT_FINAL_AUTHORIZATION_MISMATCH";
            }
            return false;
        }
        // This exact final already has durable approval and both signatures.
        // A clock rollback cannot revoke historical authority.
        const int64_t authorization_time =
            payment_attempt->client_manifest_accepted_at;
        const int64_t observation_time{
            std::max(now, authorization_time)};
        if (!payment_session ||
            payment_attempt->session_id != payment_session->session_id ||
            payment_attempt->client_manifest.canonical_request_hash != payment_session->canonical_request_hash ||
            !HasAcceptedClientManifest(*payment_attempt, observation_time) ||
            payment_attempt->client_manifest_accepted_at > payment_session->updated_at) {
            error = "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED";
            return false;
        }
        const UserAuthorizationRecord& authorization = *user_authorization;
        if (!MatchesClientSignature(*payment_attempt, authorization)) {
            error = "PAYMASTER_USER_AUTHORIZATION_CONFLICT";
            return false;
        }
        if (!ValidateClientAuthorizationOwnership(
                m_wallet, payment_attempt->client_manifest, error)) {
            return false;
        }

        PaymasterCapacityRequest capacity_request;
        PaymasterCapacityProof capacity_proof;
        try {
            SpanReader request_stream{::PROTOCOL_VERSION,
                                      payment_attempt->capacity_request};
            request_stream >> capacity_request;
            CDataStream proof_stream{
                payment_attempt->capacity_snapshot.capacity_proof,
                SER_NETWORK, ::PROTOCOL_VERSION};
            proof_stream >> capacity_proof;
            if (!request_stream.empty() || !proof_stream.empty()) {
                throw std::ios_base::failure(
                    "trailing client capacity authority data");
            }
        } catch (const std::ios_base::failure&) {
            error = "PAYMASTER_CAPACITY_SNAPSHOT_ENCODING";
            return false;
        }
        if (CanonicalBytes(capacity_request) !=
                payment_attempt->capacity_request ||
            CanonicalBytes(capacity_proof) !=
                payment_attempt->capacity_snapshot.capacity_proof ||
            payment_attempt->capacity_snapshot.version !=
                ValidatedCapacitySnapshot::CURRENT_VERSION ||
            Hash(payment_attempt->capacity_request) !=
                payment_attempt->capacity_snapshot.request_hash) {
            error = "PAYMASTER_CAPACITY_SNAPSHOT_BINDING_MISMATCH";
            return false;
        }
        // Durable bytes alone cannot justify reconstructing spent prevouts.
        // Only the canonical preflight's transaction-bound evidence can do so.
        if (!ValidateAuthorizedCapacityRetryAgainstChainstate(
                capacity_proof, capacity_request,
                payment_attempt->provider_identity_key, *node->chainman,
                authorization_time, observation_time, final_proof, error)) {
            return false;
        }
        return true;
    }

    if (!alternative_recovery) {
        error = "PAYMASTER_RECOVERY_AUTHORIZATION_REQUIRED";
        return false;
    }
    const AlternativeRecoveryRecord& recovery = *alternative_recovery;
    if (!ValidateAlternativeRecoveryRecordShape(recovery, error) ||
        recovery.accepted_recovery_authorization_commitment.IsNull() ||
        recovery.accepted_recovery_authorization_commitment !=
            recovery.recovery_authorization.authorization_commitment ||
        recovery.recovery_authorization_accepted_at <= 0) {
        if (error.empty()) {
            error = "PAYMASTER_RECOVERY_AUTHORIZATION_REQUIRED";
        }
        return false;
    }
    const int64_t authorization_time =
        recovery.recovery_authorization_accepted_at;
    const int64_t observation_time{
        std::max(now, authorization_time)};
    if (!ValidateRecoveryAuthorizationManifest(
            recovery.recovery_authorization, recovery.recovery_request,
            recovery.recovery_response, authorization_time, error)) {
        return false;
    }

    AlternativeRecoveryParameters parameters;
    AlternativeRecoveryTemplate trusted;
    PartiallySignedTransaction unsigned_psbt;
    if (!BuildAlternativeRecoveryParametersFromRecord(
            m_wallet, recovery, parameters, error) ||
        !ValidateAuthorizedAlternativeRecoveryResponseTemplateAgainstChainstate(
            recovery.recovery_response, recovery.recovery_request,
            recovery.recovery_provider_identity_key, parameters, Params(),
            *node->chainman, authorization_time, observation_time,
            final_proof, trusted, unsigned_psbt, error)) {
        return false;
    }

    AlternativeRecoverySubmit submit;
    submit.genesis_hash = parameters.genesis_hash;
    submit.request_id = recovery.request_id;
    submit.session_id = recovery.session_id;
    submit.recovery_id = recovery.recovery_id;
    submit.recovery_provider_id = recovery.recovery_provider_id;
    submit.recovery_request_hash = recovery.recovery_request_hash;
    submit.recovery_commit_key =
        recovery.recovery_response.recovery_commit_key;
    submit.template_commitment =
        recovery.recovery_response.manifest.template_commitment;
    submit.user_psbt = recovery.user_signed_psbt;
    PartiallySignedTransaction user_psbt;
    if (!ValidateAuthorizedAlternativeRecoverySubmitAgainstChainstate(
            submit, recovery.recovery_response, trusted, parameters, Params(),
            *node->chainman, authorization_time, observation_time,
            final_proof, user_psbt, error)) {
        return false;
    }

    AlternativeRecoveryResultMessage result_message;
    result_message.request_id = recovery.request_id;
    result_message.session_id = recovery.session_id;
    result_message.recovery_id = recovery.recovery_id;
    result_message.recovery_request_hash = recovery.recovery_request_hash;
    result_message.result = recovery.signed_result;
    const PaymasterResult& result = recovery.signed_result;
    if ((result.status != PaymasterResultStatus::FINAL_COMMITTED &&
         result.status != PaymasterResultStatus::BROADCAST_ATTEMPTED) ||
        !result.txid || *result.txid != txid ||
        !result.raw_transaction_hash ||
        *result.raw_transaction_hash != wtxid ||
        !result.final_transaction ||
        CanonicalBytes(*result.final_transaction) != final_bytes) {
        if (error.empty()) error = "PAYMASTER_RECOVERY_FINAL_RESULT_REQUIRED";
        return false;
    }
    return ValidateDurableAlternativeRecoveryResultAgainstChainstate(
        result_message, recovery.recovery_response,
        recovery.recovery_provider_identity_key, 1, trusted, parameters,
        Params(), *node->chainman, authorization_time,
        std::max(now, result.updated_at), final_proof, error);
}

bool PaymasterStore::ReconcileFinalTransaction(const CTransaction& transaction,
                                               int confirmation_depth,
                                               bool in_mempool,
                                               int64_t now,
                                               std::string& error)
{
    error.clear();
    const uint256 txid{transaction.GetHash()};
    if (txid.IsNull() || now <= 0 ||
        (confirmation_depth != 0 && in_mempool)) {
        error = "PAYMASTER_INVALID_TRANSACTION_OBSERVATION";
        return false;
    }

    return ReconcileCurrentFinalTransaction(transaction,
        confirmation_depth >= DEFAULT_REORG_SAFETY_DEPTH || confirmation_depth <= -DEFAULT_REORG_SAFETY_DEPTH, now, error);
}

namespace {
struct ClientConflictCandidate {
    std::string request_id;
    CTransactionRef original;
    uint256 provider_id, commit_key;
    std::vector<COutPoint> direct_inputs;
    uint256 session_id;
};

// A DD transfer without wallet outputs may be absent from mapTxSpends.
// Either source can prompt a proof search, neither can settle a conflict.
// Prioritize untracked spends. Each proved winner is added to the wallet
// before the next bounded pass looks for another one.
bool FindClientConflictInputs(const CWallet& wallet, const PaymentSession& session,
                              bool require_user, std::vector<COutPoint>& direct_inputs)
{
    AssertLockHeld(wallet.cs_wallet);
    const auto* node = wallet.HaveChain() ? wallet.chain().context() : nullptr;
    LOCK(cs_main);
    bool spent{false};
    direct_inputs.clear();
    for (const auto& input : session.user_inputs) {
        if (wallet.GetSpendingTx(input, /*confirmed_only=*/true)) {
            spent = true;
        } else if (node && node->chainman) {
            auto& chainstate = node->chainman->ActiveChainstate();
            if (chainstate.CanFlushToDisk() && chainstate.CoinsTip().AccessCoin(input).IsSpent()) {
                direct_inputs.push_back(input);
                spent = true;
            }
        }
    }
    if (require_user && direct_inputs.empty()) direct_inputs = session.user_inputs;
    return spent;
}

std::optional<PaymasterInputConflictProof> ObserveClientConflict(CWallet& wallet,
    const ClientConflictCandidate& candidate, int64_t now, std::string& error)
{
    auto proof = ObservePaymasterInputConflict(wallet, *candidate.original, candidate.provider_id,
                                             candidate.commit_key, now, error, candidate.direct_inputs);
    if (!proof && (error == "PAYMASTER_CONFLICT_PROOF_NOT_SETTLED" || error == "PAYMASTER_CONFLICT_CHAIN_CHANGED" ||
                   error == "PAYMASTER_CONFLICT_BLOCK_UNAVAILABLE")) error.clear();
    return proof;
}
} // namespace

bool PaymasterStore::ReconcileCurrentFinalTransaction(const CTransaction& transaction,
    bool allow_final_prune, int64_t now, std::string& error, std::vector<uint256>* closed_clients)
{
    error.clear();
    const uint256 txid{transaction.GetHash()};

    std::vector<ClientConflictCandidate> conflicts;
    std::vector<std::string> prune;
    {
        LOCK(m_wallet.cs_wallet);
        // The same current chain must cover both final observations and the
        // persisted session transition. No index wait occurs in this section.
        WAIT_LOCK(cs_main, chain_lock);
        WalletBatch batch{m_wallet.GetDatabase()};
        std::vector<PaymentSession> sessions;
        if (!ListPaymasterFinalSessions(batch, m_wallet.GetDatabase(), txid, sessions)) {
            error = "PAYMASTER_SESSION_DATABASE_READ";
            return false;
        }
        for (PaymentSession& session : sessions) {
            const bool observed_recovery = session.recovery_txid == txid;
            const bool observed_payment = session.final_txid == txid;
            if ((!observed_payment && !observed_recovery) ||
                session.state == SessionState::FAILED) {
                continue;
            }
            if (observed_payment && observed_recovery) {
                error = "PAYMASTER_FINAL_TRANSACTION_ROLE_CONFLICT";
                return false;
            }

            ExactFinalArtifact payment_artifact;
            ExactFinalArtifact recovery_artifact;
            std::optional<ProviderAttempt> observed_attempt;
            if (!LoadPaymentFinalArtifact(batch, session, payment_artifact,
                                          observed_attempt, error) ||
                !LoadRecoveryFinalArtifact(batch, session, recovery_artifact,
                                           error)) {
                return false;
            }
            ExactFinalObservation payment_observation;
            ExactFinalObservation recovery_observation;
            if (observed_payment &&
                !ValidateExactObservedTransaction(m_wallet, transaction, payment_artifact, error)) {
                if (error.empty()) {
                    error = "PAYMASTER_FINAL_TRANSACTION_BINDING_MISMATCH";
                }
                return false;
            }
            const uint256 original_wtxid = payment_artifact.wtxid;
            bool replacement_family{false};
            std::optional<DGBSatoshis> replacement_fee;
            const bool payment_observed = !session.provider_side && observed_attempt
                ? ObserveClientPaymentAlternatives(m_wallet, batch, *observed_attempt, payment_artifact,
                    payment_observation, replacement_fee, now, error, &replacement_family)
                : ObserveExactWalletArtifact(m_wallet, payment_artifact, payment_observation, error);
            if (!payment_observed ||
                !ObserveExactWalletArtifact(m_wallet, recovery_artifact, recovery_observation, error)) return false;
            if (observed_recovery &&
                !ValidateExactObservedTransaction(m_wallet, transaction, recovery_artifact, error)) {
                if (error.empty()) {
                    error = "PAYMASTER_RECOVERY_FINAL_MISMATCH";
                }
                return false;
            }

            SessionState state;
            PendingPhase phase{PendingPhase::NONE};
            int final_depth{0};
            if (payment_observation.confirmation_depth > 0 &&
                recovery_observation.confirmation_depth > 0) {
                error = "PAYMASTER_MUTUALLY_EXCLUSIVE_FINALS_CONFIRMED";
                return false;
            }
            if (recovery_observation.confirmation_depth > 0) {
                state = SessionState::CANCELED_SAFE;
                final_depth = recovery_observation.confirmation_depth;
            } else if (payment_observation.confirmation_depth > 0) {
                state = SessionState::CONFIRMED;
                final_depth = payment_observation.confirmation_depth;
            } else if (recovery_observation.in_mempool) {
                state = SessionState::PENDING_PROVIDER;
                phase = PendingPhase::CANCEL_MEMPOOL;
            } else if (payment_observation.in_mempool) {
                state = SessionState::MEMPOOL;
            } else if (payment_observation.confirmation_depth < 0 ||
                       recovery_observation.confirmation_depth < 0) {
                state = SessionState::CONFLICTED;
            } else {
                state = SessionState::PENDING_PROVIDER;
                phase = PendingPhase::PENDING_NETWORK;
            }

            AttemptState attempt_state{AttemptState::CANDIDATE};
            if (observed_attempt) {
                if (payment_observation.confirmation_depth < 0) {
                    attempt_state = AttemptState::CONFLICTED;
                } else if (payment_observation.confirmation_depth > 0 ||
                           payment_observation.in_mempool) {
                    attempt_state = AttemptState::MEMPOOL;
                } else {
                    // The exact signed bytes remain durable and may be retried,
                    // but the transaction is not presently observed by the node.
                    attempt_state = AttemptState::BROADCAST;
                }
            }
            ClientFeeLedger client_fee_ledger;
            bool client_fee_changed{false};
            if (!session.provider_side && !session.recovery_txid.IsNull()) {
                const DatabaseReadStatus client_ledger_status =
                    batch.ReadPaymasterClientFeeLedgerWithStatus(
                        client_fee_ledger);
                if (client_ledger_status != DatabaseReadStatus::FOUND &&
                    client_ledger_status != DatabaseReadStatus::NOT_FOUND) {
                    error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
                    return false;
                }
                const bool have_client_ledger{
                    client_ledger_status == DatabaseReadStatus::FOUND};
                if (have_client_ledger) {
                    if (!RestoreClientRecoveryFeeReservations(batch, client_fee_ledger,
                            now, client_fee_changed, error, &session)) return false;
                    // Release only in the pruning transaction after its fresh
                    // observation check, together with the signed authority.
                }
            }
            const bool write_session = session.state != state ||
                                       session.pending_phase != phase;
            const bool write_attempt = observed_attempt &&
                                       observed_attempt->state != attempt_state;
            // A wallet conflict is only a locator. A final committed before
            // wallet insertion may lack even that locator, so schedule a
            // bounded proof search if an input appears spent.
            if (allow_final_prune && !session.provider_side && observed_attempt &&
                ((state == SessionState::CONFLICTED &&
                  std::min(payment_observation.confirmation_depth, recovery_observation.confirmation_depth) <= -DEFAULT_REORG_SAFETY_DEPTH) ||
                 (state == SessionState::PENDING_PROVIDER && phase == PendingPhase::PENDING_NETWORK &&
                  !m_wallet.GetWalletTx(session.final_txid)))) {
                uint256 recovery_id;
                const auto status = batch.ReadPaymasterAlternativeRecoveryRequestWithStatus(session.request_id, recovery_id);
                if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
                    error = "PAYMASTER_ALTERNATIVE_RECOVERY_INDEX_DATABASE_READ";
                    return false;
                }
                ClientConflictCandidate candidate{session.request_id, MakeTransactionRef(payment_artifact.transaction),
                                                  observed_attempt->provider_id, observed_attempt->commit_key, {}, session.session_id};
                const bool require_user = !session.recovery_txid.IsNull() || status == DatabaseReadStatus::FOUND;
                if (FindClientConflictInputs(m_wallet, session, require_user, candidate.direct_inputs) ||
                    state == SessionState::CONFLICTED) conflicts.push_back(std::move(candidate));
            }
            const auto record_and_check_pruning = [&] {
                // A later failure in this page must not strand an already
                // closed channel whose session can be pruned below.
                if (closed_clients && IsClientTransportClosed(session)) closed_clients->push_back(session.session_id);
                const bool can_prune = allow_final_prune && final_depth >= DEFAULT_REORG_SAFETY_DEPTH;
                if (session.provider_side || !observed_attempt) return can_prune;
                // Replacement publication and tip changes can switch the
                // active txid without changing either durable state. Retain
                // inactive wallet rows and classify the winner before pruning.
                if ((replacement_family || write_session || can_prune) &&
                    (state == SessionState::MEMPOOL || state == SessionState::CONFIRMED)) {
                    // The state is already committed. Keep cs_wallet but
                    // never acquire the DD history lock under cs_main.
                    REVERSE_LOCK(chain_lock);
                    std::string history_error;
                    if (!RecordObservedClientPaymentHistory(m_wallet, session, *observed_attempt,
                            original_wtxid, payment_artifact.txid, history_error)) {
                        // Keep the authenticated attempt for a later repair. A
                        // tombstone alone cannot reconstruct the outgoing row.
                        m_wallet.WalletLogPrintf("Paymaster payment history update deferred: %s\n", history_error);
                        return false;
                    }
                }
                if (state != SessionState::CONFIRMED) return can_prune;
                std::string outcome_error;
                if (!RecordProviderOutcome(observed_attempt->attempt_id, ReliabilityOutcome::SUCCESS,
                                            now, std::nullopt, outcome_error)) {
                    LogPrint(BCLog::WALLETDB, "Paymaster confirmed outcome could not be saved: %s\n", outcome_error);
                }
                return can_prune;
            };
            if (!write_session && !write_attempt && !client_fee_changed) {
                if (record_and_check_pruning()) prune.push_back(session.request_id);
                continue;
            }
            if (write_session) {
                if (!ApplyState(session, state, StateRule::CHAIN_OBSERVATION)) {
                    error = "PAYMASTER_INVALID_SESSION_TRANSITION";
                    return false;
                }
                session.pending_phase = phase;
                session.updated_at = std::max(session.updated_at, now);
            }
            if (write_attempt) {
                // The node observed the exact final this attempt stores. That
                // is the evidence for adopting a provider final not yet
                // recorded, before applying the observation itself.
                if ((CanAdoptProviderFinal(observed_attempt->state) &&
                     !ApplyState(*observed_attempt, AttemptState::PROVIDER_SIGNED, StateRule::PROVIDER_FINAL)) ||
                    !ApplyState(*observed_attempt, attempt_state, StateRule::CHAIN_OBSERVATION)) {
                    error = "PAYMASTER_INVALID_ATTEMPT_TRANSITION";
                    return false;
                }
                observed_attempt->updated_at =
                    std::max(observed_attempt->updated_at, now);
            }
            if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
            if ((write_attempt &&
                 !batch.WritePaymasterAttempt(*observed_attempt)) ||
                (write_session && !batch.WritePaymasterSession(session)) ||
                (client_fee_changed &&
                 !batch.WritePaymasterClientFeeLedger(client_fee_ledger))) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
            if (!batch.TxnCommit()) {
                error = "PAYMASTER_DATABASE_COMMIT";
                return false;
            }
            if (record_and_check_pruning()) prune.push_back(session.request_id);
        }
    }
    for (const std::string& request_id : prune) {
        bool pruned{false};
        if (!PruneSession(request_id, error, 0, pruned, nullptr, nullptr, {}, now)) return false;
    }
    // Block reads and ancestor discovery must not inherit the chain lock.
    for (const auto& candidate : conflicts) {
        const auto proof = ObserveClientConflict(m_wallet, candidate, now, error);
        if (!proof) {
            if (!error.empty()) return false;
            continue;
        }
        bool pruned{false};
        if (!PruneSession(candidate.request_id, error, 0, pruned, nullptr, nullptr, {}, now, &*proof)) return false;
        if (pruned && closed_clients) closed_clients->push_back(candidate.session_id);
    }
    return true;
}

bool PaymasterStore::CompleteClientConfirmedFinal(const std::string& request_id,
    int64_t now, bool& completed, std::string& error)
{
    completed = false;
    error.clear();
    PaymentSession session;
    AlternativeRecoveryRecord recovery;
    CTransactionRef transaction;
    {
        LOCK(m_wallet.cs_wallet);
        if (!GetSessionByRequestId(request_id, session)) {
            error = "PAYMASTER_SESSION_DATABASE_READ";
            return false;
        }
        if (session.provider_side || session.attempt_ids.empty()) return true;
        // Classify unreadable or foreign records exactly as the session view
        // does, so a refresh never reports them differently from the view.
        const auto status = GetAlternativeRecoveryWithStatus(request_id, recovery);
        if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
            error = status == DatabaseReadStatus::UNSUPPORTED_VERSION
                ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_RECOVERY_DATABASE_READ";
            return false;
        }
        if (status == DatabaseReadStatus::FOUND && recovery.session_id != session.session_id) {
            error = "PAYMASTER_RECOVERY_SESSION_CONFLICT";
            return false;
        }
        if (status == DatabaseReadStatus::FOUND && !ValidateAlternativeRecoveryRecordShape(recovery, error)) return false;
        if (status == DatabaseReadStatus::FOUND && recovery.phase == AlternativeRecoveryPhase::USER_SIGNED) {
            const auto* observed = m_wallet.GetWalletTx(recovery.recovery_response.manifest.unsigned_txid);
            if (observed && m_wallet.GetTxDepthInMainChain(*observed) >= DEFAULT_REORG_SAFETY_DEPTH) {
                transaction = observed->tx;
            }
        }
        // A signed recovery and the original spend the same user inputs, so
        // the original can still win that race; check it like any payment.
        if (!transaction) {
            if (!session.final_txid.IsNull()) return true;
            const uint256& attempt_id = session.attempt_ids.back();
            ProviderAttempt attempt;
            if (!GetAttempt(attempt_id, attempt) || attempt.attempt_id != attempt_id ||
                attempt.session_id != session.session_id) {
                error = "PAYMASTER_SESSION_ATTEMPT_DATABASE_READ";
                return false;
            }
            if (attempt.user_signed_psbt.empty() || !attempt.final_transaction.empty() ||
                (attempt.state != AttemptState::USER_SIGNED && attempt.state != AttemptState::USER_PSBT_ACCEPTED &&
                 attempt.state != AttemptState::AMBIGUOUS)) return true;
            return CompleteClientConfirmedPayment(request_id, attempt.attempt_id, now, completed, error);
        }
    }
    // Same local-completion contract as an ordinary payment: no remote result
    // is synthesized. Spent-prevout reconstruction requires the opaque exact
    // final proof, and every recovery signature/template check still runs.
    auto* node = m_wallet.chain().context();
    ExactFinalTransactionPreflight preflight;
    if (!node || !node->chainman || now <= 0 ||
        !ValidateAlternativeRecoveryRecordShape(recovery, error) ||
        !PreflightExactPaymasterFinalTransaction(m_wallet, transaction, ExactFinalTxIndexMode::NONBLOCKING, preflight, error)) {
        if (error.empty()) error = "PAYMASTER_RECOVERY_OBSERVATION_UNAVAILABLE";
        return false;
    }
    if (preflight.presence != ExactFinalTransactionPresence::CONFIRMED ||
        preflight.confirmation_depth < DEFAULT_REORG_SAFETY_DEPTH || !preflight.final_proof) return true;
    const auto authorization_time = recovery.recovery_authorization_accepted_at;
    const auto observation_time = std::max(now, authorization_time);
    AlternativeRecoveryParameters parameters;
    AlternativeRecoveryTemplate trusted;
    PartiallySignedTransaction unsigned_psbt, user_psbt;
    AlternativeRecoverySubmit submit;
    submit.genesis_hash = Params().GenesisBlock().GetHash();
    submit.request_id = request_id;
    submit.session_id = recovery.session_id;
    submit.recovery_id = recovery.recovery_id;
    submit.recovery_provider_id = recovery.recovery_provider_id;
    submit.recovery_request_hash = recovery.recovery_request_hash;
    submit.recovery_commit_key = recovery.recovery_response.recovery_commit_key;
    submit.template_commitment = recovery.recovery_response.manifest.template_commitment;
    submit.user_psbt = recovery.user_signed_psbt;
    if (!BuildAlternativeRecoveryParametersFromRecord(m_wallet, recovery, parameters, error) ||
        !ValidateAuthorizedAlternativeRecoveryResponseTemplateAgainstChainstate(recovery.recovery_response,
            recovery.recovery_request, recovery.recovery_provider_identity_key, parameters, Params(), *node->chainman,
            authorization_time, observation_time, &*preflight.final_proof, trusted, unsigned_psbt, error) ||
        !ValidateAuthorizedAlternativeRecoverySubmitAgainstChainstate(submit, recovery.recovery_response, trusted,
            parameters, Params(), *node->chainman, authorization_time, observation_time, &*preflight.final_proof, user_psbt, error) ||
        !ValidateAuthorizedFinalAlternativeRecoveryAgainstChainstate(CMutableTransaction{*transaction}, transaction->GetWitnessHash(),
            trusted, parameters, Params(), *node->chainman, authorization_time, observation_time, &*preflight.final_proof, error)) return false;
    // At the existing safety depth complete and prune atomically, retaining the
    // request tombstone/recovery txid. Never publish an intermediate fake FINAL.
    return PruneSession(request_id, error, 0, completed, &recovery, &*preflight.final_proof, transaction, now);
}

bool PaymasterStore::ReconcileFinalSessionsAtTip(int64_t now, std::string& error)
{
    std::vector<uint256> closed_clients;
    return ReconcileFinalSessionsAtTip(now, closed_clients, error);
}

bool PaymasterStore::ReconcileFinalSessionsAtTip(int64_t now,
    std::vector<uint256>& closed_clients, std::string& error)
{
    LOG_TIME_MILLIS_WITH_CATEGORY("Paymaster session reconciliation", BCLog::BENCH);
    error.clear();
    closed_clients.clear();
    if (now <= 0) {
        error = "PAYMASTER_INVALID_TRANSACTION_OBSERVATION";
        return false;
    }

    // Chain-tip maintenance is the wallet-wide expiry clock. It covers both
    // client and provider wallets, so stale unsigned authority is released
    // even when no Paymaster RPC is called again.
    size_t expired{0};
    if (!ExpireProviderQuotes(now, expired, error) ||
        !ExpireProviderCapacityReservations(now, expired, error) ||
        !CompactClientCapacitySnapshots(now, expired, error) ||
        !ExpireAlternativeRecoveries(now, expired, error)) {
        return false;
    }

    std::map<std::string, uint256> client_requests;
    std::vector<CTransactionRef> candidates;
    std::vector<ClientConflictCandidate> pending_observations;
    std::set<uint256> scheduled_wtxids;
    size_t pruned_unsigned{0};
    PaymasterScanPage page{m_wallet.GetDatabase(), PaymasterScan::RECONCILIATION};
    std::string next;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        std::vector<PaymentSession> sessions;
        if (!batch.ListPaymasterSessionsPage(page.after.request, PAYMASTER_BACKGROUND_SESSION_ROWS,
                PAYMASTER_BACKGROUND_SESSION_BYTES, sessions, next)) {
            error = "PAYMASTER_SESSION_DATABASE_READ";
            return false;
        }
        for (const PaymentSession& session : sessions) {
            if (IsClientTransportClosed(session)) {
                client_requests.emplace(session.request_id, session.session_id);
                closed_clients.push_back(session.session_id);
            }
            if (session.provider_side && session.state == SessionState::FAILED &&
                TimeDeltaExceeds(now, session.updated_at, CAPACITY_REPLAY_RETENTION_SECONDS) &&
                pruned_unsigned < MAX_PROVIDER_SESSION_PRUNES_PER_PASS) {
                bool pruned{false};
                if (!PruneSession(session.request_id, error, now, pruned)) return false;
                if (pruned) ++pruned_unsigned;
                continue;
            }
            if (!session.provider_side &&
                !session.attempt_ids.empty() &&
                (session.state == SessionState::AUTHORIZED ||
                 session.state == SessionState::PENDING_PROVIDER ||
                 session.state == SessionState::CONFLICTED ||
                 (!session.recovery_txid.IsNull() && session.state == SessionState::CANCELED_SAFE))) {
                ClientConflictCandidate pending{session.request_id, {}, {}, {}, {}, session.session_id};
                client_requests.emplace(session.request_id, session.session_id);
                // A USER-first signature can outlive a provider that never
                // returned its final. The signed template still commits to
                // every input, so a proved external DD spend defeats it.
                if (session.final_txid.IsNull() && session.state != SessionState::CANCELED_SAFE) {
                    ProviderAttempt attempt;
                    if (!batch.ReadPaymasterAttempt(session.attempt_ids.back(), attempt) || attempt.session_id != session.session_id) {
                        error = "PAYMASTER_SESSION_ATTEMPT_DATABASE_READ";
                        return false;
                    }
                    const auto* known = m_wallet.GetWalletTx(attempt.unsigned_txid);
                    if (!attempt.user_signed_psbt.empty() && attempt.final_txid.IsNull() &&
                        attempt.SigningOrder() == CollaborativeSigningOrder::USER_FIRST &&
                        (!known || m_wallet.GetTxDepthInMainChain(*known) <= -DEFAULT_REORG_SAFETY_DEPTH) &&
                        (FindClientConflictInputs(m_wallet, session, /*require_user=*/true, pending.direct_inputs) || known)) {
                        CMutableTransaction original;
                        if (!LoadClientSignedTemplate(attempt, original, error, known ? known->tx : nullptr)) return false;
                        pending.original = MakeTransactionRef(std::move(original));
                        pending.provider_id = attempt.provider_id;
                        pending.commit_key = attempt.commit_key;
                    }
                }
                pending_observations.push_back(std::move(pending));
            }
            if (session.state == SessionState::FAILED ||
                (session.final_txid.IsNull() && session.recovery_txid.IsNull())) {
                continue;
            }
            if (!session.provider_side) client_requests.emplace(session.request_id, session.session_id);
            ExactFinalArtifact payment_artifact;
            ExactFinalArtifact recovery_artifact;
            std::optional<ProviderAttempt> observed_attempt;
            if (!LoadPaymentFinalArtifact(batch, session, payment_artifact,
                                          observed_attempt, error) ||
                !LoadRecoveryFinalArtifact(batch, session, recovery_artifact,
                                           error)) {
                return false;
            }
            const ExactFinalArtifact& selected =
                !recovery_artifact.txid.IsNull() ? recovery_artifact : payment_artifact;
            if (selected.txid.IsNull() ||
                !scheduled_wtxids.insert(selected.wtxid).second) {
                continue;
            }
            // Enumeration schedules exact identities, never financial
            // authority. Re-read both finals in the mutation's wallet lock.
            candidates.push_back(MakeTransactionRef(selected.transaction));
        }
    }

    // Chainstate preflight must not inherit the enumeration's wallet lock.
    for (const auto& candidate : pending_observations) {
        bool completed{false};
        if (!CompleteClientConfirmedFinal(candidate.request_id, now, completed, error)) return false;
        if (completed) {
            closed_clients.push_back(client_requests.at(candidate.request_id));
            continue;
        }
        if (!candidate.original) continue;
        const auto proof = ObserveClientConflict(m_wallet, candidate, now, error);
        if (!proof) {
            if (!error.empty()) return false;
            continue;
        }
        bool pruned{false};
        if (!PruneSession(candidate.request_id, error, 0, pruned, nullptr, nullptr, {}, now, &*proof)) return false;
        if (pruned) closed_clients.push_back(client_requests.at(candidate.request_id));
    }
    for (const CTransactionRef& candidate : candidates) {
        if (!ReconcileCurrentFinalTransaction(*candidate, true, now, error, &closed_clients)) {
            return false;
        }
    }
    // Include newly closed canonical records after observation and pruning.
    // Transport consumers need no retained attempts or recovery IDs.
    {
        LOCK(m_wallet.cs_wallet);
        for (const auto& [request_id, session_id] : client_requests) {
            PaymentSession session;
            if (!GetSessionByRequestId(request_id, session)) {
                error = "PAYMASTER_SESSION_DATABASE_READ";
                return false;
            }
            if (IsClientTransportClosed(session)) closed_clients.push_back(session_id);
        }
    }
    std::sort(closed_clients.begin(), closed_clients.end());
    closed_clients.erase(std::unique(closed_clients.begin(), closed_clients.end()), closed_clients.end());
    page.Complete(next);
    return true;
}

bool PaymasterStore::PruneFinalSession(const std::string& request_id, std::string& error)
{
    bool pruned{false};
    return PruneSession(request_id, error, /*unsigned_expiry_time=*/0, pruned);
}

bool PaymasterStore::SettleProviderConflict(const ProviderCommitRecord& candidate,
    const PaymasterInputConflictProof& proof, int64_t now, std::string& error)
{
    LOCK(m_wallet.cs_wallet);
    if (!CheckPaymasterProviderRestoreGuard(m_wallet, error)) return false;
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderCommitRecord commit;
    if (batch.ReadPaymasterProviderCommitWithStatus(candidate.commit_key, commit) != DatabaseReadStatus::FOUND ||
        !SameCommit(commit, candidate)) { error = "PAYMASTER_PROVIDER_COMMIT_CONFLICT"; return false; }
    uint256 attempt_id;
    const auto attempt_status = batch.ReadPaymasterTemplateWithStatus(commit.template_commitment, attempt_id);
    if (attempt_status == DatabaseReadStatus::FOUND) {
        ProviderAttempt attempt;
        PaymentSession session;
        if (!batch.ReadPaymasterAttempt(attempt_id, attempt) || !GetSessionBySessionId(attempt.session_id, session) ||
            !session.provider_side || attempt.commit_key != commit.commit_key) {
            error = "PAYMASTER_PROVIDER_COMMIT_ATTEMPT_CONFLICT";
            return false;
        }
        bool pruned{false};
        return PruneSession(session.request_id, error, 0, pruned, nullptr, nullptr, {}, now, &proof) && pruned;
    }
    if (attempt_status != DatabaseReadStatus::NOT_FOUND) { error = "PAYMASTER_TEMPLATE_DATABASE_READ"; return false; }
    AlternativeRecoveryRecord recovery;
    ProviderBudgetLedger budget;
    ProviderIdentityRecord identity;
    CMutableTransaction transaction;
    std::vector<COutPoint> sources;
    if (!batch.ReadPaymasterAlternativeRecovery(commit.quote_id, recovery) ||
        !batch.ReadPaymasterIdentity(identity) || identity.provider_id != commit.provider_id ||
        !ValidateProviderAlternativeRecoveryCommitBinding(recovery, commit, transaction, sources, error) ||
        !ValidatePaymasterResult(recovery.signed_result, Params().GenesisBlock().GetHash(), commit.provider_id,
            commit.commit_key, identity.identity_key, 1, error) ||
        !batch.ReadPaymasterProviderBudgetLedger(budget) ||
        !ValidateRetainedProviderRecoveryBudget(batch, recovery, budget, error)) return false;
    AlternativeRecoveryParameters parameters;
    if (!BuildAlternativeRecoveryParametersFromRecord(m_wallet, recovery, parameters, error)) return false;
    LOCK(cs_main);
    if (!proof.Recheck(m_wallet, CTransaction{transaction}, commit.provider_id,
            (HashWriter{} << commit).GetHash(), error)) return false;
    std::vector<ProviderPoolEntry> pool;
    if (!batch.ReadPaymasterProviderPool(pool) || !PreparePaymasterConflictPool(m_wallet, batch,
            CTransaction{transaction}, sources, commit.commit_key, now, false, pool, error)) return false;
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterConflictClosure(proof.Record()) || !batch.WritePaymasterProviderPool(pool) ||
        !batch.ArchivePaymasterAlternativeRecovery(recovery)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    if (!batch.TxnCommit()) return Abort(batch, error, "PAYMASTER_DATABASE_COMMIT");
    return true;
}

static bool LoadProviderFirstExposure(const ProviderAttempt& attempt, int64_t now,
    const PaymasterInputConflictProof* proof, CMutableTransaction& transaction, uint256& authority, std::string& error)
{
    error.clear();
    authority.SetNull();
    if (attempt.version != ProviderAttempt::PROVIDER_FIRST_VERSION || attempt.state != AttemptState::QUOTED ||
        attempt.provider_signed_at <= 0 || attempt.provider_signed_at > attempt.updated_at ||
        !attempt.user_signed_psbt.empty() || !attempt.final_transaction.empty() || !attempt.final_txid.IsNull()) {
        error = "PAYMASTER_PROVIDER_FIRST_ATTEMPT_CONFLICT";
        return false;
    }
    PaymasterQuoteRequest request;
    PaymasterQuoteResponse quote;
    CollaborativePSBTTemplate trusted;
    if (!LoadAttemptAuthorizationArtifacts(attempt, request, quote, trusted, error) ||
        !ValidateProviderAuthorizationManifest(attempt.provider_manifest, request.intent, quote.quote, trusted, error)) return false;

    ProviderFirstSignatureResponse saved;
    if (!DecodeProviderFirstSignedAttemptResponse(attempt, saved, error) ||
        !ValidateProviderFirstSignatureArtifact(saved, request.intent, quote.quote,
                                               attempt.provider_identity_key, trusted, now, error)) return false;
    transaction = *trusted.psbt.tx;
    if (proof && proof->Record().witness_hash != CTransaction{transaction}.GetWitnessHash()) {
        ExactFinalArtifact observed;
        PartiallySignedTransaction provider_psbt;
        if (!DecodeExactFinalArtifact(proof->Record().original_transaction, attempt.unsigned_txid, observed, error) ||
            !ValidateFinalCollaborativeTransaction(observed.transaction, attempt.unsigned_txid,
                proof->Record().witness_hash, trusted, error) ||
            !DecodeRawPSBT(provider_psbt, MakeByteSpan(saved.provider_psbt), error) ||
            !ValidateProviderFirstFinalWitnesses(observed.transaction, trusted, provider_psbt, error)) return false;
        transaction = std::move(observed.transaction);
    }
    HashWriter hasher = TaggedHash("DigiByte Paymaster Provider-first Exposure v1");
    hasher << attempt.attempt_id << attempt.commit_key << Hash(attempt.provider_signed_result);
    authority = hasher.GetSHA256();
    return true;
}

bool paymaster_store::internal::LoadProviderFirstSignedTemplate(
    const ProviderAttempt& attempt, int64_t now, CMutableTransaction& transaction, uint256& authority, std::string& error)
{
    return LoadProviderFirstExposure(attempt, now, nullptr, transaction, authority, error);
}

static bool PrepareProviderFirstConflictBudget(WalletBatch& batch, const ProviderAttempt& attempt,
    const PaymasterInputConflictProof& proof, DGBSatoshis charged_fee, int64_t now,
    std::vector<ProviderPoolEntry>& pool, ProviderBudgetLedger& budget, std::string& error)
{
    AssertLockHeld(cs_main);
    PaymasterFeeReplacementHistory history;
    std::vector<uint256> variants;
    if (!LoadFeeReplacementHistory(batch, attempt, now, history, variants, error)) return false;
    if (variants.empty()) {
        // A missing history must never turn a replacement hold into an
        // ordinary spent row. Only an uncommitted single template uses this path.
        if (!attempt.final_txid.IsNull() || std::any_of(budget.reservations.begin(), budget.reservations.end(),
                [&](const auto& entry) { return entry.commit_key == attempt.commit_key && entry.HasReplacementLiability(); })) {
            error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
            return false;
        }
        return SpendProviderBudget(budget, attempt.commit_key, now, error);
    }

    // Every approved variant only changes the DGB change amount. The
    // conflict therefore defeats them all, unless it is itself a payment.
    // Rebuild this set here even if the earlier scan already checked it.
    auto family = variants;
    family.push_back(attempt.unsigned_txid);
    if (std::find(family.begin(), family.end(), proof.Record().transaction_id) == family.end() ||
        !IsExternalPaymasterConflict(proof, family, error)) {
        if (error.empty()) error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
        return false;
    }
    return RetireProviderReplacementFamily(attempt, history, variants, {}, charged_fee, now, pool, budget, error);
}

bool PaymasterStore::SettleProviderFirstConflict(const uint256& attempt_id,
    const PaymasterInputConflictProof& proof, int64_t now, std::string& error)
{
    LOCK(m_wallet.cs_wallet);
    if (!CheckPaymasterProviderRestoreGuard(m_wallet, error)) return false;
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderAttempt attempt;
    PaymentSession session;
    ProviderIdentityRecord identity;
    if (batch.ReadPaymasterAttemptWithStatus(attempt_id, attempt) != DatabaseReadStatus::FOUND ||
        !GetSessionBySessionId(attempt.session_id, session) || !session.provider_side ||
        session.state != SessionState::INPUTS_RESERVED || session.attempt_ids != std::vector<uint256>{attempt_id} ||
        !session.final_txid.IsNull() || !session.recovery_txid.IsNull() ||
        session.canonical_request_hash != Hash(attempt.quote_request) ||
        batch.ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND ||
        identity.provider_id != attempt.provider_id || identity.identity_key != attempt.provider_identity_key) {
        error = "PAYMASTER_PROVIDER_FIRST_ATTEMPT_CONFLICT";
        return false;
    }
    CMutableTransaction original;
    uint256 authority;
    if (!LoadProviderFirstExposure(attempt, now, &proof, original, authority, error) ||
        !ValidateProviderBudgetAuthorization(attempt, BudgetReservationState::RESERVED, true, error)) return false;

    auto sources = attempt.provider_manifest.provider_carrier_inputs;
    sources.insert(sources.end(), attempt.provider_manifest.provider_dgb_inputs.begin(),
                   attempt.provider_manifest.provider_dgb_inputs.end());
    ProviderBudgetLedger ledger;
    std::vector<ProviderPoolEntry> pool;
    if (!batch.ReadPaymasterProviderBudgetLedger(ledger) || !batch.ReadPaymasterProviderPool(pool) ||
        !ValidateProviderPoolEntries(pool, error)) {
        if (error.empty()) error = "PAYMASTER_PROVIDER_FIRST_CAPACITY_CONFLICT";
        return false;
    }
    if (!ValidateProviderPoolReservation(pool, attempt.commit_key, sources, error)) return false;
    LOCK(cs_main);
    const CTransaction transaction{original};
    if (!proof.Recheck(m_wallet, transaction, attempt.provider_id, authority, error) ||
        !PreparePaymasterConflictPool(m_wallet, batch, transaction, sources, attempt.commit_key, now,
                                     /*allow_uncommitted=*/true, pool, error) ||
        !PrepareProviderFirstConflictBudget(batch, attempt, proof, attempt.provider_manifest.network_fee,
            now, pool, ledger, error)) return false;
    if (!ApplyState(attempt, AttemptState::CONFLICTED, StateRule::PROVIDER_FIRST_CONFLICT) ||
        !ApplyState(session, SessionState::CONFLICTED, StateRule::PROVIDER_FIRST_CONFLICT)) {
        error = "PAYMASTER_PROVIDER_FIRST_ATTEMPT_CONFLICT";
        return false;
    }
    attempt.updated_at = std::max(attempt.updated_at, now);
    session.updated_at = std::max(session.updated_at, now);
    session.pending_phase = PendingPhase::NONE;
    if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
    if (!batch.WritePaymasterConflictClosure(proof.Record()) || !batch.WritePaymasterProviderPool(pool) ||
        !batch.WritePaymasterProviderBudgetLedger(ledger) || !batch.WritePaymasterAttempt(attempt) ||
        !batch.WritePaymasterSession(session)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
    return CommitWithPaymasterAuthorizationProtection(m_wallet, batch, true, error);
}

/** Authenticate the losing client family before the final chain recheck.
 * False with no error means the proof does not defeat every alternative. */
static bool ValidateClientConflict(CWallet& wallet, WalletBatch& batch, const PaymentSession& session,
    const ProviderAttempt& attempt, const std::optional<SelfRecoveryRecord>& recovery,
    const std::optional<AlternativeRecoveryRecord>& alternative, const PaymasterInputConflictProof& proof,
    int64_t now, CMutableTransaction& original, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    const auto& manifest = attempt.client_manifest;
    if (recovery.has_value() != !session.recovery_txid.IsNull() ||
        attempt.final_txid != session.final_txid || manifest.request_id != session.request_id ||
        manifest.session_id != session.session_id || manifest.canonical_request_hash != session.canonical_request_hash ||
        manifest.user_dd_inputs != session.user_inputs || attempt.client_manifest_accepted_at > session.updated_at ||
        !HasAcceptedClientManifest(attempt, std::max(now, attempt.updated_at)) ||
        !ValidateClientAuthorizationOwnership(wallet, manifest, error) ||
        proof.Record().transaction_id != attempt.unsigned_txid) {
        if (error.empty()) error = "PAYMASTER_CONFLICT_SESSION_BINDING";
        return false;
    }
    if (session.final_txid.IsNull()) {
        const auto* known = wallet.GetWalletTx(attempt.unsigned_txid);
        if (attempt.SigningOrder() != CollaborativeSigningOrder::USER_FIRST || !attempt.final_transaction.empty() ||
            (attempt.state != AttemptState::USER_SIGNED && attempt.state != AttemptState::USER_PSBT_ACCEPTED &&
             attempt.state != AttemptState::AMBIGUOUS) ||
            !LoadClientSignedTemplate(attempt, original, error, known ? known->tx : nullptr)) return false;
    } else if (!ValidateClientFinalForObservation(attempt, proof.Record().witness_hash, original, error) ||
               (attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST &&
                !ValidateStoredProviderFirstFinal(batch, session, attempt, original, now, error))) return false;

    // Each authenticated fee replacement changes only provider DGB change.
    // A competing input thus defeats them all, unless one is the winner.
    PaymasterFeeReplacementHistory history;
    std::vector<uint256> family;
    if (!LoadFeeReplacementHistory(batch, attempt, now, history, family, error)) return false;
    family.push_back(attempt.unsigned_txid);
    if (recovery || alternative || session.final_txid.IsNull()) {
        // A conflict on a provider input alone cannot retire a recovery.
        // Require the very same user outpoint in every signed alternative.
        const auto& record = proof.Record();
        const COutPoint shared{record.shared_input_hash, record.shared_input_index};
        if (!record.blocked_ancestors.empty() ||
            std::find(session.user_inputs.begin(), session.user_inputs.end(), shared) == session.user_inputs.end()) return false;
        const auto shares_input = [&](const auto& tx) {
            return std::any_of(tx.vin.begin(), tx.vin.end(), [&](const auto& input) { return input.prevout == shared; });
        };
        if (recovery) {
            ExactFinalArtifact artifact;
            if (recovery->user_inputs != session.user_inputs ||
                !LoadRecoveryFinalArtifact(batch, session, artifact, error) || !shares_input(artifact.transaction)) return false;
            family.push_back(artifact.txid);
        }
        if (alternative && alternative->phase >= AlternativeRecoveryPhase::USER_SIGNED) {
            const auto& approved = alternative->recovery_response.manifest;
            PartiallySignedTransaction psbt;
            if (approved.user_dd_inputs != session.user_inputs ||
                !DecodeRawPSBT(psbt, MakeByteSpan(alternative->user_signed_psbt), error) || !psbt.tx ||
                CanonicalBytes(psbt) != alternative->user_signed_psbt || psbt.tx->GetHash() != approved.unsigned_txid ||
                !shares_input(*psbt.tx) ||
                (alternative->phase == AlternativeRecoveryPhase::FINAL_COMMITTED &&
                 (!recovery || session.recovery_txid != approved.unsigned_txid))) return false;
            family.push_back(approved.unsigned_txid);
        }
    }
    if (!IsExternalPaymasterConflict(proof, family, error)) return false;
    return proof.RecordClientSpends(wallet, session.user_inputs, error);
}

bool PaymasterStore::PruneSession(const std::string& request_id, std::string& error,
                                 int64_t unsigned_expiry_time, bool& pruned,
                                 const AlternativeRecoveryRecord* observed_recovery,
                                 const ExactFinalTransactionProof* final_proof,
                                 const CTransactionRef& observed_transaction,
                                 int64_t observation_time,
                                 const PaymasterInputConflictProof* conflict_proof)
{
    error.clear();
    pruned = false;
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    PaymentSession session;
    const DatabaseReadStatus session_status =
        batch.ReadPaymasterSessionWithStatus(request_id, session);
    if (session_status != DatabaseReadStatus::FOUND) {
        error = PersistedReadError(
            session_status, "PaymentSession", session,
            "PAYMASTER_SESSION_NOT_FOUND",
            "PAYMASTER_INVALID_PERSISTED_SESSION");
        return false;
    }
    if (observed_recovery) {
        if (!final_proof || !observed_transaction || unsigned_expiry_time != 0 || session.provider_side ||
            observed_recovery->session_id != session.session_id || observed_recovery->request_id != request_id ||
            observed_recovery->recovery_request.user_dd_inputs != session.user_inputs ||
            (!session.recovery_txid.IsNull() && session.recovery_txid != observed_transaction->GetHash())) {
            error = "PAYMASTER_RECOVERY_OBSERVATION_BINDING_MISMATCH";
            return false;
        }
        if (!ApplyState(session, SessionState::CANCELED_SAFE, StateRule::CHAIN_OBSERVATION)) {
            error = "PAYMASTER_INVALID_SESSION_TRANSITION";
            return false;
        }
        session.recovery_txid = observed_transaction->GetHash();
    }
    const bool client_conflict = conflict_proof && !session.provider_side;
    if (conflict_proof) {
        if (session.attempt_ids.empty() ||
            (session.provider_side && (session.attempt_ids.size() != 1 || !session.recovery_txid.IsNull())) ||
            ((!client_conflict || !session.final_txid.IsNull()) &&
             session.final_txid != conflict_proof->Record().transaction_id)) {
            error = "PAYMASTER_CONFLICT_SESSION_BINDING";
            return false;
        }
        if (client_conflict) {
            // Until pruning even a terminal conflict is reversible. An old
            // backup may lack later signatures from the original wallet.
            int64_t restored_at{0};
            if (!GetClientRestoredAt(restored_at, error)) return false;
            if (restored_at > 0 && session.created_at <= restored_at) return true;
            if (session.state != SessionState::CONFLICTED && session.state != SessionState::PENDING_PROVIDER &&
                !(session.final_txid.IsNull() && session.state == SessionState::AUTHORIZED)) return true;
        }
        if (!ApplyState(session, SessionState::CONFLICTED, StateRule::CHAIN_OBSERVATION)) {
            error = "PAYMASTER_INVALID_SESSION_TRANSITION";
            return false;
        }
        session.pending_phase = PendingPhase::NONE;
    }
    if (session.state == SessionState::CONFLICTED && !conflict_proof) {
        error = "PAYMASTER_CONFLICT_PROOF_REQUIRED";
        return false;
    }
    if (!IsTerminal(session.state)) {
        error = "PAYMASTER_SESSION_NOT_FINAL";
        return false;
    }
    const bool prune_unsigned = unsigned_expiry_time > 0;
    if (prune_unsigned && session.provider_side && !CheckPaymasterProviderRestoreGuard(m_wallet, error)) return false;
    if (prune_unsigned &&
        (!session.provider_side || session.state != SessionState::FAILED ||
         session.pending_phase != PendingPhase::NONE || !session.final_txid.IsNull() ||
         !session.recovery_txid.IsNull() || session.attempt_ids.empty() ||
         !TimeDeltaExceeds(unsigned_expiry_time, session.updated_at, CAPACITY_REPLAY_RETENTION_SECONDS))) {
        error = "PAYMASTER_UNSIGNED_PRUNE_UNSAFE";
        return false;
    }

    // Pruning is destructive. Resolve and validate every referenced record
    // before opening the transaction so no unreadable child can be skipped and
    // orphaned by an otherwise successful tombstone write.
    std::string indexed_request_id;
    if (batch.ReadPaymasterSessionIdWithStatus(
            session.session_id, indexed_request_id) !=
            DatabaseReadStatus::FOUND ||
        indexed_request_id != request_id) {
        error = "PAYMASTER_SESSION_INDEX_CONFLICT";
        return false;
    }

    IdempotencyTombstone existing_tombstone;
    const DatabaseReadStatus tombstone_status =
        batch.ReadPaymasterTombstoneWithStatus(request_id,
                                               existing_tombstone);
    if (tombstone_status == DatabaseReadStatus::FOUND) {
        error = "PAYMASTER_TOMBSTONE_CONFLICT";
        return false;
    }
    if (tombstone_status != DatabaseReadStatus::NOT_FOUND) {
        error = PersistedReadError(
            tombstone_status, "IdempotencyTombstone", existing_tombstone,
            "PAYMASTER_TOMBSTONE_NOT_FOUND",
            "PAYMASTER_INVALID_PERSISTED_TOMBSTONE");
        return false;
    }

    std::set<COutPoint> reservations_to_erase;
    if (!session.provider_side) {
        for (const COutPoint& outpoint : session.user_inputs) {
            InputReservation reservation;
            const DatabaseReadStatus reservation_status =
                batch.ReadPaymasterReservationWithStatus(outpoint,
                                                         reservation);
            if (!client_conflict && reservation_status == DatabaseReadStatus::NOT_FOUND) {
                // Failed unsigned sessions may have released their locks in
                // an earlier atomic transition.
                continue;
            }
            if (reservation_status != DatabaseReadStatus::FOUND) {
                error = PersistedReadError(
                    reservation_status, "InputReservation", reservation,
                    "PAYMASTER_RESERVATION_NOT_FOUND",
                    "PAYMASTER_INVALID_PERSISTED_RESERVATION");
                return false;
            }
            if (reservation.request_id != request_id ||
                reservation.session_id != session.session_id ||
                (client_conflict && (reservation.outpoint != outpoint || reservation.role != ReservationRole::USER_DD ||
                                     !reservation.authorization_may_exist))) {
                error = "PAYMASTER_RESERVATION_SESSION_CONFLICT";
                return false;
            }
            reservations_to_erase.insert(outpoint);
        }
    }

    struct PrunableAttempt {
        ProviderAttempt attempt;
        bool has_commit{false};
        bool has_authorization{false};
        bool has_result{false};
        bool has_outcome{false};
    };
    std::vector<PrunableAttempt> attempts;
    bool replacement_family{false};
    attempts.reserve(session.attempt_ids.size());
    std::set<uint256> unique_attempt_ids;
    for (const uint256& attempt_id : session.attempt_ids) {
        if (!unique_attempt_ids.insert(attempt_id).second) {
            error = "PAYMASTER_PRUNE_ATTEMPT_ID_CONFLICT";
            return false;
        }
        PrunableAttempt records;
        const DatabaseReadStatus attempt_status =
            batch.ReadPaymasterAttemptWithStatus(attempt_id, records.attempt);
        if (attempt_status != DatabaseReadStatus::FOUND) {
            error = PersistedReadError(
                attempt_status, "ProviderAttempt", records.attempt,
                "PAYMASTER_PRUNE_ATTEMPT_MISSING",
                "PAYMASTER_PRUNE_ATTEMPT_READ_FAILED");
            return false;
        }
        if (records.attempt.session_id != session.session_id) {
            error = "PAYMASTER_ATTEMPT_SESSION_CONFLICT";
            return false;
        }
        if (client_conflict && attempt_id != session.attempt_ids.back() &&
            !RequireUnsignedClientAttempt(batch, records.attempt, /*local_signature=*/false, error)) return false;
        if (!records.attempt.commit_key.IsNull()) {
            PaymasterFeeReplacementHistory history;
            const auto status = batch.ReadPaymasterFeeReplacementHistory(records.attempt.commit_key, history);
            if (status == DatabaseReadStatus::FOUND) {
                if ((!conflict_proof && session.state != SessionState::CONFIRMED) || !session.recovery_txid.IsNull()) return true;
                if (replacement_family || records.attempt.final_txid != session.final_txid ||
                    records.attempt.SigningOrder() != CollaborativeSigningOrder::PROVIDER_FIRST) {
                    error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
                    return false;
                }
                replacement_family = true;
            } else if (status != DatabaseReadStatus::NOT_FOUND) {
                error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
                return false;
            }
        }
        if (prune_unsigned &&
            ((records.attempt.state != AttemptState::QUOTE_EXPIRED && records.attempt.state != AttemptState::REJECTED) ||
             !records.attempt.final_transaction.empty() || !records.attempt.final_txid.IsNull() ||
             records.attempt.provider_signed_at != 0 || !records.attempt.provider_signed_result.empty() ||
             !records.attempt.accepted_client_manifest_id.IsNull() || records.attempt.client_manifest_accepted_at != 0 ||
             records.attempt.quote_expires_at <= 0 ||
             records.attempt.retry_until < records.attempt.quote_expires_at)) {
            error = "PAYMASTER_UNSIGNED_PRUNE_UNSAFE";
            return false;
        }
        if (prune_unsigned && !TimeDeltaExceeds(unsigned_expiry_time,
                std::max(records.attempt.retry_until, records.attempt.capacity_snapshot.expires_at),
                CAPACITY_REPLAY_RETENTION_SECONDS)) return true; // A longer replay window is still open.
        // Old restricted offers have a separate capability lifecycle. Merchant
        // quotes use provider-first and have their redemption checked below by
        // ValidateProviderUnsignedAttempt. Preserve that compact replay barrier
        // even after removing the expired session and its bulky artifacts.
        if (prune_unsigned && !records.attempt.sponsorship_capability_hash.IsNull() &&
            records.attempt.SigningOrder() != CollaborativeSigningOrder::PROVIDER_FIRST) return true;

        if (!records.attempt.template_commitment.IsNull()) {
            uint256 indexed_attempt;
            if (batch.ReadPaymasterTemplateWithStatus(
                    records.attempt.template_commitment, indexed_attempt) !=
                    DatabaseReadStatus::FOUND ||
                indexed_attempt != attempt_id) {
                error = "PAYMASTER_TEMPLATE_INDEX_CONFLICT";
                return false;
            }
        }
        if (!records.attempt.unsigned_txid.IsNull()) {
            uint256 indexed_attempt;
            if (batch.ReadPaymasterUnsignedTxWithStatus(
                    records.attempt.unsigned_txid, indexed_attempt) !=
                    DatabaseReadStatus::FOUND ||
                indexed_attempt != attempt_id) {
                error = "PAYMASTER_UNSIGNED_TX_INDEX_CONFLICT";
                return false;
            }
        }

        if (!records.attempt.commit_key.IsNull()) {
            ProviderCommitRecord commit;
            const DatabaseReadStatus commit_status =
                batch.ReadPaymasterProviderCommitWithStatus(
                    records.attempt.commit_key, commit);
            if (commit_status == DatabaseReadStatus::FOUND) {
                if (commit.provider_id != records.attempt.provider_id ||
                    commit.template_commitment !=
                        records.attempt.template_commitment) {
                    error = "PAYMASTER_PROVIDER_COMMIT_ATTEMPT_CONFLICT";
                    return false;
                }
                records.has_commit = true;
            } else if (commit_status != DatabaseReadStatus::NOT_FOUND) {
                error = PersistedReadError(
                    commit_status, "ProviderCommitRecord", commit,
                    "PAYMASTER_PROVIDER_COMMIT_NOT_FOUND",
                    "PAYMASTER_INVALID_PERSISTED_PROVIDER_COMMIT");
                return false;
            }

            UserAuthorizationRecord authorization;
            const DatabaseReadStatus authorization_status =
                batch.ReadPaymasterUserAuthorizationWithStatus(
                    records.attempt.commit_key, authorization);
            if (authorization_status == DatabaseReadStatus::FOUND) {
                if (authorization.attempt_id != attempt_id) {
                    error = "PAYMASTER_USER_AUTHORIZATION_CONFLICT";
                    return false;
                }
                records.has_authorization = true;
            } else if (authorization_status != DatabaseReadStatus::NOT_FOUND) {
                error = PersistedReadError(
                    authorization_status, "UserAuthorizationRecord",
                    authorization, "PAYMASTER_USER_AUTHORIZATION_MISSING",
                    "PAYMASTER_INVALID_PERSISTED_USER_AUTHORIZATION");
                return false;
            }

            PaymasterResult result;
            const DatabaseReadStatus result_status =
                batch.ReadPaymasterResultWithStatus(
                    records.attempt.commit_key, result);
            if (result_status == DatabaseReadStatus::FOUND) {
                records.has_result = true;
            } else if (result_status != DatabaseReadStatus::NOT_FOUND) {
                error = PersistedReadError(
                    result_status, "PaymasterResult", result,
                    "PAYMASTER_RESULT_NOT_FOUND",
                    "PAYMASTER_PERSISTED_RESULT_CORRUPT");
                return false;
            }
            if (client_conflict && attempt_id == session.attempt_ids.back()) {
                // A USER-first final learned from the chain can lack a
                // provider result and its associated authorization row.
                const auto& attempt = records.attempt;
                const bool require_authorization = (!session.final_txid.IsNull() && records.has_result) ||
                    attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST;
                if (records.has_commit || (require_authorization && !records.has_authorization) ||
                    (records.has_authorization && !MatchesClientSignature(attempt, authorization))) {
                    error = "PAYMASTER_CONFLICT_SESSION_BINDING";
                    return false;
                }
                if (records.has_result && session.final_txid.IsNull()) {
                    if (!ValidatePaymasterResult(result, Params().GenesisBlock().GetHash(), attempt.provider_id,
                            attempt.commit_key, attempt.provider_identity_key, 1, error) || !IsNegativeTerminalResultStatus(result.status)) {
                        if (error.empty()) error = "PAYMASTER_CONFLICT_SESSION_BINDING";
                        return false;
                    }
                } else if (records.has_result && !ValidateStoredClientResult(result, attempt, session.final_txid,
                        conflict_proof->Record().witness_hash, attempt.final_transaction, error)) return false;
            }
        }

        PaymasterOutcomeMarker outcome;
        const DatabaseReadStatus outcome_status =
            batch.ReadPaymasterOutcomeMarkerWithStatus(attempt_id, outcome);
        if (outcome_status == DatabaseReadStatus::FOUND) {
            records.has_outcome = true;
        } else if (outcome_status != DatabaseReadStatus::NOT_FOUND) {
            error = PersistedReadError(
                outcome_status, "PaymasterOutcomeMarker", outcome,
                "PAYMASTER_OUTCOME_NOT_FOUND",
                "PAYMASTER_INVALID_PERSISTED_OUTCOME");
            return false;
        }
        if (prune_unsigned) {
            ProviderBudgetLedger ledger;
            std::vector<ProviderPoolEntry> pool;
            if (records.has_commit || records.has_outcome ||
                !ValidateProviderUnsignedAttempt(batch, session, records.attempt, error) ||
                !batch.ReadPaymasterProviderBudgetLedger(ledger) || !ValidateProviderBudgetLedger(ledger, error) ||
                !batch.ReadPaymasterProviderPool(pool) || !ValidateProviderPoolEntries(pool, error) ||
                std::any_of(ledger.reservations.begin(), ledger.reservations.end(),
                    [&](const ProviderBudgetReservation& entry) {
                        return entry.commit_key == records.attempt.commit_key && entry.state != BudgetReservationState::RELEASED;
                    }) ||
                std::any_of(pool.begin(), pool.end(), [&](const ProviderPoolEntry& entry) {
                    return entry.reservation_id == records.attempt.commit_key || entry.reservation_id == records.attempt.client_nonce;
                })) {
                if (error.empty()) error = "PAYMASTER_UNSIGNED_PRUNE_UNSAFE";
                return false;
            }
        }
        attempts.push_back(std::move(records));
    }

    std::optional<SelfRecoveryRecord> recovery;
    SelfRecoveryRecord loaded_recovery;
    const DatabaseReadStatus recovery_status =
        batch.ReadPaymasterRecoveryWithStatus(request_id, loaded_recovery);
    if (recovery_status == DatabaseReadStatus::FOUND) {
        if (loaded_recovery.session_id != session.session_id) {
            error = "PAYMASTER_RECOVERY_SESSION_CONFLICT";
            return false;
        }
        recovery = std::move(loaded_recovery);
    } else if (recovery_status != DatabaseReadStatus::NOT_FOUND) {
        error = PersistedReadError(
            recovery_status, "SelfRecoveryRecord", loaded_recovery,
            "PAYMASTER_RECOVERY_NOT_FOUND",
            "PAYMASTER_INVALID_PERSISTED_RECOVERY");
        return false;
    }
    if (observed_recovery) {
        if (recovery && recovery->final_transaction != CanonicalBytes(*observed_transaction)) {
            error = "PAYMASTER_RECOVERY_OBSERVATION_BINDING_MISMATCH";
            return false;
        }
    }

    std::optional<AlternativeRecoveryRecord> alternative_recovery;
    uint256 alternative_recovery_id;
    const DatabaseReadStatus alternative_request_status =
        batch.ReadPaymasterAlternativeRecoveryRequestWithStatus(
            request_id, alternative_recovery_id);
    if (alternative_request_status == DatabaseReadStatus::FOUND) {
        AlternativeRecoveryRecord alternative;
        const DatabaseReadStatus alternative_status =
            batch.ReadPaymasterAlternativeRecoveryWithStatus(
                alternative_recovery_id, alternative);
        if (alternative_status != DatabaseReadStatus::FOUND) {
            error = PersistedReadError(
                alternative_status, "AlternativeRecoveryRecord", alternative,
                "PAYMASTER_ALTERNATIVE_RECOVERY_NOT_FOUND",
                "PAYMASTER_INVALID_PERSISTED_ALTERNATIVE_RECOVERY");
            return false;
        }
        if (alternative.provider_side ||
            alternative.request_id != request_id ||
            alternative.session_id != session.session_id ||
            (observed_recovery && (CanonicalBytes(alternative) != CanonicalBytes(*observed_recovery) ||
                alternative.phase != AlternativeRecoveryPhase::USER_SIGNED)) ||
            (!observed_recovery && session.state == SessionState::CANCELED_SAFE &&
             (alternative.phase !=
                  AlternativeRecoveryPhase::FINAL_COMMITTED ||
              !recovery ||
              alternative.final_transaction !=
                  recovery->final_transaction))) {
            error = "PAYMASTER_ALTERNATIVE_RECOVERY_PRUNE_CONFLICT";
            return false;
        }
        alternative_recovery = std::move(alternative);
    } else if (alternative_request_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_ALTERNATIVE_RECOVERY_INDEX_DATABASE_READ";
        return false;
    }
    if (observed_recovery && !alternative_recovery) {
        error = "PAYMASTER_RECOVERY_OBSERVATION_BINDING_MISMATCH";
        return false;
    }
    if (prune_unsigned && (recovery || alternative_recovery)) {
        error = "PAYMASTER_UNSIGNED_PRUNE_UNSAFE";
        return false;
    }

    std::vector<ProviderPoolEntry> settled_pool;
    std::optional<ProviderBudgetLedger> settled_budget;
    ClientFeeLedger settled_fees;
    bool write_settled_fees{false};
    const int64_t settlement_time = observation_time > 0 ? observation_time : GetTime();
    const auto settle_client_fees = [&](const ProviderAttempt& payment) {
        AssertLockHeld(cs_main);
        const auto status = batch.ReadPaymasterClientFeeLedgerWithStatus(settled_fees);
        if (status != DatabaseReadStatus::FOUND &&
            (status != DatabaseReadStatus::NOT_FOUND ||
             (alternative_recovery && !alternative_recovery->accepted_recovery_authorization_commitment.IsNull()))) {
            error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
            return false;
        }
        if (alternative_recovery && !ReleaseDefeatedRecoveryFee(session, payment, *alternative_recovery,
                settled_fees, settlement_time, write_settled_fees, error)) return false;
        // Finalized payments already consumed the daily allowance. A
        // USER-only authorization still has its original open reservation.
        if (!session.final_txid.IsNull()) return true;
        const auto fee = std::find_if(settled_fees.reservations.begin(), settled_fees.reservations.end(),
            [&](const auto& entry) { return entry.commit_key == payment.commit_key; });
        if (fee == settled_fees.reservations.end() && payment.client_manifest.service_fee.value == 0) return true;
        if (fee == settled_fees.reservations.end() || fee->service_fee != payment.client_manifest.service_fee ||
            fee->state != BudgetReservationState::RESERVED) {
            error = "PAYMASTER_CLIENT_FEE_RESERVATION_CONFLICT";
            return false;
        }
        if (!ReleaseClientFee(settled_fees, payment.commit_key, settlement_time, error)) return false;
        write_settled_fees = true;
        return true;
    };
    const auto commit_prune = [&]() -> bool {
        if (!session.provider_side && session.state == SessionState::CANCELED_SAFE) {
            const DatabaseReadStatus fee_status = batch.ReadPaymasterClientFeeLedgerWithStatus(settled_fees);
            if ((observed_recovery && fee_status != DatabaseReadStatus::FOUND) ||
                (fee_status != DatabaseReadStatus::FOUND && fee_status != DatabaseReadStatus::NOT_FOUND)) {
                error = "PAYMASTER_INVALID_CLIENT_SAFETY_STATE";
                return false;
            }
            if (fee_status == DatabaseReadStatus::FOUND) {
                if (observed_recovery) {
                    if (!SpendClientFee(settled_fees, observed_recovery->recovery_response.recovery_commit_key, settlement_time, error)) return false;
                    write_settled_fees = true;
                } else if (!RestoreClientRecoveryFeeReservations(batch, settled_fees, settlement_time, write_settled_fees, error, &session)) {
                    return false;
                }
                for (const auto& records : attempts) {
                    const auto fee = std::find_if(settled_fees.reservations.begin(), settled_fees.reservations.end(),
                        [&](const auto& entry) { return entry.commit_key == records.attempt.commit_key; });
                    if (fee == settled_fees.reservations.end() || fee->state != BudgetReservationState::RESERVED) continue;
                    if (!ReleaseClientFee(settled_fees, fee->commit_key, settlement_time, error)) return false;
                    write_settled_fees = true;
                }
            }
        }
        const uint256 tombstone_txid = session.state == SessionState::CANCELED_SAFE ? session.recovery_txid : session.final_txid;
        IdempotencyTombstone tombstone{IdempotencyTombstone::CURRENT_VERSION, request_id, session.session_id,
                                       session.canonical_request_hash, session.fee_mode_requested,
                                       session.fee_mode_used, session.state, tombstone_txid,
                                       session.requested_amount,
                                       session.subtract_paymaster_fee_from_amount,
                                       session.send_all_spendable_dd};
        if (!batch.TxnBegin()) return Abort(batch, error, "PAYMASTER_DATABASE_BEGIN");
        if ((session.provider_side && conflict_proof && !batch.WritePaymasterConflictClosure(conflict_proof->Record())) ||
            (session.provider_side && (conflict_proof || settled_budget) && !batch.WritePaymasterProviderPool(settled_pool)) ||
            (settled_budget && !batch.WritePaymasterProviderBudgetLedger(*settled_budget))) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
        if (write_settled_fees && !batch.WritePaymasterClientFeeLedger(settled_fees)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        // Expired unsigned provider artifacts no longer authorize any spend or
        // valid replay. Keeping a permanent tombstone for each public request
        // would only move the unbounded storage growth to another record type.
        if (!prune_unsigned && !batch.WritePaymasterTombstone(tombstone, false)) return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        for (const COutPoint& outpoint : reservations_to_erase) {
            if (!batch.ErasePaymasterReservation(outpoint) ||
                !batch.ErasePaymasterLockedUTXO(outpoint)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
        }
        for (const PrunableAttempt& records : attempts) {
            const ProviderAttempt& attempt = records.attempt;
            if (!attempt.template_commitment.IsNull() &&
                !batch.ErasePaymasterTemplate(attempt.template_commitment)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
            if (!attempt.unsigned_txid.IsNull() &&
                !batch.ErasePaymasterUnsignedTx(attempt.unsigned_txid)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
            if (!attempt.commit_key.IsNull()) {
                if (records.has_commit &&
                    !batch.ErasePaymasterProviderCommit(attempt.commit_key)) {
                    return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
                }
                if (records.has_authorization &&
                    !batch.ErasePaymasterUserAuthorization(attempt.commit_key)) {
                    return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
                }
                if (records.has_result &&
                    !batch.ErasePaymasterResult(attempt.commit_key)) {
                    return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
                }
            }
            if (records.has_outcome &&
                !batch.ErasePaymasterOutcomeMarker(attempt.attempt_id)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
            if (!batch.ErasePaymasterAttempt(attempt.attempt_id)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
        }
        if (recovery &&
            !batch.ErasePaymasterRecovery(request_id)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
        if (alternative_recovery) {
            if (!batch.ErasePaymasterAlternativeRecovery(
                    alternative_recovery_id) ||
                !batch.ErasePaymasterAlternativeRecoveryRequest(request_id)) {
                return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
            }
        }
        if (!batch.ErasePaymasterClientOrder(request_id) ||
            !batch.ErasePaymasterSession(request_id)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
        if (prune_unsigned && !batch.ErasePaymasterSessionId(session.session_id)) {
            return Abort(batch, error, "PAYMASTER_DATABASE_WRITE");
        }
        if (!batch.TxnCommit()) {
            error = "PAYMASTER_DATABASE_COMMIT";
            return false;
        }
        pruned = true;
        for (const COutPoint& outpoint : reservations_to_erase)
            m_wallet.UnlockPaymasterCoin(outpoint);
        return true;
    };

    // Wallet callbacks can lag the active chain. Keep both authorities stable
    // through the fee/tombstone commit; no index, disk or callback wait belongs
    // in this interval.
    if (client_conflict) {
        const auto& attempt = attempts.back().attempt;
        CMutableTransaction original;
        if (!ValidateClientConflict(m_wallet, batch, session, attempt, recovery, alternative_recovery,
                *conflict_proof, settlement_time, original, error)) return error.empty();
        // A reload while the losing payment was pending can omit inputs
        // from the DD cache. Keep cs_wallet throughout but acquire the DD
        // lock only outside the chain recheck and checkpoint interval.
        auto* dd_wallet = m_wallet.GetDDWallet();
        std::set<COutPoint> missing;
        if (dd_wallet) {
            for (const auto& input : session.user_inputs) {
                if (!dd_wallet->HasDDUTXO(input)) missing.insert(input);
            }
        }
        std::vector<std::pair<COutPoint, CAmount>> restore;
        {
            LOCK(cs_main);
            if (!conflict_proof->Recheck(m_wallet, CTransaction{original}, attempt.provider_id, attempt.commit_key, error)) return false;
            if ((alternative_recovery || session.final_txid.IsNull()) && !settle_client_fees(attempt)) return false;
            auto& chainstate = m_wallet.chain().context()->chainman->ActiveChainstate();
            if (!chainstate.CanFlushToDisk()) {
                error = "PAYMASTER_NODE_RUNTIME_UNAVAILABLE";
                return false;
            }
            for (const auto& input : session.user_inputs) {
                const Coin& coin = chainstate.CoinsTip().AccessCoin(input);
                if (coin.IsSpent()) {
                    // A second old spend may still need its own block
                    // transaction. Keep all holds until reload is safe.
                    if (!m_wallet.GetSpendingTx(input, /*confirmed_only=*/true)) return true;
                    continue;
                }
                if (!missing.count(input)) continue;
                const auto* source = m_wallet.GetWalletTx(input.hash);
                CAmount amount{0};
                if (!source || input.n >= source->tx->vout.size() || coin.out != source->tx->vout[input.n] ||
                    !DigiDollar::ExtractDDAmountFromTransaction(*source->tx, input, amount) || amount <= 0) {
                    error = "PAYMASTER_USER_PREVOUT_INVALID";
                    return false;
                }
                restore.emplace_back(input, amount);
            }
            if (!commit_prune()) return false;
        }
        for (const auto& [input, amount] : restore) dd_wallet->AddDDUTXO(input, amount);
        return true;
    }
    if (conflict_proof) {
        LOCK(cs_main);
        ProviderCommitRecord commit;
        ProviderCommitArtifacts artifacts;
        const auto& attempt = attempts.front().attempt;
        if (batch.ReadPaymasterProviderCommitWithStatus(attempt.commit_key, commit) != DatabaseReadStatus::FOUND ||
            !ValidateProviderCommitArtifacts(attempt, commit, artifacts, error) ||
            !ValidateProviderAuthorizationOwnership(m_wallet, attempt.provider_manifest, error)) return false;
        if (replacement_family) {
            // A reorg restores the live family to RESERVED. Authenticate the
            // exact former winner and its proof before retaining its charge.
            ProviderIdentityRecord identity;
            ProviderSafetyPolicy policy;
            if (!batch.ReadPaymasterIdentity(identity) || identity.provider_id != attempt.provider_id ||
                identity.identity_key != attempt.provider_identity_key ||
                !batch.ReadPaymasterProviderSafetyPolicy(policy) ||
                !batch.ReadPaymasterProviderBudgetLedger(settled_budget.emplace()) ||
                !conflict_proof->Recheck(m_wallet, CTransaction{artifacts.final_transaction}, commit.provider_id,
                    (HashWriter{} << commit).GetHash(), error)) {
                if (error.empty()) error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
                return false;
            }
        } else if (commit.HasReplacementAuthorization() ||
                   !ValidateProviderConflictBudget(m_wallet, batch, attempt, commit, *conflict_proof, error)) {
            if (error.empty()) error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
            return false;
        }
        if (!batch.ReadPaymasterProviderPool(settled_pool) ||
            !PreparePaymasterConflictPool(m_wallet, batch, CTransaction{artifacts.final_transaction},
                commit.provider_inputs, commit.commit_key, observation_time, false, settled_pool, error)) return false;
        if (replacement_family && !PrepareProviderFirstConflictBudget(batch, attempt, *conflict_proof,
                artifacts.network_fee, observation_time, settled_pool, *settled_budget, error)) return false;
        for (const auto& outpoint : commit.provider_inputs) {
            InputReservation reservation;
            const auto status = batch.ReadPaymasterReservationWithStatus(outpoint, reservation);
            if (status == DatabaseReadStatus::NOT_FOUND) continue;
            if (status != DatabaseReadStatus::FOUND || reservation.request_id != session.request_id ||
                reservation.session_id != session.session_id) { error = "PAYMASTER_RESERVATION_SESSION_CONFLICT"; return false; }
            reservations_to_erase.insert(outpoint);
        }
        return commit_prune();
    }
    if (!prune_unsigned &&
        (session.state == SessionState::CONFIRMED || session.state == SessionState::CANCELED_SAFE)) {
        LOCK(cs_main);
        const auto* node = m_wallet.chain().context();
        if (!node || !node->chainman) return true;
        const CChain& active_chain = node->chainman->ActiveChain();
        const CBlockIndex* active_tip = active_chain.Tip();
        if (!active_tip || !m_wallet.HasLastBlockHeight() || m_wallet.GetLastBlockHeight() != active_tip->nHeight ||
            m_wallet.GetLastBlockHash() != active_tip->GetBlockHash()) return true;

        ExactFinalArtifact payment_artifact;
        ExactFinalArtifact recovery_artifact;
        std::optional<ProviderAttempt> observed_attempt;
        ExactFinalObservation payment_observation;
        ExactFinalObservation recovery_observation;
        if (!LoadPaymentFinalArtifact(batch, session, payment_artifact, observed_attempt, error) ||
            (observed_recovery
                ? !DecodeExactFinalArtifact(CanonicalBytes(*observed_transaction), session.recovery_txid, recovery_artifact, error)
                : !LoadRecoveryFinalArtifact(batch, session, recovery_artifact, error)) ||
            !ObserveExactWalletArtifact(m_wallet, recovery_artifact, recovery_observation, error)) return false;
        if (replacement_family && !session.provider_side) {
            CMutableTransaction original;
            std::optional<DGBSatoshis> fee;
            if (!observed_attempt ||
                !ValidateClientFinalForObservation(*observed_attempt, payment_artifact.wtxid, original, error) ||
                !ObserveClientPaymentAlternatives(m_wallet, batch, *observed_attempt, payment_artifact,
                    payment_observation, fee, settlement_time, error)) return false;
            // The live client stores the original as the family root. Its
            // tombstone must identify the winner, including after a reorg.
            session.final_txid = payment_artifact.txid;
        } else if (!ObserveExactWalletArtifact(m_wallet, payment_artifact, payment_observation, error)) {
            return false;
        }
        if (payment_observation.confirmation_depth > 0 && recovery_observation.confirmation_depth > 0) {
            error = "PAYMASTER_MUTUALLY_EXCLUSIVE_FINALS_CONFIRMED";
            return false;
        }
        const ExactFinalArtifact& selected = session.state == SessionState::CONFIRMED
            ? payment_artifact : recovery_artifact;
        const CWalletTx* wallet_tx = m_wallet.GetWalletTx(selected.txid);
        const auto* confirmed = wallet_tx ? wallet_tx->state<TxStateConfirmed>() : nullptr;
        const CBlockIndex* confirmed_block = confirmed ? active_chain[confirmed->confirmed_block_height] : nullptr;
        if (!confirmed_block || confirmed_block->GetBlockHash() != confirmed->confirmed_block_hash ||
            int64_t{active_tip->nHeight} - confirmed_block->nHeight + 1 < DEFAULT_REORG_SAFETY_DEPTH) return true;
        if (observed_recovery &&
            !final_proof->Matches(*observed_transaction, *node->chainman, error)) return false;
        if (replacement_family && session.provider_side) {
            if (!observed_attempt || !PrepareProviderReplacementSettlement(m_wallet, batch,
                    *observed_attempt, settlement_time, settled_pool, settled_budget.emplace(), error)) return false;
        }
        // A provider reply may have finalized the payment before it reached
        // safety depth. Settle the recovery fee with the tombstone in that case.
        if (!session.provider_side && session.state == SessionState::CONFIRMED && alternative_recovery) {
            CMutableTransaction validated;
            if (!observed_attempt ||
                !ValidateClientFinalForExecution(*observed_attempt, payment_artifact.wtxid, validated, error) ||
                !settle_client_fees(*observed_attempt)) {
                if (error.empty()) error = "PAYMASTER_RECOVERY_OBSERVATION_BINDING_MISMATCH";
                return false;
            }
        }
        return commit_prune();
    }
    return commit_prune();
}

} // namespace wallet
