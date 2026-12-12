// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#include <qt/paymastersendcontroller.h>
#include <qt/paymasterconfirmation.h>
#include <core_io.h>
#include <paymaster/types.h>
#include <util/strencodings.h>
#include <paymaster/protocol.h>
#include <paymaster/reservation.h>
#include <QDateTime>
#include <exception>
#include <chrono>
#include <algorithm>
#include <QCoreApplication>
#include <limits>
#include <set>
namespace PaymasterQt {
namespace {
enum class RecoveryStage { UNSIGNED, SIGNED, UNKNOWN };

RecoveryStage ReadRecoveryStage(const UniValue& recovery)
{
    const auto& phase = recovery.find_value("phase");
    if (!phase.isStr()) return RecoveryStage::UNKNOWN;
    const auto& name = phase.get_str();
    if (name == "user_signed" || name == "final_committed") return RecoveryStage::SIGNED;
    if (name == "capacity_pending" || name == "request_ready" || name == "response_validated") return RecoveryStage::UNSIGNED;
    return RecoveryStage::UNKNOWN;
}

struct RecoveryTiming {
    RecoveryStage stage{RecoveryStage::UNKNOWN};
    qint64 expires_at{-1};
    bool unsigned_expired{false};
    bool valid{false};
};

RecoveryTiming ReadRecoveryTiming(const UniValue& recovery, qint64 now)
{
    RecoveryTiming timing;
    timing.stage = ReadRecoveryStage(recovery);
    const auto& expired = recovery.find_value("expired");
    const auto& elapsed = recovery.find_value("deadline_elapsed");
    if (timing.stage == RecoveryStage::UNKNOWN || !expired.isBool() ||
        (!elapsed.isNull() && !elapsed.isBool()) ||
        !ReadInt64(recovery, "expires_at", timing.expires_at) || timing.expires_at <= 0 ||
        !QDateTime::fromSecsSinceEpoch(timing.expires_at).isValid() ||
        (timing.stage == RecoveryStage::SIGNED && expired.isTrue())) return timing;
    // 'expired' is persistent cleanup. Either clock may have crossed the
    // deadline since that cleanup or the RPC snapshot. Neither grants signing.
    timing.unsigned_expired = timing.stage == RecoveryStage::UNSIGNED &&
        (expired.isTrue() || elapsed.isTrue() || timing.expires_at <= now);
    timing.valid = true;
    return timing;
}

UniValue RecoveryReturnInputs(const UniValue& recovery, const QString& confirmed_txid)
{
    UniValue inputs{UniValue::VARR};
    const auto& raw = recovery.find_value("raw_transaction");
    const auto& returns = recovery.find_value("wallet_returns");
    if (!raw.isStr() || !returns.isArray() || returns.empty() ||
        returns.size() > DigiDollar::Paymaster::MAX_PAYMENT_INTENT_INPUTS) return inputs;

    CMutableTransaction decoded;
    if (!DecodeHexTx(decoded, raw.get_str()) ||
        QString::fromStdString(CTransaction{decoded}.GetHash().GetHex()) != confirmed_txid) return inputs;

    std::set<std::size_t> seen;
    for (const auto& output : returns.getValues()) {
        const auto& encoded = output.find_value("script_pub_key");
        if (!encoded.isStr() || !IsHex(encoded.get_str())) return UniValue{UniValue::VARR};
        const auto script = ParseHex(encoded.get_str());
        const auto match = std::find_if(decoded.vout.begin(), decoded.vout.end(), [&](const CTxOut& txout) {
            return std::equal(txout.scriptPubKey.begin(), txout.scriptPubKey.end(), script.begin(), script.end());
        });
        if (match == decoded.vout.end()) return UniValue{UniValue::VARR};
        const auto index = static_cast<std::size_t>(match - decoded.vout.begin());
        if (!seen.insert(index).second) return UniValue{UniValue::VARR};
        UniValue input{UniValue::VOBJ};
        input.pushKV("txid", confirmed_txid.toStdString());
        input.pushKV("vout", static_cast<uint64_t>(index));
        inputs.push_back(std::move(input));
    }
    return inputs;
}

bool IsProviderFirst(const UniValue& options)
{
    const auto& order = options.find_value("signing_order");
    return order.isStr() && order.get_str() == "provider_first";
}

UniValue DecodeResumeOrder(const UniValue& session)
{
    const auto& order = session.find_value("resume_order");
    if (!session.find_value("resume_order_available").isTrue() || !order.isObject()) return {};
    const auto text = [](const UniValue& object, const char* key) {
        const auto& value = object.find_value(key);
        return value.isStr() ? value.get_str() : std::string{};
    };
    for (const char* key : {"request_id", "session_id", "canonical_request_hash"}) {
        if (text(order, key).empty() || text(order, key) != text(session, key)) return {};
    }
    if (!IsCanonicalNonNullPaymasterHash(QString::fromStdString(text(order, "canonical_request_hash")))) return {};
    const std::string recipient = text(order, "to_address");
    if (recipient.empty() || recipient.size() > 160 ||
        (!text(session, "to_address").empty() && recipient != text(session, "to_address"))) return {};
    qint64 amount{-1}, fee{-1}, attempts{-1}, original_amount{-1};
    if (!ReadInt64(order, "requested_amount_cents", amount) || amount < 100 ||
        amount > DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS ||
        !ReadInt64(session, "requested_amount_cents", original_amount) || amount != original_amount ||
        !ReadInt64(order, "maximum_paymaster_fee_cents", fee) || fee < 0 || fee > DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS ||
        !ReadInt64(order, "maximum_provider_attempts", attempts) || attempts < 1 || attempts > 16) return {};
    const std::string mode = text(order, "fee_mode"), privacy = text(order, "privacy"), selection = text(order, "selection");
    if ((mode != "paymaster" && mode != "auto") || mode != text(session, "requested_fee_mode") ||
        (privacy != "standard" && privacy != "high") || (privacy == "high" && attempts != 1) ||
        (selection != "lowest_total_cost" && selection != "privacy_weighted")) return {};
    for (const char* key : {"subtract_paymaster_fee_from_amount", "send_all_spendable_dd"}) {
        if (!order.find_value(key).isBool() || !session.find_value(key).isBool() ||
            order.find_value(key).get_bool() != session.find_value(key).get_bool()) return {};
    }
    const bool sweep = order.find_value("send_all_spendable_dd").isTrue();
    if (sweep && !order.find_value("subtract_paymaster_fee_from_amount").isTrue()) return {};
    const auto& inputs = order.find_value("selected_inputs");
    if (!inputs.isArray() || inputs.empty() || inputs.size() > DigiDollar::Paymaster::MAX_PAYMENT_INTENT_INPUTS) return {};
    std::set<std::string> unique_inputs;
    for (const auto& input : inputs.getValues()) {
        qint64 vout{-1};
        const std::string txid = text(input, "txid");
        if (!IsCanonicalNonNullPaymasterHash(QString::fromStdString(txid)) ||
            !ReadInt64(input, "vout", vout) || vout < 0 || vout > std::numeric_limits<uint32_t>::max() ||
            !unique_inputs.insert(txid + ":" + std::to_string(vout)).second) return {};
    }
    UniValue options{UniValue::VOBJ};
    options.pushKV("request_id", text(order, "request_id"));
    for (const char* key : {"fee_mode", "maximum_paymaster_fee_cents", "maximum_provider_attempts", "privacy", "selection",
                            "subtract_paymaster_fee_from_amount", "send_all_spendable_dd"}) options.pushKV(key, order.find_value(key));
    const auto& provider = order.find_value("preferred_provider_id");
    const auto& offer = order.find_value("preferred_offer_id");
    const auto& signing_order = order.find_value("signing_order");
    const auto& previous = order.find_value("previous_session_id");
    if (provider.isNull() != offer.isNull()) return {};
    if (!provider.isNull()) {
        if (!provider.isStr() || !offer.isStr() ||
            !IsCanonicalNonNullPaymasterHash(QString::fromStdString(provider.get_str())) ||
            !IsCanonicalNonNullPaymasterHash(QString::fromStdString(offer.get_str()))) return {};
        options.pushKV("preferred_provider_id", provider);
        options.pushKV("preferred_offer_id", offer);
    }
    if (!signing_order.isNull()) {
        if (!IsProviderFirst(order)) return {};
        options.pushKV("signing_order", signing_order);
    }
    if (order.exists("merchant_voucher_required") &&
        (!order.find_value("merchant_voucher_required").isBool() ||
         (order.find_value("merchant_voucher_required").isTrue() &&
          (signing_order.isNull() || provider.isNull() || !previous.isNull())))) return {};
    // senddigidollar cannot replay the Regtest-only requestpaymasterquote
    // replacement ceiling. Keep status and publication available separately.
    if (order.exists("maximum_replacement_fee_satoshis")) return {};
    if (!previous.isNull()) {
        if (!previous.isStr() || !IsCanonicalNonNullPaymasterHash(QString::fromStdString(previous.get_str())) ||
            signing_order.isNull() || provider.isNull() || attempts != 1) return {};
        options.pushKV("previous_session_id", previous);
    }
    UniValue params{UniValue::VARR};
    params.push_back(recipient);
    params.push_back(amount);
    params.push_back("");
    params.push_back(0);
    params.push_back(sweep ? UniValue{} : inputs);
    params.push_back("cents");
    params.push_back(std::move(options));
    return params;
}
} // namespace

SendController::SendController(Clock clock)
    : m_clock(clock ? std::move(clock) : Clock{[] {
          return std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch()).count();
      }})
{
}

