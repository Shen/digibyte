// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef DIGIBYTE_QT_PAYMASTERSENDWIDGET_H
#define DIGIBYTE_QT_PAYMASTERSENDWIDGET_H

#include <qt/digidollarstatus.h>
#include <qt/paymastersendcontroller.h>
#include <qt/walletmodel.h>

#include <univalue.h>

#include <QElapsedTimer>
#include <QWidget>
#include <QStringList>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class DigiDollarSendWidget;

QT_BEGIN_NAMESPACE
class QCheckBox;
class QButtonGroup;
class QComboBox;
class QFrame;
class QGridLayout;
class QLabel;
class QPushButton;
class QHideEvent;
class QShowEvent;
class QRadioButton;
class QProgressBar;
class QResizeEvent;
class QSpinBox;
class QTableWidget;
class QTimer;
class QVBoxLayout;
QT_END_NAMESPACE

/** Owns fee selection and the Paymaster client presentation state. Core remains
 * authoritative for authorization, reservations and durable payment sessions.
 * The parent owns editable payment fields; this component reads snapshots and
 * uses its presentation hooks without retaining a second editable form.
 */
class PaymasterSendWidget final : public QWidget
{
    Q_OBJECT
public:
    explicit PaymasterSendWidget(DigiDollarSendWidget& form);
    void amountChanged(bool setting_sweep);
    /** Start a new compose sweep only with automatic input selection. */
    bool beginSweep();
    /** Reconcile a committed manual selection with the current compose intent. */
    void selectedInputsChanged();
    void setPrivacy(bool privacy);
    bool isBusy() const { return m_send.view().busy; }
    bool canOpenInvoice() const { return !isBusy() && m_send.view().requestId.isEmpty() && !usesRecoveryReturnInputs(); }
    bool hasInvoiceLink() const { return !m_invoiceLink.isEmpty(); }
    QString relayProfileProblem(bool opening_voucher_invoice = false) const;
    void setInvoiceLink(const QString& uri);
    bool isReady() const { return m_clientSafetyStatusKnown && m_clientSafetyConfigured && m_sessionDiscoveryReady && !historyBlocksPreparation(); }
    bool historyBlocksPreparation() const;
    bool sessionDiscoveryReady() const { return m_sessionDiscoveryReady; }
    bool safetyStatusKnown() const { return m_clientSafetyStatusKnown; }
    bool hasCurrentPaymasterOffer() const;
    bool hasOwnDgbForFees() const;
    bool preparesPaymasterPayment() const;
    bool hasFeeFundingCandidate() const;
    QString paymentAmountProblem() const;
    QString feeFundingProblem() const;
    bool subtractFee() const;
    static bool DescribeBackendError(const QString& reasonFailed, QString& title, QString& message);
    bool paymasterModeSelected() const;
    bool paymasterOnlySelected() const;
    void invalidatePaymasterOfferPreview(bool preserve_choice = false);
    void updateFeeDisplay();
    bool showConfirmationDialog(const QString& address, double amount);
    void setWalletModel(WalletModel* model);
    void send(const QString& address, CAmount amount_cents);
    void resetEntry();
    bool usesRecoveryReturnInputs() const { return !m_replacementInputs.empty(); }
    /** Test hook for exercising the non-mutating Paymaster focus-state presentation. */
    void setPaymasterSessionForTesting(const QString& state, const QString& artifact,
                                       bool persisted, const QString& address, double amount,
                                       const QString& attempt_state = QString{},
                                       const QString& pending_phase = QString{},
                                       const QStringList& allowed_actions = {},
                                       bool allowed_actions_known = false);
    /**
     * Install a deterministic wallet RPC transport for Paymaster widget tests.
     *
     * Production leaves this unset and continues through WalletModel's
     * asynchronous worker. The synchronous test transport makes each client
     * state transition observable without a live Paymaster network.
     */
    using PaymasterRpcExecutorForTesting =
        std::function<UniValue(const std::string&, const UniValue&)>;
    void setPaymasterRpcExecutorForTesting(PaymasterRpcExecutorForTesting executor);
    /** Delayed transport hook for lifecycle and callback-ordering tests. */
    using PaymasterAsyncRpcExecutorForTesting = std::function<void(
        const std::string&, const UniValue&, WalletModel::RpcCallback)>;
    void setPaymasterAsyncRpcExecutorForTesting(
        PaymasterAsyncRpcExecutorForTesting executor);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    friend class PaymasterWidgetTests;
    void updateHistoryWaitState();
    bool hasMatchingPaymasterOffer() const;
    void updateFeeChoiceLayout();
    void setupFeeSection();
    Q_SLOT void onFeeModeChanged();
    QString friendlyPaymasterSessionStatus() const;
    void updatePaymasterFocusMode();
    void onPaymasterPrimaryAction();
    void publishPaymasterSession();
    bool matchesProviderFirstReplacement(const QString& address, CAmount amount) const;
    Q_SLOT void showPaymasterExplanation();
    Q_SLOT void configureClientSafetyPolicy();
    Q_SLOT void refreshClientSafetyStatus();
    void updateClientSafetyDisplay();
    void reportPaymasterOperationNotStarted(
        const QString& reason);
    void discoverPersistedPaymasterSessions(bool user_requested = false);
    void requestPersistedPaymasterSessionPage(bool user_requested, std::string cursor,
        std::shared_ptr<UniValue> collected, uint64_t wallet_generation);
    Q_SLOT void loadSelectedPersistedPaymasterSession();
    void activatePersistedPaymasterSession(
        const QString& request_id);
    enum class OfferCheckState { NOT_CHECKED, CHECKING, FOUND, EMPTY, UNAVAILABLE, STALE, FAILED, NEEDS_AMOUNT, NEEDS_BALANCE };
    QString offerFundingProblem(qint64 total_cents) const;
    qint64 effectiveServiceFeeCap() const;
    void updateOfferEligibility();
    bool hasBalanceForOfferSearch() const;
    void updateOfferSearchBalance();
    void setOfferCheckStatus(OfferCheckState state, const QString& text);
    void updateOfferCheckControls();
    void clearOfferCards();
    void renderOfferCards();
    void renderExcludedOfferCards();
    void updateOfferCountdowns();
    void selectOfferCard(int index, bool manual);
    void updateOfferCheckIcon();
    void renderOfferSpinner();
    Q_SLOT void pollPaymasterOffers();
    void requestPaymasterOffers(bool background);
    Q_SLOT void expirePaymasterOfferPreview();
    Q_SLOT void refreshPaymasterOffers();
    QString requestInvoiceVoucher(const QString& uri, const QString& address, CAmount amount_cents);
    UniValue buildPaymasterSendParams(const QString& address, CAmount amount_cents,
                                      const QString& invoice_uri = {}, const QString& voucher = {}) const;
    /** Fee ceiling bound to the active order template; never the editable
     * compose field. Empty when no matching order template exists. */
    std::optional<qint64> orderFeeCap() const;
    void executePaymasterRpcAsync(
        std::string command, UniValue params, WalletModel::RpcCallback callback, bool needs_unlock = false);
    void executePaymasterRpcAsyncDetailed(
        std::string command, UniValue params, WalletModel::DetailedRpcCallback callback, bool needs_unlock = false);
    void executePaymasterTransfer(
        const QString& address, CAmount amount_cents, bool allow_unlock, bool retry_transport = false,
        const QString& provider_commitment = {});
    void handlePaymasterResult(const UniValue& result, const QString& error,
                               const QString& address, CAmount amount_cents);
    void handlePaymasterResult(const UniValue& result, const WalletModel::RpcError& error,
                               const QString& address, CAmount amount_cents);
    void handlePaymasterFailure(const WalletModel::RpcError& failure);
    bool applyPaymasterReplySnapshot(const UniValue& result);
    void applyPreparedPaymasterReply(
        const UniValue& result, const QString& address, CAmount amount_cents);
    bool updatePaymasterSessionView(
        const UniValue& result, QString* decode_error = nullptr);
    bool handleAuthoritativePaymasterCompletion(
        const UniValue& result);
    PaymasterConfirmationSelection paymasterConfirmationSelection(
        const UniValue& result, const QString& address) const;
    enum class OfferReviewResult { ACCEPTED, CANCELED, EXPIRED, BLOCKED };
    OfferReviewResult confirmPaymasterSelectionBeforeSigning(
        const UniValue& result, const QString& address);
    bool canContinueActivePaymasterSend() const;
    Q_SLOT void pollPaymasterSession();
    Q_SLOT void refreshPaymasterSessionState();
    void stopPaymasterPolling();
    void observePaymasterOutcome();
    void schedulePaymasterPoll(bool state_changed);
    void queuePaymasterSessionObservation(bool include_active = false);
    void schedulePaymasterSessionObservation();
    void observePaymasterSession(const QString& required_action,
                                std::function<void(bool)> continuation);
    void refreshPaymasterSessionForAction(
        const QString& required_action, std::function<void()> continuation);
    void clearCompletedPaymasterSession();
    Q_SLOT void retryPaymasterSession();
    void reviewPaymasterFeeReplacement();
    void requestPaymasterFeeReplacement(const std::string& action, UniValue options,
        std::function<void(UniValue)> completed);
    void approvePaymasterFeeReplacement(const UniValue& preview);
    void importPaymasterFeeReplacementResponse(const UniValue& approval);
    void publishPaymasterFeeReplacement(const std::string& txid);
    void continuePaymasterRetry();
    /** A modal warning can destroy/rebind this view. Recheck before continuing. */
    bool showPaymasterWarning(const QString& title, const QString& message);
    Q_SLOT void fallbackPaymasterSession();
    Q_SLOT void recoverPaymasterSessionToSelf();
    Q_SLOT void abandonUnsignedPaymasterSession();
    bool canCancelPaymasterPreparation() const;
    void requestPaymasterPreparationCancellation();
    void finishPaymasterPreparationCancellation();
    void cancelUnsignedPaymasterSession(bool confirm);
    void clearUnsignedPaymasterSession(const QString& previous_attempt_reason = {});
    /** Clear presentation only after Core confirms absence or unsigned closure. */
    void clearClosedPaymasterSession();
    void closeUnusablePaymasterOffer(const QString& reason, bool allow_cancel = true);
    void setPaymasterNotice(const QString& text, DigiDollarStatus::Kind kind = DigiDollarStatus::Kind::ACTION,
                            bool clear_on_observation = false);
    void executeAlternativePaymasterRecovery(bool allow_unlock, bool retry_transport = false);
    PaymasterRecoveryConfirmationSelection paymasterRecoveryConfirmationSelection(
        const UniValue& recovery) const;
    bool confirmPaymasterRecoveryBeforeSigning(
        const PaymasterRecoveryConfirmationSelection& selection);
    void blockAlternativePaymasterRecovery(
        const QString& reason, const QString& detail);
    void handleAlternativePaymasterRecoveryResult(
        const UniValue& result, const PaymasterQt::RpcError& error);
    Q_SLOT void cancelPaymasterQuote();
    QString formatCents(qint64 cents) const;
    QString friendlyFundingModel(const QString& model) const;
    void applyPaymasterPrivacy();

private:
    QString feeMode() const;
    bool providerFirstSelected() const;
    void connectSignals();
    void walletViewSelectionChanged(bool selected);
    void setPaymasterBusy(bool busy);
    PaymasterQt::SendController m_send;
    DigiDollarSendWidget& m_form;
    WalletModel* m_walletModel{nullptr};
    QString m_invoiceLink;
    QString m_invoiceVoucher;
    QMetaObject::Connection m_historyConnection;
    std::vector<QMetaObject::Connection> m_sessionObservationConnections;
    uint64_t m_sessionObservationRevision{0};
    bool m_sessionObservationPending{false};
    bool m_sessionObservationScheduled{false};
    bool m_closeSessionAfterObservation{false};
    QLabel* m_historyStatus{nullptr};
    QTimer* m_historyStatusTimer{nullptr};
    QElapsedTimer m_historyWaitStarted;
    bool m_historyDeferredRefresh{false};
    bool m_privacy{false};
    // Fee section
    QLabel* m_paymasterNotice{nullptr};
    bool m_paymasterNoticeClearOnObservation{false};
    bool m_paymasterRecheckRequired{false};
    QFrame* m_feeFrame{nullptr};
    QGridLayout* m_feeLayout{nullptr};
    QLabel* m_feeHeading{nullptr};
    QFrame* m_feeChoicesFrame{nullptr};
    QGridLayout* m_feeChoicesLayout{nullptr};
    QFrame* m_dgbFeeCard{nullptr};
    QFrame* m_autoFeeCard{nullptr};
    QFrame* m_paymasterFeeCard{nullptr};
    QLabel* m_feeLabel{nullptr};
    QLabel* m_feeValue{nullptr};
    QLabel* m_totalLabel{nullptr};
    QLabel* m_totalValue{nullptr};
    QLabel* m_feeIntroduction{nullptr};
    QRadioButton* m_dgbFeeRadio{nullptr};
    QRadioButton* m_autoFeeRadio{nullptr};
    QRadioButton* m_paymasterFeeRadio{nullptr};
    QLabel* m_feeModeExplanation{nullptr};
    QLabel* m_feeSummary{nullptr};
    QCheckBox* m_subtractPaymasterFeeCheck{nullptr};
    QPushButton* m_paymasterExplanationButton{nullptr};
    QPushButton* m_advancedPaymasterButton{nullptr};
    QComboBox* m_feeModeCombo{nullptr};
    QFrame* m_advancedPaymasterFrame{nullptr};
    QCheckBox* m_providerFirstCheck{nullptr};
    QComboBox* m_privacyCombo{nullptr};
    QComboBox* m_selectionCombo{nullptr};
    QSpinBox* m_feeCapSpin{nullptr};
    QLabel* m_feeCapPercent{nullptr};
    QSpinBox* m_maxAttemptsSpin{nullptr};
    QPushButton* m_refreshOffersButton{nullptr};
    QLabel* m_offersStatus{nullptr};
    QLabel* m_offersUpdated{nullptr};
    QLabel* m_offerCheckHelp{nullptr};
    QTableWidget* m_offersTable{nullptr};
    QFrame* m_offerCardsFrame{nullptr};
    QVBoxLayout* m_offerCardsLayout{nullptr};
    QButtonGroup* m_offerSelectionGroup{nullptr};
    UniValue m_offerPreview{UniValue::VARR};
    UniValue m_advertisedOffers{UniValue::VARR};
    qint64 m_offerBalanceCents{-1};
    UniValue m_replacementInputs{UniValue::VARR};
    struct ProviderFirstReplacementDraft {
        QString session_id;
        QString provider_id;
        QString recipient;
        CAmount amount;
        QString privacy;
    };
    std::optional<ProviderFirstReplacementDraft> m_providerFirstReplacement;
    QString m_replacedProvider;
    QString m_selectedOfferProvider;
    QString m_selectedOfferId;
    bool m_offerManuallySelected{false};
    QFrame* m_persistedPaymasterSessionsFrame{nullptr};
    QLabel* m_persistedSessionsStatus{nullptr};
    QLabel* m_sessionDiscoveryError{nullptr};
    QProgressBar* m_sessionDiscoveryProgress{nullptr};
    bool m_sessionDiscoveryReady{false};
    bool m_sessionDiscoveryPending{false};
    bool m_sessionChooserActive{false};
    // Wallet-local lookup keys only. Never retain a private voucher or a live approval here.
    QStringList m_unverifiedRequestIds;
    QComboBox* m_persistedPaymasterSessions{nullptr};
    QPushButton* m_loadPersistedPaymasterSessionButton{nullptr};
    QFrame* m_clientSafetyFrame{nullptr};
    QLabel* m_clientSafetyStatus{nullptr};
    QLabel* m_clientSafetyDetails{nullptr};
    QPushButton* m_configureClientSafetyButton{nullptr};
    QFrame* m_paymasterSessionFrame{nullptr};
    QLabel* m_paymasterStateValue{nullptr};
    QLabel* m_paymasterTransferValue{nullptr};
    QLabel* m_paymasterIdentityValue{nullptr};
    QLabel* m_paymasterCostValue{nullptr};
    QLabel* m_paymasterExpiryValue{nullptr};
    QPushButton* m_retrySessionButton{nullptr};
    QPushButton* m_increaseFeeSessionButton{nullptr};
    QPushButton* m_fallbackSessionButton{nullptr};
    QPushButton* m_recoverSessionButton{nullptr};
    QPushButton* m_abandonSessionButton{nullptr};
    QPushButton* m_leaveObservationButton{nullptr};
    QPushButton* m_cancelQuoteButton{nullptr};
    QLabel* m_paymasterNextStepValue{nullptr};
    QPushButton* m_paymasterPrimaryButton{nullptr};
    QPushButton* m_cancelPreparationButton{nullptr};
    QPushButton* m_paymasterMoreButton{nullptr};
    QPushButton* m_paymasterTechnicalButton{nullptr};
    QFrame* m_paymasterSecondaryActions{nullptr};
    QFrame* m_paymasterTechnicalDetails{nullptr};