SendController::ReplyToken SendController::replyToken() const
{
    return {m_state.walletGeneration, m_state.sendGeneration, m_state.requestId};
}

bool SendController::accepts(const ReplyToken& token) const
{
    return token.wallet == m_state.walletGeneration &&
           token.request == m_state.sendGeneration && token.request_id == m_state.requestId;
}

SendController::Continuation SendController::savedContinuation() const
{
    return {m_state.activeSendParams, m_state.activeSendStarted, replyToken()};
}

void SendController::restoreContinuation(const Continuation& continuation)
{
    if (!accepts(continuation.token)) return;
    m_state.activeSendParams = continuation.params;
    m_state.activeSendStarted = continuation.started;
    if (!canContinue(true)) stopSendContinuation();
}

SendController::ReplyToken SendController::startPreparation(UniValue params)
{
    invalidateClosure();
    m_state.activeSendParams = std::move(params);
    m_state.sendTemplate = m_state.activeSendParams;
    m_state.activeSendStarted.invalidate();
    m_state.historyPausedAt = -1;
    m_state.historyPausedMs = 0;
    ++m_state.sendGeneration;
    return replyToken();
}

bool SendController::receivePreparation(const ReplyToken& token, bool succeeded)
{
    if (!accepts(token)) return false;
    ++m_state.sendGeneration;
    if (succeeded) m_state.activeSendStarted.start();
    return true;
}

SendController::Effect SendController::advance(const PollEvent& event) const
{
    if (!event.wallet_available || m_state.busy || m_state.requestId.isEmpty()) return Effect::NONE;
    if (m_state.preparationCancelRequested) return Effect::OBSERVE;
    if (m_state.activeRetryRequest == m_state.requestId) {
        return !m_state.activeRetryStarted.isValid() ||
                DigiDollar::Paymaster::IsClientActiveSendExpired(std::chrono::milliseconds{m_state.activeRetryStarted.elapsed()})
            ? Effect::TIMED_OUT : Effect::RETRY;
    }
    if (m_state.recoveryActive && m_state.activeRecoveryParams.isArray()) {
        return !m_state.activeRecoveryStarted.isValid() ||
                DigiDollar::Paymaster::IsClientActiveSendExpired(std::chrono::milliseconds{m_state.activeRecoveryStarted.elapsed()})
            ? Effect::TIMED_OUT : Effect::RECOVER;
    }
    if (!canContinue(event.wallet_available)) return Effect::OBSERVE;
    const bool unsigned_preparation = m_state.authorizationCommitment.isEmpty() &&
        (m_state.artifact.isEmpty() || m_state.artifact == QLatin1String("none"));
    if (event.history_refreshing && unsigned_preparation) return Effect::WAIT_HISTORY;
    if (activeSendExpired()) return unsigned_preparation ? Effect::CLOSE_UNSIGNED : Effect::TIMED_OUT;
    return Effect::CONTINUE;
}

int SendController::nextPoll(bool state_changed)
{
    if (m_state.requestId.isEmpty() || (m_state.observationAvailable &&
        (m_state.unsignedClosed || IsTerminalPaymasterState(m_state.sessionState)))) {
        stop();
        return 0;
    }
    if (state_changed) m_state.pollIntervalMs = 1500;
    else if (m_poll_scheduled) m_state.pollIntervalMs = std::min(15000, m_state.pollIntervalMs * 2);
    m_poll_scheduled = true;
    return m_state.pollIntervalMs;
}

bool SendController::shouldSuggestRecovery(qint64 epoch_seconds) const
{
    return m_state.recoverySuggestedAt >= 0 && epoch_seconds >= m_state.recoverySuggestedAt;
}

SendController::PollOperation SendController::beginPoll(const PollEvent& event)
{
    const auto effect = advance(event);
    if (effect == Effect::CONTINUE) return {effect, m_state.activeSendParams, beginContinuation()};
    if (effect == Effect::RECOVER) return {effect, m_state.activeRecoveryParams, replyToken()};
    if (effect == Effect::TIMED_OUT) observeOnly();
    return {effect, {}, replyToken()};
}

SendController::ClosureOperation SendController::unsignedClosure(bool allow_cancel, bool privacy)
{
    if (m_state.unsignedClosed) return {ClosureEffect::CLOSED, {}};
    if (IsTerminalPaymasterState(m_state.sessionState)) return {ClosureEffect::COMPLETE, {}};
    // Failed preparation may seek unsigned closure. Once an approval is
    // accepted, keep the user's resume, publish and manual cancellation choices.
    if (!allow_cancel || privacy || !m_state.observationAvailable || m_state.providerApprovalAccepted ||
        m_state.artifact != QLatin1String("none") || !allows(QStringLiteral("abandon_unsigned")))
        return {ClosureEffect::OBSERVE, {}};
    // Only the capability from the just-applied observation selects a mutation.
    // A lost mutation reply is followed by refresh, never another abandon.
    observeOnly();
    UniValue lookup{UniValue::VOBJ};
    lookup.pushKV("request_id", m_state.requestId.toStdString());
    UniValue params{UniValue::VARR};
    params.push_back(std::move(lookup));
    params.push_back("abandon_unsigned");
    params.push_back(UniValue{UniValue::VOBJ});
    return {ClosureEffect::ABANDON, std::move(params)};
}

bool SendController::allows(const QString& action) const
{
    return m_state.allowedActionsKnown && m_state.allowedActions.contains(action);
}

bool SendController::requestCancellation()
{
    if (!canCancelPreparation()) return false;
    m_state.preparationCancelRequested = true;
    m_state.authorizationCommitment.clear();
    m_state.confirmationGuard.Reset();
    return true;
}

bool SendController::acceptReview(const QString& commitment, uint64_t wallet_generation)
{
    if (wallet_generation != m_state.walletGeneration || m_state.preparationCancelRequested ||
        !IsCanonicalNonNullPaymasterHash(commitment)) return false;
    return m_state.confirmationGuard.HasAcceptedSelection() && commitment == m_state.authorizationCommitment;
}

bool SendController::resumeProviderSignature(const QString& commitment)
{
    // Called only for an explicit retry of Core's previously accepted approval.
    // Loading a session or running a timer never restores signing permission.
    if (!allows(QStringLiteral("resume_provider_signature")) || !m_state.observationAvailable ||
        !IsCanonicalNonNullPaymasterHash(commitment) || commitment != m_state.publicationCommitment ||
        (!m_state.authorizationCommitment.isEmpty() && commitment != m_state.authorizationCommitment)) return false;
    m_state.authorizationCommitment = commitment;
    return true;
}

void SendController::clearReview()
{
    m_state.authorizationCommitment.clear();
    m_state.confirmationGuard.Reset();
}

bool SendController::observeAbsence(const RpcError& error)
{
    invalidateClosure();
    const bool missing = error.failed && StableCode(error) == QLatin1String("PAYMASTER_SESSION_NOT_FOUND") &&
                         !m_state.sessionPersisted && m_state.sessionId.isEmpty() &&
                         (m_state.artifact.isEmpty() || m_state.artifact == QLatin1String("none")) &&
                         m_state.transactionId.isEmpty() && m_state.recoveryTransactionId.isEmpty();
    m_absence_verified = missing && error.data.find_value("session_absent").isTrue();
    // A restored wallet can report a missing record without proving absence.
    // Only allow leaving the view, never closing or retrying the request.
    m_missing_unverified = missing && !error.data.exists("session_absent") &&
                           error.data.find_value("disposition").isStr() && Disposition(error) == QLatin1String("reconcile");
    return m_absence_verified;
}

bool SendController::clearAfterClosure()
{
    if (!m_state.requestId.isEmpty() && !m_state.observationAvailable && !m_absence_verified) return false;
    if (!m_state.requestId.isEmpty() && !m_state.unsignedClosed && !m_completion_verified && !m_absence_verified &&
        !allows(QStringLiteral("dismiss"))) return false;
    resetSession();
    return true;
}

bool SendController::canLeaveObservation() const
{
    if (m_state.requestId.isEmpty() || m_state.busy || m_state.preparationCancelRequested ||
        m_state.recoveryActive || m_state.activeSendParams.isArray() || !m_state.activeRetryRequest.isEmpty()) return false;
    if (m_missing_unverified) return !m_state.sessionPersisted && !m_state.observationAvailable;
    return m_state.sessionPersisted && !m_state.sessionId.isEmpty() &&
           m_state.observationAvailable && !m_state.unsignedClosed && !m_completion_verified &&
           m_state.allowedActions.size() == 1 && allows(QStringLiteral("refresh"));
}

bool SendController::leaveObservation()
{
    // Drop only the UI selection. Core still owns the unresolved session,
    // its possible signatures and all reservations. No closure is inferred.
    if (!canLeaveObservation()) return false;
    resetSession();
    return true;
}

SendController::Completion SendController::completion(const UniValue& result)
{
    invalidateClosure();
    if (!m_state.observationAvailable) return {CompletionKind::NONE};
    if (m_state.artifact == QLatin1String("pruned_session") && allows(QStringLiteral("dismiss"))) {
        stop();
        m_state.recoveryActive = false;
        return {CompletionKind::PRUNED_CLOSED};
    }
    const auto& embedded = result.find_value("session");
    const auto& session = embedded.isObject() ? embedded : result;
    // Core decides the outcome; Qt only checks that it names this exact payment.
    const auto& outcome_value = session.find_value("outcome");
    const QString outcome = outcome_value.isStr() ? QString::fromStdString(outcome_value.get_str()) : QString{};
    const auto& payment_txid = session.find_value("txid");
    const bool payment_success = outcome == QLatin1String("paid") &&
        m_state.confirmationState == QLatin1String("payment_confirmed") &&
        IsCanonicalNonNullPaymasterHash(m_state.transactionId) &&
        payment_txid.isStr() && payment_txid.get_str() == m_state.transactionId.toStdString();
    const bool payment = payment_success || m_state.sessionState == QLatin1String("CONFIRMED");
    const bool recovery_state = m_state.sessionState == QLatin1String("CANCELED_SAFE");
    const bool attention = m_state.sessionState == QLatin1String("FAILED") || m_state.sessionState == QLatin1String("CONFLICTED");
    if (!payment && !recovery_state && !attention) return {CompletionKind::NONE};
    stop();
    m_state.recoveryActive = false;
    if (attention) return {m_state.unsignedClosed ? CompletionKind::UNSIGNED_CLOSED : CompletionKind::ATTENTION};
    if (payment) {
        qint64 amount{0};
        if (!payment_success || !ReadInt64(session, "payment_cents", amount) || amount <= 0 ||
            amount > DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS) {
            observationFailed();
            return {CompletionKind::PAYMENT_UNVERIFIED};
        }
        m_completion_verified = true;
        if (m_state.terminalNoticeShown) return {CompletionKind::ALREADY_SHOWN};
        return {CompletionKind::PAYMENT, amount};
    }
    const auto& recovery = session.find_value("payment_view").find_value("recovery");
    if (outcome != QLatin1String("recovered") || !recovery.isObject()) {
        observationFailed();
        return {CompletionKind::RECOVERY_UNVERIFIED};
    }
    const auto& encoded = recovery.find_value("txid");
    const QString txid = encoded.isStr() ? QString::fromStdString(encoded.get_str()) : QString{};
    if (m_state.confirmationState != QLatin1String("recovery_confirmed") || !IsCanonicalNonNullPaymasterHash(m_state.recoveryTransactionId) ||
        !IsCanonicalNonNullPaymasterHash(txid) || txid != m_state.recoveryTransactionId) {
        observationFailed();
        return {CompletionKind::RECOVERY_MISMATCH};
    }
    m_completion_verified = true;
    if (m_state.terminalNoticeShown) return {CompletionKind::ALREADY_SHOWN};
    return {CompletionKind::RECOVERY};
}

void SendController::clearRecoveryReview()
{
    m_state.recoveryAuthorizationCommitment.clear();
    m_state.recoveryConfirmationGuard.Reset();
}

void SendController::fallbackCompleted()
{
    clearReview();
    clearRecoveryReview();
    m_state.recoveryMaximumServiceFeeCents = 0;
    m_state.recoveryActive = false;
}

bool SendController::restoreRequest(const QString& request_id, RequestSource source)
{
    if (!m_state.requestId.isEmpty() || !DigiDollar::Paymaster::IsCanonicalRequestId(request_id.toStdString())) return false;
    clearAfterClosure();
    m_state.requestId = request_id;
    m_state.sessionPersisted = source == RequestSource::PERSISTED;
    return true;
}

bool SendController::beginTransfer(const QString& request_id, const QString& privacy)
{
    if (!clearAfterClosure()) return false;
    m_state.requestId = request_id;
    m_state.sessionPrivacy = privacy;
    return true;
}

void SendController::bindInput(const QString& address, CAmount amount)
{
    m_state.address = address;
    m_state.amountCents = amount;
    m_state.amount = amount / 100.0;
}

bool SendController::beginRetry()
{
    if (!allows(QStringLiteral("retry_same")) ||
        (m_state.artifact != QLatin1String("user_psbt") && m_state.artifact != QLatin1String("final_transaction"))) return false;
    invalidateClosure();
    m_state.activeRetryRequest = m_state.requestId;
    m_state.activeRetryStarted.start();
    return true;
}

void SendController::stopRetry()
{
    m_state.activeRetryRequest.clear();
    m_state.activeRetryStarted.invalidate();
}

bool SendController::beginRecovery(qint64 maximum_fee)
{
    if (!allows(QStringLiteral("cancel_to_self")) || m_state.sessionPrivacy.isEmpty() || maximum_fee < 0) return false;
    invalidateClosure();
    clearRecoveryReview();
    m_state.recoveryMaximumServiceFeeCents = maximum_fee;
    m_state.recoveryActive = true;
    return true;
}

UniValue SendController::startRecoveryCall(bool retry_transport)
{
    invalidateClosure();
    UniValue lookup{UniValue::VOBJ};
    lookup.pushKV("request_id", m_state.requestId.toStdString());
    UniValue options{UniValue::VOBJ};
    options.pushKV("maximum_recovery_service_fee_cents", m_state.recoveryMaximumServiceFeeCents);
    if (m_state.recoveryAuthorizationCommitment.isEmpty()) options.pushKV("prepare_only", true);
    else options.pushKV("recovery_authorization_commitment", m_state.recoveryAuthorizationCommitment.toStdString());

    const auto request = [&lookup](const UniValue& request_options) {
        UniValue params{UniValue::VARR};
        params.push_back(lookup);
        params.push_back("cancel_to_self");
        params.push_back(request_options);
        return params;
    };
    m_state.activeRecoveryParams = request(options);
    if (!m_state.activeRecoveryStarted.isValid()) m_state.activeRecoveryStarted.start();
    if (!retry_transport) return m_state.activeRecoveryParams;

    // A user click may clear a failed transport outcome once. Timer-driven
    // continuations reuse the request without resetting the connection budget.
    options.pushKV("retry_transport", true);
    return request(options);
}

void SendController::stopSendContinuation()
{
    m_state.activeSendParams = UniValue{};
    m_state.activeSendStarted.invalidate();
}

void SendController::observeOnly()
{
    clearContinuations();
    m_state.recoveryActive = false;
    clearReview();
    clearRecoveryReview();
}

void SendController::clearContinuations()
{
    stopRetry();
    m_state.activeRecoveryParams = UniValue{};
    m_state.activeRecoveryStarted.invalidate();
    stopSendContinuation();
}

SendController::ReplyToken SendController::beginContinuation()
{
    invalidateClosure();
    ++m_state.sendGeneration;
    return replyToken();
}

bool SendController::receiveContinuation(const ReplyToken& token)
{
    if (!accepts(token)) return false;
    ++m_state.sendGeneration;
    return true;
}

bool SendController::confirmSelection(const PaymasterConfirmationSelection& selection, uint64_t wallet_generation, qint64 now)
{
    if (wallet_generation != m_state.walletGeneration || m_state.preparationCancelRequested ||
        selection.recipient != m_state.address || selection.expires_at <= now || !m_state.confirmationGuard.Accept(selection)) return false;
    m_state.authorizationCommitment = selection.authorization_commitment;
    return true;
}

bool SendController::confirmRecovery(const PaymasterRecoveryConfirmationSelection& selection, uint64_t wallet_generation, qint64 now)
{
    if (wallet_generation != m_state.walletGeneration || selection.expires_at <= now ||
        selection.privacy_profile != m_state.sessionPrivacy || !m_state.recoveryConfirmationGuard.Accept(selection)) return false;
    m_state.recoveryAuthorizationCommitment = selection.authorization_commitment;
    return true;
}

void SendController::setSnapshotForTesting(const PaymasterSessionSnapshot& snapshot, bool persisted)
{
    m_state.observationAvailable = true;
    m_state.requestId = snapshot.request_id;
    m_state.sessionId = snapshot.session_id;
    m_state.sessionState = snapshot.state;
    m_state.unsignedClosed = snapshot.unsigned_closed;
    m_state.offerReadyForReview = snapshot.offer_ready_for_review;
    m_state.artifact = snapshot.artifact;
    m_state.attemptState = snapshot.attempt_state;
    m_state.pendingPhase = snapshot.pending_phase;
    m_state.allowedActions = snapshot.allowed_actions;
    m_state.allowedActionsKnown = snapshot.allowed_actions_known;
    m_state.providerApprovalAccepted = snapshot.provider_approval_accepted;
    m_state.publicationCommitment = snapshot.publication_commitment;
    m_state.recoveryExpiresAt = snapshot.recovery_expires_at;
    m_state.recoverySigned = snapshot.recovery_signed;
    m_state.recoverySuggestedAt = snapshot.recovery_suggested_at;
    m_state.sessionPersisted = persisted;
    bindInput(snapshot.recipient, snapshot.requested_amount_cents);
}