    qint64 m_paymasterPreviewRecipientCents{-1};
    qint64 m_paymasterPreviewServiceFeeCents{-1};
    qint64 m_paymasterPreviewTotalCents{-1};
    uint64_t m_paymasterOfferPreviewGeneration{0};
    uint64_t m_clientSafetyRefreshGeneration{0};
    enum class ComposeInputIntent { AMOUNT, ALL_SPENDABLE };
    bool setComposeInputIntent(ComposeInputIntent intent);
    bool sendsAllSpendableDD() const { return m_composeInputIntent == ComposeInputIntent::ALL_SPENDABLE; }
    ComposeInputIntent m_composeInputIntent{ComposeInputIntent::AMOUNT};
    enum class PaymasterPrimaryAction {
        PUBLISH,
        RESUME_PROVIDER_SIGNATURE,
        REFRESH,
        RESUME,
        REVIEW_OFFER,
        FALLBACK,
        ABANDON,
        RECOVER,
        NEW_TRANSFER,
    };
    PaymasterPrimaryAction m_paymasterPrimaryAction{PaymasterPrimaryAction::REFRESH};
    bool m_clientSafetyStatusKnown{false};
    bool m_clientSafetyConfigured{false};
    qint64 m_clientSafetyMaximumPerTransaction{100};
    qint64 m_clientSafetyMaximumPerDay{1000};
    qint64 m_clientSafetyMaximumBps{-1};
    qint64 m_clientSafetyActiveReservations{0};
    qint64 m_clientSafetyReservedCents{0};
    qint64 m_clientSafetySpentTodayCents{0};
    qint64 m_clientSafetyAvailableTodayCents{0};
    QString m_clientSafetyError;
    QTimer* m_paymasterPollTimer;
    static constexpr int MAX_PAYMASTER_POLL_INTERVAL_MS{15000};
    PaymasterRpcExecutorForTesting m_paymasterRpcExecutorForTesting;
    PaymasterAsyncRpcExecutorForTesting m_paymasterAsyncRpcExecutorForTesting;
    // Only the request explicitly started in this wallet view may advance on
    // the timer. Restored sessions have no continuation or signing authority.
    QFrame* m_offerCheckFrame{nullptr};
    QLabel* m_offerStateIcon{nullptr};
    QTimer* m_offerIconTimer{nullptr};
    int m_offerIconFrame{0};
    QTimer* m_offerExpiryTimer{nullptr};
    QTimer* m_offerCountdownTimer{nullptr};
    QElapsedTimer m_offerPreviewClock;
    OfferCheckState m_offerCheckState{OfferCheckState::NOT_CHECKED};
    QString m_paymasterTransportState;

};

#endif // DIGIBYTE_QT_PAYMASTERSENDWIDGET_H