SendController::PreparedDecision SendController::preparedReply(const UniValue& result)
{
    const auto& encoded = result.find_value("authorization_commitment");
    const QString commitment = encoded.isStr() ? QString::fromStdString(encoded.get_str()) : QString{};
    const auto block = [&](PreparedEffect effect, bool invalidate_review) {
        observationFailed();
        if (invalidate_review) {
            m_state.authorizationCommitment.clear();
            m_state.confirmationGuard.Reset();
        }
        return PreparedDecision{effect, commitment};
    };
    if (!commitment.isEmpty() && !IsCanonicalNonNullPaymasterHash(commitment))
        return block(PreparedEffect::MALFORMED_COMMITMENT, true);
    if (!m_state.authorizationCommitment.isEmpty() && commitment != m_state.authorizationCommitment)
        return block(PreparedEffect::CHANGED_COMMITMENT, true);
    const auto& authorization = result.find_value("authorization_required");
    if (!authorization.isNull() && !authorization.isBool())
        return block(PreparedEffect::INVALID_AUTHORIZATION_FLAG, false);
    if (authorization.isTrue()) {
        stop();
        if (commitment.isEmpty()) {
            observationFailed();
            return {PreparedEffect::MISSING_COMMITMENT, commitment};
        }
        return {PreparedEffect::REVIEW, commitment};
    }
    if (m_state.sessionState == QLatin1String("AWAITING_WALLET_UNLOCK")) {
        stop();
        return {!m_state.allowedActionsKnown || allows(QStringLiteral("resume"))
            ? PreparedEffect::UNLOCK : PreparedEffect::WAIT, commitment};
    }
    if (m_state.activeSendParams.isArray() && !m_state.authorizationCommitment.isEmpty() &&
        m_state.artifact.isEmpty() &&
        (m_state.sessionState == QLatin1String("AUTHORIZED") || m_state.sessionState == QLatin1String("PENDING_PROVIDER") ||
         (result.find_value("processed").isFalse() && result.find_value("authorization_accepted").isTrue() &&
          authorization.isFalse() && m_state.sessionState == QLatin1String("AWAITING_USER_SIGNATURE"))))
        return {PreparedEffect::RECONCILE_ARTIFACT, commitment};
    if (!canContinue(true)) {
        m_state.activeSendParams = UniValue{};
        m_state.activeSendStarted.invalidate();
    }
    return {PreparedEffect::POLL, commitment};
}

SendController::RecoveryDecision SendController::recoveryReply(
    const UniValue& result, const PaymasterRecoveryConfirmationSelection& selection, qint64 now)
{
    const auto& recovery = result.find_value("recovery");
    if (!recovery.isObject()) return {RecoveryEffect::MISSING_MANIFEST};
    if (!m_state.recoveryAuthorizationCommitment.isEmpty() &&
        selection.authorization_commitment != m_state.recoveryAuthorizationCommitment)
        return {RecoveryEffect::CHANGED_COMMITMENT};
    const auto timing = ReadRecoveryTiming(recovery, now);
    const auto stage = timing.stage;
    if (stage == RecoveryStage::UNKNOWN) return {RecoveryEffect::UNKNOWN_PHASE};
    if (!timing.valid || selection.expires_at != timing.expires_at) return {RecoveryEffect::INVALID_EXPIRY};
    if (timing.unsigned_expired) {
        observeOnly();
        m_state.allowedActions.removeAll(QStringLiteral("recover"));
        m_state.allowedActions.removeAll(QStringLiteral("cancel_to_self"));
        return {RecoveryEffect::EXPIRED};
    }
    const auto& accepted = recovery.find_value("authorization_accepted");
    if (!accepted.isNull() && !accepted.isBool()) return {RecoveryEffect::INVALID_ACCEPTANCE};
    if (stage == RecoveryStage::UNSIGNED && m_state.recoveryAuthorizationCommitment.isEmpty() && !selection.authorization_commitment.isEmpty())
        return {RecoveryEffect::REVIEW};
    if (!m_state.recoveryAuthorizationCommitment.isEmpty() && !accepted.isTrue()) return {RecoveryEffect::REJECTED};
    const auto& phase_value = recovery.find_value("phase");
    const QString phase = phase_value.isStr() ? QString::fromStdString(phase_value.get_str()) : QString{};
    const auto& broadcast = result.find_value("broadcast");
    const auto& broadcast_error = result.find_value("broadcast_error");
    if ((!broadcast.isNull() && !broadcast.isBool()) ||
        (!broadcast_error.isNull() && (!broadcast_error.isStr() || broadcast_error.get_str().size() > 1024)))
        return {RecoveryEffect::INVALID_BROADCAST};
    const bool preparing = m_state.recoveryAuthorizationCommitment.isEmpty() &&
        (phase == QLatin1String("capacity_pending") || phase == QLatin1String("request_ready"));
    const bool finishing_signed = !m_state.recoveryAuthorizationCommitment.isEmpty() && accepted.isTrue() && phase == QLatin1String("user_signed");
    if (!m_state.recoveryActive || !allows(QStringLiteral("cancel_to_self")) || (!preparing && !finishing_signed)) {
        m_state.activeRecoveryParams = UniValue{};
        m_state.activeRecoveryStarted.invalidate();
        m_state.recoveryActive = false;
    }
    return {RecoveryEffect::POLL, phase, broadcast_error.isStr() ? QString::fromStdString(broadcast_error.get_str()) : QString{}, broadcast.isTrue()};
}

bool ReadInt64(const UniValue& object, const char* key, qint64& value)
{
    const UniValue& encoded = object.find_value(key);
    if (!encoded.isNum()) return false;
    try {
        value = encoded.getInt<qint64>();
    } catch (const std::exception&) {
        return false;
    }
    return true;
}


bool IsKnownSessionState(const QString& state)
{
    return DigiDollar::Paymaster::ParseSessionStateName(state.toStdString()).has_value();
}

bool IsKnownAttemptState(const QString& state)
{
    static const QStringList STATES{
        QStringLiteral("CANDIDATE"),
        QStringLiteral("QUOTED"),
        QStringLiteral("USER_SIGNED"),
        QStringLiteral("USER_PSBT_ACCEPTED"),
        QStringLiteral("PROVIDER_SIGNED"),
        QStringLiteral("FINAL_COMMITTED"),
        QStringLiteral("BROADCAST"),
        QStringLiteral("STEMPOOL"),
        QStringLiteral("MEMPOOL"),
        QStringLiteral("REJECTED"),
        QStringLiteral("QUOTE_EXPIRED"),
        QStringLiteral("AMBIGUOUS"),
        QStringLiteral("CONFLICTED"),
    };
    return STATES.contains(state);
}

bool IsKnownPaymasterArtifact(const QString& artifact)
{
    return artifact == QStringLiteral("none") ||
        artifact == QStringLiteral("pruned_session") ||
        artifact == QStringLiteral("user_psbt") ||
        artifact == QStringLiteral("final_transaction") ||
        artifact == QStringLiteral("alternative_recovery");
}

bool IsKnownPaymasterResultStatus(const QString& status)
{
    return status == QStringLiteral("no_final_commit") ||
        status == QStringLiteral("user_psbt_accepted") ||
        status == QStringLiteral("final_committed") ||
        status == QStringLiteral("broadcast_attempted") ||
        status == QStringLiteral("slot_unavailable") ||
        status == QStringLiteral("rejected");
}

bool IsKnownPaymasterAction(const QString& action)
{
    return action == QStringLiteral("refresh") ||
        action == QStringLiteral("dismiss") ||
        action == QStringLiteral("resume") ||
        action == QStringLiteral("retry_same") ||
        action == QStringLiteral("replacement_status") ||
        action == QStringLiteral("fallback") ||
        action == QStringLiteral("abandon_unsigned") ||
        action == QStringLiteral("publish") ||
        action == QStringLiteral("unlock_to_publish") ||
        action == QStringLiteral("resume_provider_signature") ||
        action == QStringLiteral("recover") ||
        action == QStringLiteral("cancel_to_self");
}

bool IsTerminalPaymasterState(const QString& state)
{
    return state == QStringLiteral("CONFIRMED") ||
        state == QStringLiteral("CANCELED_SAFE");
}

bool SendController::decodeSnapshot(const UniValue& result,
                                    PaymasterSessionSnapshot& snapshot,
                                    QString& error)
{
    if (!result.isObject()) {
        error = QStringLiteral("response is not an object");
        return false;
    }
    const UniValue& embedded_session = result.find_value("session");
    const bool wrapped = embedded_session.isObject();
    snapshot.authoritative = wrapped;
    const UniValue& session = wrapped ? embedded_session : result;
    const auto read_string = [](const UniValue& object, const char* key) {
        const UniValue& value = object.find_value(key);
        return value.isStr() ? QString::fromStdString(value.get_str())
                             : QString{};
    };

    snapshot.request_id = read_string(session, "request_id");
    snapshot.session_id = read_string(session, "session_id");
    snapshot.state = read_string(session, "session_state");
    snapshot.pending_phase = read_string(session, "pending_phase");
    snapshot.broadcast_state = read_string(session, "broadcast_state");
    snapshot.confirmation_state = read_string(session, "confirmation_state");
    snapshot.recipient = read_string(session, "to_address");
    snapshot.resume_params = DecodeResumeOrder(session);
    snapshot.merchant_voucher_required = session.find_value("resume_order").find_value("merchant_voucher_required").isTrue();
    if (snapshot.recipient.isEmpty() && snapshot.resume_params.isArray())
        snapshot.recipient = QString::fromStdString(snapshot.resume_params[0].get_str());
    if (!wrapped && snapshot.recipient.isEmpty()) {
        snapshot.recipient = read_string(result, "to_address");
    }
    snapshot.privacy_profile = read_string(session, "privacy_profile");
    const UniValue& requested_mode = session.find_value("requested_fee_mode");
    if (!requested_mode.isNull()) {
        if (!requested_mode.isStr() || (requested_mode.get_str() != "paymaster" && requested_mode.get_str() != "auto")) {
            error = QStringLiteral("invalid persisted Paymaster fee mode");
            return false;
        }
        snapshot.restored_options.pushKV("fee_mode", requested_mode);
    }
    for (const char* key : {"subtract_paymaster_fee_from_amount", "send_all_spendable_dd"}) {
        const auto& value = session.find_value(key);
        if (!value.isNull()) {
            if (!value.isBool()) {
                error = QStringLiteral("invalid persisted amount semantics");
                return false;
            }
            snapshot.restored_options.pushKV(key, value);
        }
    }
    qint64 created_at{0};
    if (session.exists("created_at") &&
        (!ReadInt64(session, "created_at", created_at) || created_at <= 0)) {
        error = QStringLiteral("invalid session creation time");
        return false;
    }
    snapshot.recovery_suggested_at = -1;
    if (session.exists("recovery_suggested_at")) {
        if (!ReadInt64(session, "recovery_suggested_at", snapshot.recovery_suggested_at) || snapshot.recovery_suggested_at < 0) {
            error = QStringLiteral("invalid recovery suggestion time");
            return false;
        }
    } else if (!session.exists("outcome")) {
        // Older replies carry only the creation time. Apply Core's compatibility rule.
        const auto state = DigiDollar::Paymaster::ParseSessionStateName(snapshot.state.toStdString());
        if (state) snapshot.recovery_suggested_at = DigiDollar::Paymaster::ClientRecoverySuggestedAt(*state, created_at).value_or(-1);
    }
    snapshot.transaction_id = read_string(session, "txid");
    snapshot.recovery_transaction_id = read_string(session, "recovery_txid");
    const UniValue& reported_final = session.find_value("final");
    if ((wrapped && !reported_final.isBool()) ||
        (!reported_final.isNull() && !reported_final.isBool())) {
        error = QStringLiteral("session final marker is not a boolean");
        return false;
    }
    snapshot.reported_final = reported_final.isBool() &&
        reported_final.get_bool();

    if (!IsKnownSessionState(snapshot.state) ||
        (wrapped && (snapshot.request_id.isEmpty() ||
                     snapshot.session_id.isEmpty())) ||
        (!snapshot.session_id.isEmpty() &&
         !IsCanonicalNonNullPaymasterHash(snapshot.session_id)) ||
        (!snapshot.request_id.isEmpty() &&
         !DigiDollar::Paymaster::IsCanonicalRequestId(
             snapshot.request_id.toStdString())) ||
        snapshot.recipient.size() > 160) {
        error = QStringLiteral("invalid session identity, state or recipient");
        return false;
    }
    if ((!snapshot.transaction_id.isEmpty() &&
         !IsCanonicalNonNullPaymasterHash(snapshot.transaction_id)) ||
        (!snapshot.recovery_transaction_id.isEmpty() &&
         !IsCanonicalNonNullPaymasterHash(
             snapshot.recovery_transaction_id))) {
        error = QStringLiteral("invalid payment or recovery transaction id");
        return false;
    }

    if (!snapshot.pending_phase.isEmpty() &&
        snapshot.pending_phase != QStringLiteral("NONE") &&
        snapshot.pending_phase != QStringLiteral("USER_SIGNATURE_SENT") &&
        snapshot.pending_phase != QStringLiteral("CLIENT_SIGNATURE_LOCAL") &&
        snapshot.pending_phase != QStringLiteral("PROVIDER_SIGNED_KNOWN") &&
        snapshot.pending_phase != QStringLiteral("PENDING_NETWORK") &&
        snapshot.pending_phase != QStringLiteral("CANCEL_MEMPOOL")) {
        error = QStringLiteral("unknown pending phase");
        return false;
    }
    if (!snapshot.confirmation_state.isEmpty() &&
        snapshot.confirmation_state != QStringLiteral("unconfirmed") &&
        snapshot.confirmation_state != QStringLiteral("payment_confirmed") &&
        snapshot.confirmation_state != QStringLiteral("recovery_confirmed") &&
        snapshot.confirmation_state != QStringLiteral("conflicted") &&
        snapshot.confirmation_state != QStringLiteral("unknown")) {
        error = QStringLiteral("unknown confirmation state");
        return false;
    }
    const UniValue& payment_confirmed = session.find_value("payment_confirmed");
    const QString payment_status = read_string(session, "status");
    if ((!payment_confirmed.isNull() && !payment_confirmed.isBool()) ||
        (snapshot.confirmation_state == QStringLiteral("payment_confirmed") &&
         (!payment_confirmed.isTrue() || payment_status != QStringLiteral("success"))) ||
        (payment_confirmed.isTrue() &&
         (snapshot.confirmation_state != QStringLiteral("payment_confirmed") ||
          payment_status != QStringLiteral("success")))) {
        error = QStringLiteral("inconsistent recipient payment confirmation");
        return false;
    }
    if (!snapshot.broadcast_state.isEmpty() &&
        snapshot.broadcast_state != QStringLiteral("not_attempted") &&
        snapshot.broadcast_state != QStringLiteral("unknown") &&
        snapshot.broadcast_state != QStringLiteral("accepted_mempool") &&
        snapshot.broadcast_state != QStringLiteral("accepted_stempool") &&
        snapshot.broadcast_state != QStringLiteral("confirmed")) {
        error = QStringLiteral("unknown broadcast state");
        return false;
    }

    const UniValue& attempt = result.find_value("attempt");
    if ((wrapped && !result.exists("attempt")) ||
        (!attempt.isNull() && !attempt.isObject())) {
        error = QStringLiteral("attempt is not an object");
        return false;
    }
    const UniValue& recovery = result.find_value("recovery");
    if (wrapped && (!result.exists("recovery") ||
                    (!recovery.isNull() && !recovery.isObject()))) {
        error = QStringLiteral("recovery is neither an object nor null");
        return false;
    }
    const UniValue& requires_attention =
        result.find_value("requires_attention");
    if (wrapped && !requires_attention.isBool()) {
        error = QStringLiteral("refresh response omitted requires_attention");
        return false;
    }
    snapshot.attempt_state = attempt.isObject()
        ? read_string(attempt, "attempt_state")
        : read_string(result, "attempt_state");
    if (snapshot.privacy_profile.isEmpty() && attempt.isObject()) {
        snapshot.privacy_profile = read_string(attempt, "privacy_profile");
    }
    if (snapshot.privacy_profile.isEmpty()) {
        snapshot.privacy_profile = read_string(result, "privacy_profile");
    }
    if (snapshot.resume_params.isArray()) {
        const QString restored_privacy = QString::fromStdString(snapshot.resume_params[6].find_value("privacy").get_str());
        if (snapshot.privacy_profile.isEmpty()) snapshot.privacy_profile = restored_privacy;
        else if (snapshot.privacy_profile != restored_privacy) snapshot.resume_params = UniValue{};
    }
    if (!snapshot.privacy_profile.isEmpty() &&
        snapshot.privacy_profile != QStringLiteral("standard") &&
        snapshot.privacy_profile != QStringLiteral("high")) {
        error = QStringLiteral("unknown privacy profile");
        return false;
    }
    if (!snapshot.attempt_state.isEmpty() &&
        !IsKnownAttemptState(snapshot.attempt_state)) {
        error = QStringLiteral("unknown attempt state");
        return false;
    }
    snapshot.provider_id = read_string(session, "provider_id");
    if (!wrapped && snapshot.provider_id.isEmpty()) {
        snapshot.provider_id = read_string(result, "provider_id");
    }
    if (snapshot.provider_id.isEmpty() && attempt.isObject()) {
        snapshot.provider_id = read_string(attempt, "provider_id");
    }
    snapshot.policy_hash = read_string(session, "policy_hash");
    if (!wrapped && snapshot.policy_hash.isEmpty()) {
        snapshot.policy_hash = read_string(result, "policy_hash");
    }
    if ((!snapshot.provider_id.isEmpty() &&
         !IsCanonicalNonNullPaymasterHash(snapshot.provider_id)) ||
        (!snapshot.policy_hash.isEmpty() &&
         !IsCanonicalNonNullPaymasterHash(snapshot.policy_hash))) {
        error = QStringLiteral("invalid provider or policy binding");
        return false;
    }

    const UniValue& artifact = result.find_value("artifact");
    if (artifact.isStr()) {
        snapshot.artifact = QString::fromStdString(artifact.get_str());
        if (!IsKnownPaymasterArtifact(snapshot.artifact)) {
            error = QStringLiteral("unknown persisted artifact");
            return false;
        }
    } else if (wrapped) {
        error = QStringLiteral("refresh response omitted the artifact");
        return false;
    }

    const UniValue& actions = result.find_value("allowed_actions");
    if (actions.isArray()) {
        if (actions.size() > 8) {
            error = QStringLiteral("too many allowed actions");
            return false;
        }
        for (const UniValue& action_value : actions.getValues()) {
            if (!action_value.isStr()) {
                error = QStringLiteral("allowed action is not a string");
                return false;
            }
            const QString action = QString::fromStdString(action_value.get_str());
            if (!IsKnownPaymasterAction(action) ||
                snapshot.allowed_actions.contains(action)) {
                error = QStringLiteral("unknown or duplicate allowed action");
                return false;
            }
            snapshot.allowed_actions.push_back(action);
        }
        snapshot.allowed_actions_known = true;
    } else if (wrapped) {
        error = QStringLiteral("refresh response omitted allowed actions");
        return false;
    }
    if (!wrapped && (snapshot.artifact == QStringLiteral("pruned_session") ||
                     snapshot.allowed_actions.contains(QStringLiteral("dismiss")))) {
        error = QStringLiteral("pruned closure requires an authoritative session");
        return false;
    }
    if (!wrapped && snapshot.artifact == QStringLiteral("user_psbt") &&
        snapshot.allowed_actions.contains(QStringLiteral("abandon_unsigned"))) {
        error = QStringLiteral("local signature cancellation requires an authoritative session");
        return false;
    }
    if (wrapped) {
        const bool pruned = snapshot.artifact == QStringLiteral("pruned_session");
        const bool dismiss = snapshot.allowed_actions.contains(QStringLiteral("dismiss"));
        qint64 attempts_count{-1};
        const auto& reserved = session.find_value("reserved_user_inputs");
        if (pruned != dismiss || (pruned &&
            (!snapshot.reported_final ||
             (!IsTerminalPaymasterState(snapshot.state) && snapshot.state != QLatin1String("FAILED") &&
              snapshot.state != QLatin1String("CONFLICTED")) ||
             snapshot.allowed_actions.size() != 2 || !snapshot.allowed_actions.contains(QStringLiteral("refresh")) ||
             !attempt.isNull() || !recovery.isNull() || requires_attention.get_bool() ||
             session.exists("created_at") || session.exists("updated_at") ||
             !snapshot.pending_phase.isEmpty() || !snapshot.recipient.isEmpty() ||
             !ReadInt64(session, "provider_attempts", attempts_count) || attempts_count != 0 ||
             !reserved.isArray() || !reserved.empty() ||
             session.find_value("payment_confirmed").isTrue() ||
             !result.find_value("result_status").isNull() || !result.find_value("result_sequence").isNull()))) {
            error = QStringLiteral("invalid pruned session closure");
            return false;
        }
        const bool recovery_artifact =
            snapshot.artifact == QStringLiteral("alternative_recovery");
        // Only Core can prove that a local signature was never released. Its
        // explicit cancellation capability still needs a consistent snapshot.
        const bool local_signature = snapshot.artifact == QStringLiteral("user_psbt") &&
                                     snapshot.state == QStringLiteral("PENDING_PROVIDER") &&
                                     snapshot.attempt_state == QStringLiteral("USER_SIGNED") &&
                                     snapshot.pending_phase == QStringLiteral("CLIENT_SIGNATURE_LOCAL") &&
                                     !snapshot.reported_final && !requires_attention.get_bool() &&
                                     session.find_value("txid").isNull() && session.find_value("recovery_txid").isNull() &&
                                     result.find_value("result_status").isNull() &&
                                     (snapshot.broadcast_state == QStringLiteral("unknown") ||
                                      snapshot.broadcast_state == QStringLiteral("not_attempted")) &&
                                     (snapshot.confirmation_state == QStringLiteral("unconfirmed") ||
                                      snapshot.confirmation_state == QStringLiteral("unknown"));
        if (recovery_artifact != recovery.isObject() ||
            ((snapshot.artifact == QStringLiteral("user_psbt") ||
              snapshot.artifact == QStringLiteral("final_transaction")) &&
             !attempt.isObject()) ||
            (snapshot.allowed_actions.contains(
                 QStringLiteral("retry_same")) &&
             snapshot.artifact != QStringLiteral("user_psbt") &&
             snapshot.artifact != QStringLiteral("final_transaction")) ||
            ((snapshot.allowed_actions.contains(QStringLiteral("resume")) ||
              snapshot.allowed_actions.contains(QStringLiteral("fallback")) ||
              (snapshot.allowed_actions.contains(QStringLiteral("abandon_unsigned")) && !local_signature)) &&
             snapshot.artifact != QStringLiteral("none"))) {
            error = QStringLiteral(
                "artifact, attempt, recovery and allowed actions disagree");
            return false;
        }

        if (recovery.isObject()) {
            const auto stage = ReadRecoveryStage(recovery);
            if (stage == RecoveryStage::UNKNOWN) {
                error = QStringLiteral("unknown recovery phase");
                return false;
            }
            const auto timing = ReadRecoveryTiming(recovery, QDateTime::currentSecsSinceEpoch());
            if (!timing.valid) {
                error = QStringLiteral("inconsistent recovery expiry fields");
                return false;
            }
            if (timing.unsigned_expired) {
                snapshot.allowed_actions.removeAll(QStringLiteral("recover"));
                snapshot.allowed_actions.removeAll(QStringLiteral("cancel_to_self"));
            }
            snapshot.recovery_expires_at = timing.expires_at;
            snapshot.recovery_signed = stage == RecoveryStage::SIGNED;
            if (snapshot.confirmation_state == QStringLiteral("recovery_confirmed") && snapshot.recovery_signed) {
                snapshot.recovery_inputs = RecoveryReturnInputs(recovery, snapshot.recovery_transaction_id);
            }
        }

        // Only Core can prove that a failed unsigned session has no remaining
        // authorization or live reservation; it reports that as
        // unsigned_closed. FAILED alone is insufficient, and an absent token
        // proves nothing. The fields below only veto a token they contradict.
        const UniValue& core_unsigned_closed = result.find_value("unsigned_closed");
        if (!core_unsigned_closed.isNull() && !core_unsigned_closed.isBool()) {
            error = QStringLiteral("unsigned_closed is not a boolean");
            return false;
        }
        const bool unsigned_attempt = attempt.isNull() ||
                                      snapshot.attempt_state == QStringLiteral("CANDIDATE") ||
                                      snapshot.attempt_state == QStringLiteral("QUOTED") ||
                                      snapshot.attempt_state == QStringLiteral("QUOTE_EXPIRED") ||
                                      snapshot.attempt_state == QStringLiteral("REJECTED");
        snapshot.unsigned_closed = core_unsigned_closed.isTrue() &&
                                   (!result.exists("authorization_may_exist") || result.find_value("authorization_may_exist").isFalse()) &&
                                   snapshot.state == QStringLiteral("FAILED") &&
                                   payment_status == QStringLiteral("failed") && unsigned_attempt &&
                                   snapshot.reported_final && snapshot.artifact == QStringLiteral("none") &&
                                   !requires_attention.get_bool() && (payment_confirmed.isBool() && !payment_confirmed.get_bool()) &&
                                   snapshot.allowed_actions.size() == 1 &&
                                   snapshot.allowed_actions.front() == QStringLiteral("refresh") &&
                                   (snapshot.pending_phase.isEmpty() || snapshot.pending_phase == QStringLiteral("NONE")) &&
                                   snapshot.broadcast_state == QStringLiteral("not_attempted") &&
                                   snapshot.confirmation_state == QStringLiteral("unconfirmed") &&
                                   snapshot.transaction_id.isEmpty() && snapshot.recovery_transaction_id.isEmpty() &&
                                   result.find_value("result_status").isNull() &&
                                   result.find_value("result_sequence").isNull();

        // A crash may leave a CREATED record before an attempt and recipient
        // are persisted. Its unsigned cancellation is a valid recipientless
        // FAILED snapshot as well. Neither exception can authorize a payment.
        qint64 provider_attempts{-1};
        const UniValue& inputs = session.find_value("reserved_user_inputs");
        const bool recipientless_closed = snapshot.unsigned_closed &&
                                          attempt.isNull() &&
                                          ReadInt64(session, "provider_attempts", provider_attempts) && provider_attempts == 0 &&
                                          inputs.isArray() && inputs.empty();
        const bool recipientless_created = snapshot.recipient.isEmpty() &&
                                           snapshot.state == QStringLiteral("CREATED") &&
                                           snapshot.artifact == QStringLiteral("none") &&
                                           !attempt.isObject();
        // A restored wallet can retain input reservations from before the
        // first attempt or an address was saved. Accept observation only.
        const bool reserved_observation = snapshot.state == QStringLiteral("INPUTS_RESERVED") &&
            snapshot.artifact == QStringLiteral("none") && !snapshot.reported_final &&
            snapshot.allowed_actions.size() == 1 && snapshot.allowed_actions.front() == QStringLiteral("refresh") &&
            attempt.isNull() && recovery.isNull() && !snapshot.resume_params.isArray() &&
            ReadInt64(session, "provider_attempts", provider_attempts) && provider_attempts == 0 &&
            inputs.isArray() && !inputs.empty() && payment_confirmed.isFalse() && core_unsigned_closed.isFalse() &&
            (snapshot.pending_phase.isEmpty() || snapshot.pending_phase == QStringLiteral("NONE")) &&
            snapshot.transaction_id.isEmpty() && snapshot.recovery_transaction_id.isEmpty() &&
            result.find_value("result_status").isNull() && result.find_value("result_sequence").isNull();
        if (snapshot.recipient.isEmpty() && !recipientless_created && !recipientless_closed && !reserved_observation && !pruned) {
            error = QStringLiteral(
                "session recipient is unavailable for an actionable artifact");
            return false;
        }
        if (recipientless_created) {
            snapshot.allowed_actions.removeAll(QStringLiteral("resume"));
            snapshot.allowed_actions.removeAll(QStringLiteral("fallback"));
            snapshot.allowed_actions.removeAll(QStringLiteral("retry_same"));
            snapshot.allowed_actions.removeAll(QStringLiteral("recover"));
            snapshot.allowed_actions.removeAll(QStringLiteral("cancel_to_self"));
        }
    }

    const UniValue& result_status = result.find_value("result_status");
    const UniValue& result_sequence = result.find_value("result_sequence");
    if (wrapped && (!result.exists("result_status") ||
                    !result.exists("result_sequence"))) {
        error = QStringLiteral("refresh response omitted provider result state");
        return false;
    }
    if (result_status.isNull() != result_sequence.isNull()) {
        error = QStringLiteral("provider result status and sequence disagree");
        return false;
    }
    if (!result_status.isNull()) {
        if (!result_status.isStr()) {
            error = QStringLiteral("invalid provider result status");
            return false;
        }
        snapshot.result_status =
            QString::fromStdString(result_status.get_str());
        if (!IsKnownPaymasterResultStatus(snapshot.result_status)) {
            error = QStringLiteral("unknown provider result status");
            return false;
        }
    }
    if (!result_sequence.isNull() &&
        (!ReadInt64(result, "result_sequence",
                    snapshot.result_sequence) ||
         snapshot.result_sequence < 0)) {
        error = QStringLiteral("invalid provider result sequence");
        return false;
    }

    const UniValue& presentation = wrapped ? session : result;
    const UniValue& payment = presentation.find_value("payment_cents");
    const UniValue& fee = presentation.find_value("service_fee_cents");
    const UniValue& total = presentation.find_value("user_total_cents");
    const bool any_cost = !payment.isNull() || !fee.isNull() || !total.isNull();
    if (any_cost) {
        if (!ReadInt64(presentation, "payment_cents", snapshot.payment_cents) ||
            !ReadInt64(presentation, "service_fee_cents", snapshot.service_fee_cents) ||
            !ReadInt64(presentation, "user_total_cents", snapshot.total_cents) ||
            snapshot.payment_cents <= 0 || snapshot.service_fee_cents < 0 ||
            snapshot.payment_cents >
                DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS ||
            snapshot.service_fee_cents >
                DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS ||
            snapshot.payment_cents >
                std::numeric_limits<qint64>::max() -
                    snapshot.service_fee_cents ||
            snapshot.total_cents !=
                snapshot.payment_cents + snapshot.service_fee_cents) {
            error = QStringLiteral("invalid payment totals");
            return false;
        }
        snapshot.has_costs = true;
    }

    const UniValue& requested = session.find_value("requested_amount_cents");
    if (!requested.isNull() &&
        (!ReadInt64(session, "requested_amount_cents",
                    snapshot.requested_amount_cents) ||
         snapshot.requested_amount_cents <= 0 ||
         snapshot.requested_amount_cents >
             DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS)) {
        error = QStringLiteral("invalid requested amount");
        return false;
    }

    const UniValue& expiry = presentation.find_value("expires_at");
    if (!expiry.isNull()) {
        if (!ReadInt64(presentation, "expires_at", snapshot.expires_at) ||
            snapshot.expires_at <= 0) {
            error = QStringLiteral("invalid expiry");
            return false;
        }
        snapshot.has_expiry = true;
    }
    // AWAITING_USER_SIGNATURE also covers a queued quote request. Only a
    // quoted attempt or exact commitment with current costs is reviewable.
    snapshot.offer_ready_for_review = snapshot.state == QStringLiteral("AWAITING_USER_SIGNATURE") &&
                                      snapshot.has_costs && snapshot.has_expiry && snapshot.expires_at > QDateTime::currentSecsSinceEpoch() &&
                                      (snapshot.attempt_state == QStringLiteral("QUOTED") ||
                                       (result.find_value("authorization_required").isTrue() &&
                                        IsCanonicalNonNullPaymasterHash(read_string(result, "authorization_commitment"))));
    const bool publish = snapshot.allowed_actions.contains(QStringLiteral("publish"));
    const bool unlock = snapshot.allowed_actions.contains(QStringLiteral("unlock_to_publish"));
    const bool pending = snapshot.allowed_actions.contains(QStringLiteral("resume_provider_signature"));
    // Generic preparation cannot collect a signature for accepted terms. When
    // Core cannot currently offer the next step, wait for a fresh observation.
    // An outage can remove every signature/publication action without
    // revoking the approval. Keep this fact separate from permission to act.
    snapshot.provider_approval_accepted = session.find_value("authorization_accepted").isTrue() &&
                                          (publish || unlock || pending || IsProviderFirst(session.find_value("resume_order")));
    if (snapshot.provider_approval_accepted) {
        snapshot.allowed_actions.removeAll(QStringLiteral("resume"));
        snapshot.offer_ready_for_review = false;
    }
    if (publish || unlock || pending) {
        snapshot.publication_commitment = read_string(session, "authorization_commitment");
        if (!wrapped || !attempt.isObject() || !snapshot.has_costs ||
            !session.find_value("authorization_accepted").isTrue() ||
            !IsCanonicalNonNullPaymasterHash(snapshot.publication_commitment) ||
            ((unlock || pending) && (publish || (unlock && pending) || snapshot.artifact != QStringLiteral("none") ||
                snapshot.attempt_state != QStringLiteral("QUOTED") ||
                (snapshot.state != QStringLiteral("AWAITING_USER_SIGNATURE") && snapshot.state != QStringLiteral("AUTHORIZED")))) ||
            (snapshot.artifact != QStringLiteral("none") && snapshot.artifact != QStringLiteral("final_transaction"))) {
            error = QStringLiteral("publication requires an accepted payment commitment and exact terms");
            return false;
        }
    }
    return true;
}

SendController::FailureDecision SendController::failure(const RpcError& error, bool persisted, bool known_unsigned)
{
    FailureDecision decision;
    if (!error.failed) return decision;
    decision.invalidate_review = true;
    decision.discard_uncreated_request = !persisted && error.data.find_value("session_absent").isTrue() &&
        PaymasterQt::Disposition(error) == QStringLiteral("retry_before_execution");
    const QString code = PaymasterQt::StableCode(error);
    const QString disposition = PaymasterQt::Disposition(error);
    const bool transport_failed = disposition == QLatin1String("reconcile") &&
        (code == QLatin1String("PAYMASTER_DIRECT_CONNECTION_FAILED") ||
         code == QLatin1String("PAYMASTER_PROXY_OR_ENDPOINT_UNREACHABLE"));
    // This permits seeking safe closure, not executing it from the failed
    // reply: a fresh authoritative snapshot must still allow abandon_unsigned.
    decision.allow_unsigned_cancel = known_unsigned &&
        (disposition == QLatin1String("user_decision") || transport_failed);
    return decision;
}

bool SendController::activeSendExpired() const
{
    if (!m_state.activeSendStarted.isValid()) return false;
    const qint64 elapsed = m_state.activeSendStarted.elapsed();
    const qint64 current_pause = m_state.historyPausedAt < 0 ? 0 : elapsed - m_state.historyPausedAt;
    return DigiDollar::Paymaster::IsClientActiveSendExpired(std::chrono::milliseconds{elapsed - m_state.historyPausedMs - current_pause});
}

bool SendController::canContinue(bool wallet_available) const
{
    if (!wallet_available || !m_state.activeSendParams.isArray() ||
        m_state.activeSendParams.size() != 7 || !m_state.sessionPersisted ||
        !m_state.activeSendStarted.isValid() || m_state.recoveryActive) return false;
    const UniValue& options = m_state.activeSendParams[6];
    const UniValue& request_id = options.find_value("request_id");
    if (!request_id.isStr() || request_id.get_str() != m_state.requestId.toStdString()) return false;
    const UniValue& commitment = options.find_value("authorization_commitment");
    if (commitment.isNull() && options.find_value("prepare_only").isTrue()) {
        return m_state.authorizationCommitment.isEmpty() &&
               (m_state.artifact.isEmpty() || m_state.artifact == QStringLiteral("none")) &&
               (m_state.sessionState == QStringLiteral("CREATED") ||
                m_state.sessionState == QStringLiteral("INPUTS_RESERVED") ||
                m_state.sessionState == QStringLiteral("AWAITING_USER_SIGNATURE"));
    }
    if (!commitment.isStr() || m_state.authorizationCommitment.isEmpty() ||
        commitment.get_str() != m_state.authorizationCommitment.toStdString()) return false;
    // Only the active, explicitly approved request may collect a late provider
    // signature. Core must still report that exact approval as pending.
    if (IsProviderFirst(options)) {
        return allows(QStringLiteral("resume_provider_signature")) && m_state.artifact == QStringLiteral("none") &&
               m_state.publicationCommitment == m_state.authorizationCommitment;
    }
    return m_state.artifact == QStringLiteral("user_psbt") &&
           (m_state.sessionState == QStringLiteral("AUTHORIZED") ||
            m_state.sessionState == QStringLiteral("PENDING_PROVIDER"));
}

bool SendController::applySnapshot(const PaymasterSessionSnapshot& snapshot, QString* decode_error)
{
    if (!m_state.requestId.isEmpty() && !snapshot.request_id.isEmpty() &&
        snapshot.request_id != m_state.requestId) {
        observationFailed();
        if (decode_error) {
            *decode_error = QCoreApplication::translate("DigiDollarSendWidget", "response belongs to a different request");
        }
        return false;
    }
    if (!m_state.sessionId.isEmpty() && !snapshot.session_id.isEmpty() &&
        snapshot.session_id != m_state.sessionId) {
        observationFailed();
        if (decode_error) {
            *decode_error = QCoreApplication::translate("DigiDollarSendWidget", "response belongs to a different session");
        }
        return false;
    }
    if (!m_state.address.isEmpty() && !snapshot.recipient.isEmpty() &&
        snapshot.recipient != m_state.address) {
        observationFailed();
        if (decode_error) {
            *decode_error = QCoreApplication::translate("DigiDollarSendWidget", "response recipient does not match the active transfer");
        }
        return false;
    }

    // A new authoritative observation supersedes earlier completion or absence
    // evidence, including a reorg and a late persisted mutation result.
    invalidateClosure();
    m_state.observationAvailable = true;
    const QString previous_state = m_state.sessionState;
    if (previous_state != snapshot.state) m_state.terminalNoticeShown = false;
    if (!snapshot.request_id.isEmpty()) m_state.requestId = snapshot.request_id;
    if (!snapshot.session_id.isEmpty()) {
        m_state.sessionId = snapshot.session_id;
        m_state.sessionPersisted = true;
    }
    if (!snapshot.restored_options.empty()) m_state.restoredOptions = snapshot.restored_options;
    m_state.sessionState = snapshot.state;
    m_state.unsignedClosed = snapshot.unsigned_closed;
    m_state.offerReadyForReview = snapshot.offer_ready_for_review;
    m_state.pendingPhase = snapshot.pending_phase;
    m_state.broadcastState = snapshot.broadcast_state;
    m_state.confirmationState = snapshot.confirmation_state;
    m_state.transactionId = snapshot.transaction_id;
    m_state.recoveryTransactionId = snapshot.recovery_transaction_id;
    m_state.providerId = snapshot.provider_id;
    m_state.recoveryInputs = snapshot.recovery_inputs;
    m_state.resultStatus = snapshot.result_status;
    m_state.resultSequence = snapshot.result_sequence;
    m_state.recoveryExpiresAt = snapshot.recovery_expires_at;
    m_state.recoverySigned = snapshot.recovery_signed;
    m_state.recoverySuggestedAt = snapshot.recovery_suggested_at;
    // Replace optional state atomically. Missing fields explicitly clear stale
    // values; a new session can never inherit an old attempt or artifact.
    m_state.artifact = snapshot.artifact;
    m_state.attemptState = snapshot.attempt_state;
    m_state.allowedActions = snapshot.allowed_actions;
    m_state.allowedActionsKnown = snapshot.allowed_actions_known;
    m_state.providerApprovalAccepted = snapshot.provider_approval_accepted;
    m_state.publicationCommitment = snapshot.publication_commitment;
    m_state.restoredSendParams = snapshot.resume_params;
    m_state.merchantVoucherRequired = snapshot.merchant_voucher_required;
    const auto& original = m_state.sendTemplate.isArray() ? m_state.sendTemplate : m_state.restoredSendParams;
    if (!original.isArray() || original.size() != 7 || !IsProviderFirst(original[6])) {
        m_state.allowedActions.removeAll(QStringLiteral("resume_provider_signature"));
    }
    if (!m_state.sendTemplate.isArray() && !m_state.restoredSendParams.isArray()) {
        // Legacy or unreadable replay metadata does not invalidate payment or
        // recovery observations. It only prohibits guessed new preparation.
        m_state.allowedActions.removeAll(QStringLiteral("resume"));
        m_state.allowedActions.removeAll(QStringLiteral("fallback"));
    }
    if (snapshot.state != QStringLiteral("MEMPOOL") &&
        snapshot.state != QStringLiteral("CONFIRMED") &&
        snapshot.state != QStringLiteral("CANCELED_SAFE") &&
        snapshot.state != QStringLiteral("FAILED") &&
        snapshot.state != QStringLiteral("CONFLICTED")) {
        m_state.terminalNoticeShown = false;
    }
    if (snapshot.authoritative || !snapshot.recipient.isEmpty()) {
        m_state.address = snapshot.recipient;
    }
    if (snapshot.authoritative || !snapshot.privacy_profile.isEmpty()) {
        m_state.sessionPrivacy = snapshot.privacy_profile;
    }
    if (snapshot.requested_amount_cents > 0) {
        m_state.amountCents = snapshot.requested_amount_cents;
        m_state.amount = snapshot.requested_amount_cents / 100.0;
    } else if (snapshot.has_costs) {
        m_state.amountCents = snapshot.payment_cents;
        m_state.amount = snapshot.payment_cents / 100.0;
    } else if (snapshot.authoritative) {
        // Do not let a sparse restart snapshot inherit an amount from a
        // previously displayed session.
        m_state.amountCents = 0;
        m_state.amount = 0.0;
    }

    return true;
}

void SendController::observationFailed()
{
    invalidateClosure();
    m_state.observationAvailable = false;
    m_state.allowedActions.clear();
    m_state.allowedActionsKnown = false;
    m_state.providerApprovalAccepted = false;
    m_state.publicationCommitment.clear();
    m_state.offerReadyForReview = false;
    clearReview();
    clearRecoveryReview();
    m_state.recoveryActive = false;
    stop();
}

void SendController::stop()
{
    clearContinuations();
    m_state.pollIntervalMs = 1500;
    m_poll_scheduled = false;
}

void SendController::historyWaiting(bool waiting)
{
    const bool unsigned_preparation = m_state.authorizationCommitment.isEmpty() &&
        (m_state.artifact.isEmpty() || m_state.artifact == QLatin1String("none"));
    if (waiting && unsigned_preparation && m_state.activeSendStarted.isValid() && m_state.historyPausedAt < 0) {
        m_state.historyPausedAt = m_state.activeSendStarted.elapsed();
    } else if (!waiting && m_state.historyPausedAt >= 0) {
        if (m_state.activeSendStarted.isValid()) {
            m_state.historyPausedMs += m_state.activeSendStarted.elapsed() - m_state.historyPausedAt;
        }
        m_state.historyPausedAt = -1;
    }
}

void SendController::walletChanged()
{
    ++m_state.walletGeneration;
    resetSession();
    m_state.historyPausedAt = -1;
    m_state.historyPausedMs = 0;
}

void SendController::walletDeselected()
{
    // A wallet switch ends the interactive approval. Keep the request and its
    // durable identity so returning to this wallet can observe the outcome.
    ++m_state.walletGeneration;
    ++m_state.sendGeneration;
    m_state.preparationCancelRequested = false;
    observationFailed();
}

void SendController::resetSession()
{
    invalidateClosure();
    stop();
    ++m_state.sendGeneration;
    m_state.preparationCancelRequested = false;
    m_state.sendTemplate = UniValue{};
    m_state.restoredSendParams = UniValue{};
    m_state.merchantVoucherRequired = false;
    m_state.providerApprovalAccepted = false;
    m_state.publicationCommitment.clear();
    m_state.requestId.clear();
    m_state.sessionId.clear();
    m_state.sessionState.clear();
    m_state.unsignedClosed = false;
    m_state.offerReadyForReview = false;
    m_state.attemptState.clear();
    m_state.artifact.clear();
    m_state.pendingPhase.clear();
    m_state.broadcastState.clear();
    m_state.confirmationState.clear();
    m_state.transactionId.clear();
    m_state.recoveryTransactionId.clear();
    m_state.providerId.clear();
    m_state.recoveryInputs = UniValue{UniValue::VARR};
    m_state.resultStatus.clear();
    m_state.resultSequence = -1;
    m_state.recoveryExpiresAt = -1;
    m_state.recoverySigned = false;
    m_state.recoverySuggestedAt = -1;
    m_state.terminalNoticeShown = false;
    m_state.allowedActions.clear();
    m_state.allowedActionsKnown = false;
    m_state.observationAvailable = false;
    m_state.sessionPersisted = false;
    m_state.address.clear();
    m_state.authorizationCommitment.clear();
    m_state.sessionPrivacy.clear();
    m_state.recoveryAuthorizationCommitment.clear();
    m_state.amount = 0.0;
    m_state.amountCents = 0;
    m_state.recoveryMaximumServiceFeeCents = 0;
    m_state.recoveryActive = false;
    m_state.confirmationGuard.Reset();
    m_state.recoveryConfirmationGuard.Reset();
    m_state.restoredOptions = UniValue{UniValue::VOBJ};
}

SendController::FailureDecision SendController::failedReply(const RpcError& error)
{
    const bool unsigned_preparation = canCancelPreparation() ||
        (m_state.artifact == QLatin1String("none") && allows(QStringLiteral("abandon_unsigned")));
    const auto decision = failure(error, m_state.sessionPersisted, unsigned_preparation);
    if (error.failed && m_state.merchantVoucherRequired) m_state.sendTemplate = UniValue{};
    if (error.failed) observationFailed();
    if (decision.invalidate_review) {
        clearReview();
    }
    if (decision.discard_uncreated_request) {
        m_state.requestId.clear();
        m_state.sessionId.clear();
        m_state.sessionState.clear();
        m_state.unsignedClosed = false;
        m_state.offerReadyForReview = false;
        m_state.attemptState.clear();
        m_state.artifact.clear();
        m_state.pendingPhase.clear();
        m_state.broadcastState.clear();
        m_state.confirmationState.clear();
        m_state.transactionId.clear();
        m_state.recoveryTransactionId.clear();
        m_state.resultStatus.clear();
        m_state.resultSequence = -1;
        m_state.recoveryExpiresAt = -1;
        m_state.recoverySigned = false;
        m_state.recoverySuggestedAt = -1;
        m_state.terminalNoticeShown = false;
        m_state.sessionPersisted = false;
        clearReview();
    }
    return decision;
}


bool SendController::canCancelPreparation() const
{
    if (m_state.preparationCancelRequested ||
        m_state.requestId.isEmpty() || m_state.recoveryActive ||
        !m_state.authorizationCommitment.isEmpty() ||
        (!m_state.artifact.isEmpty() && m_state.artifact != QLatin1String("none")) ||
        IsTerminalPaymasterState(m_state.sessionState) ||
        !m_state.activeSendParams.isArray() || m_state.activeSendParams.size() != 7) return false;
    const UniValue& options = m_state.activeSendParams[6];
    return options.find_value("prepare_only").isTrue() &&
        options.find_value("authorization_commitment").isNull() &&
        options.find_value("fee_mode").isStr() && options.find_value("fee_mode").get_str() == "paymaster" &&
        options.find_value("request_id").isStr() && options.find_value("request_id").get_str() == m_state.requestId.toStdString();
}

} // namespace PaymasterQt
