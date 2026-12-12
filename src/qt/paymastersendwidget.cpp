// Copyright (c) 2025 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/paymastersendwidget.h>
#include <qt/paymastersendcontroller.h>
#include <qt/paymasteramount.h>
#include <qt/paymasterinvoice.h>
#include <qt/digidollarsendwidget.h>
#include <qt/digidollarstatus.h>
#include <qt/digibyteunits.h>

#include <qt/walletmodel.h>
#include <qt/transactiontablemodel.h>
#include <qt/paymasterwallet.h>
#include <qt/guiutil.h>
#include <qt/guiconstants.h>
#include <chainparams.h>
#include <consensus/amount.h>
#include <logging.h>
#include <pubkey.h>
#include <uint256.h>
#include <paymaster/client.h>
#include <paymaster/directory.h>
#include <paymaster/reservation.h>
#include <paymaster/types.h>
#include <univalue.h>
#include <util/chaintype.h>
#include <util/strencodings.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>

#include <QLabel>
#include <QInputDialog>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QLocale>
#include <QMouseEvent>
#include <QPushButton>
#include <QProgressBar>
#include <QPainter>
#include <QPixmap>
#include <QShowEvent>
#include <QHideEvent>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QFrame>
#include <QFont>
#include <QMessageBox>
#include <QSizePolicy>
#include <QPointer>
#include <QAbstractItemView>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QRadioButton>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QSpinBox>
#include <QScrollArea>
#include <QTableWidget>
#include <QUuid>
#include <QWheelEvent>

using namespace std::chrono_literals;

using PaymasterQt::ReadInt64;
using PaymasterQt::IsKnownSessionState;
using PaymasterQt::IsTerminalPaymasterState;
using PaymasterQt::PaymasterSessionSnapshot;

namespace {
QString ProviderFirstPrivacyWarning()
{
    return DigiDollarSendWidget::tr(
        "When the Paymaster signs first, this wallet must publish the payment and cannot guarantee Tor-only relay. "
        "Keep High privacy and use a payment where your wallet signs first, or explicitly select Standard privacy "
        "before using a voucher invoice or asking the Paymaster to sign first.");
}

void ClearOfferWidgets(QLayout* layout)
{
    while (auto* item = layout->takeAt(0)) {
        delete item->widget();
        delete item;
    }
}

class NoWheelSpinBox final : public QSpinBox
{
public:
    explicit NoWheelSpinBox(QWidget* parent) : QSpinBox(parent) { setLocale(QLocale::c()); }

protected:
    void wheelEvent(QWheelEvent* event) override { event->ignore(); }
};

class NoWheelComboBox final : public QComboBox
{
public:
    explicit NoWheelComboBox(QWidget* parent) : QComboBox(parent) {}

protected:
    void wheelEvent(QWheelEvent* event) override { event->ignore(); }
};

class FeeFundingCard final : public QFrame
{
public:
    explicit FeeFundingCard(QWidget* parent) : QFrame(parent) {}

    void setChoiceButton(QRadioButton* button) { m_button = button; }

protected:
    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && m_button && isEnabled()) {
            m_button->setChecked(true);
        }
        QFrame::mouseReleaseEvent(event);
    }

private:
    QRadioButton* m_button{nullptr};
};

QLabel* OfferCountdownLabel(QWidget* parent, qint64 expires_at)
{
    auto* label = new QLabel(parent);
    label->setObjectName("paymasterOfferCountdown");
    label->setProperty("offerCardText", true);
    label->setProperty("expiresAt", expires_at);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setToolTip(DigiDollarSendWidget::tr(
        "The offer may become unavailable before this countdown ends. Availability is checked when you prepare the payment."));
    return label;
}

bool IsClientSafetyPolicyError(const QString& error)
{
    return error == QLatin1String("PAYMASTER_CLIENT_SAFETY_POLICY_REQUIRED") ||
        error == QLatin1String("PAYMASTER_INVALID_CLIENT_SAFETY_POLICY") ||
        error == QLatin1String("PAYMASTER_INVALID_CLIENT_SAFETY_STATE");
}

QString ClientSafetyPolicyErrorMessage(const QString& error)
{
    if (error == QLatin1String("PAYMASTER_CLIENT_SAFETY_POLICY_REQUIRED")) {
        return DigiDollarSendWidget::tr(
            "Set and save this wallet's service-fee limits before checking Paymaster offers. No payment was created.");
    }
    if (IsClientSafetyPolicyError(error)) {
        return DigiDollarSendWidget::tr(
            "The saved Paymaster service-fee protection could not be read. Payments remain blocked and existing reservations remain protected. "
            "Use an up-to-date application, then review the wallet's service-fee limits. If the problem persists, preserve the wallet backup and debug log for diagnosis.");
    }
    return error;
}

bool DecodeClientSafetyPolicy(const UniValue& policy,
                              qint64& maximum_per_transaction,
                              qint64& maximum_per_day, qint64& maximum_bps)
{
    const UniValue& per_transaction =
        policy.find_value("maximum_service_fee_per_transaction_cents");
    const UniValue& per_day =
        policy.find_value("maximum_service_fee_per_day_cents");
    if (!policy.isObject() || !per_transaction.isNum() || !per_day.isNum()) {
        return false;
    }
    try {
        maximum_per_transaction = per_transaction.getInt<qint64>();
        maximum_per_day = per_day.getInt<qint64>();
        const auto& bps = policy.find_value("maximum_service_fee_bps");
        maximum_bps = bps.isNull() ? -1 : bps.getInt<qint64>();
        if (maximum_bps < -1 || maximum_bps > 10000 || (policy.exists("maximum_service_fee_bps") && maximum_bps < 0)) return false;
    } catch (const std::exception&) {
        return false;
    }
    // These are representation checks only. Relationships between the two
    // limits are Core policy and must not be reimplemented in Qt.
    return maximum_per_transaction >= 0 &&
        maximum_per_transaction <=
            DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS &&
        maximum_per_day >= 0 &&
        maximum_per_day <= DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS;
}

bool DecodeClientSafetyStatus(const UniValue& result, bool& configured,
                              qint64& maximum_per_transaction,
                              qint64& maximum_per_day, qint64& maximum_bps,
                              qint64& active_reservations,
                              qint64& reserved_cents,
                              qint64& spent_cents,
                              qint64& available_cents)
{
    const UniValue& configured_value = result.find_value("configured");
    if (!result.isObject() || !configured_value.isBool()) return false;
    configured = configured_value.get_bool();
    if (!configured) return true;

    const UniValue& active = result.find_value("active_reservations");
    const UniValue& reserved =
        result.find_value("reserved_service_fee_cents");
    const UniValue& spent =
        result.find_value("spent_service_fee_last_day_cents");
    const UniValue& available =
        result.find_value("available_service_fee_today_cents");
    if (!DecodeClientSafetyPolicy(
            result.find_value("policy"), maximum_per_transaction,
            maximum_per_day, maximum_bps) ||
        !active.isNum() || !reserved.isNum() || !spent.isNum() ||
        !available.isNum()) {
        return false;
    }
    try {
        active_reservations = active.getInt<qint64>();
        reserved_cents = reserved.getInt<qint64>();
        spent_cents = spent.getInt<qint64>();
        available_cents = available.getInt<qint64>();
    } catch (const std::exception&) {
        return false;
    }
    return active_reservations >= 0 && reserved_cents >= 0 &&
        spent_cents >= 0 && available_cents >= 0;
}

} // namespace


PaymasterSendWidget::PaymasterSendWidget(DigiDollarSendWidget& form)
    : QWidget(&form), m_form(form), m_paymasterPollTimer(new QTimer(this))
{
    setObjectName("paymasterSendWidget");
    setupFeeSection();
    connectSignals();
}

void PaymasterSendWidget::amountChanged(bool setting_sweep)
{
    if (!setting_sweep) setComposeInputIntent(ComposeInputIntent::AMOUNT);
    invalidatePaymasterOfferPreview();
}

bool PaymasterSendWidget::setComposeInputIntent(ComposeInputIntent intent)
{
    if (!m_send.view().requestId.isEmpty()) return false;
    if (intent == ComposeInputIntent::ALL_SPENDABLE &&
        (usesRecoveryReturnInputs() || !m_form.paymentInput().selected_inputs.empty())) return false;
    m_composeInputIntent = intent;
    invalidatePaymasterOfferPreview();
    return true;
}

bool PaymasterSendWidget::beginSweep()
{
    if (hasInvoiceLink()) return false;
    if (!setComposeInputIntent(paymasterModeSelected() ? ComposeInputIntent::ALL_SPENDABLE : ComposeInputIntent::AMOUNT)) return false;
    if (paymasterModeSelected()) m_subtractPaymasterFeeCheck->setChecked(true);
    return true;
}

void PaymasterSendWidget::selectedInputsChanged()
{
    const bool was_sweep = sendsAllSpendableDD();
    if (!setComposeInputIntent(ComposeInputIntent::AMOUNT)) return;
    if (was_sweep) {
        setPaymasterNotice(DigiDollarSendWidget::tr(
            "Wallet emptying was turned off because the DigiDollar input selection changed. "
            "The entered amount and fee deduction are unchanged. Review the selected inputs before sending."));
    }
    updateFeeDisplay();
    m_form.updateSendButton();
}

void PaymasterSendWidget::setPrivacy(bool privacy)
{
    m_privacy = privacy;
    updateFeeDisplay();
    if (m_privacy) {
        m_send.stopRetry();
        m_feeValue->setText(m_form.maskValue(m_feeValue->text()));
        m_totalValue->setText(m_form.maskValue(m_form.formatDDAmount(0)));
        m_feeSummary->setText(m_form.maskValue(m_feeSummary->text()));
    }
    applyPaymasterPrivacy();
    m_form.updateSendButton();
}

void PaymasterSendWidget::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    updateFeeChoiceLayout();
}

void PaymasterSendWidget::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    updateOfferCheckControls();
}

void PaymasterSendWidget::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    if (m_offerIconTimer) m_offerIconTimer->stop();
    if (m_offerCountdownTimer) m_offerCountdownTimer->stop();
}

void PaymasterSendWidget::connectSignals()
{
    connect(m_dgbFeeRadio, &QRadioButton::toggled, this, [this](bool checked) {
        if (!checked) return;
        m_feeModeCombo->setCurrentIndex(m_feeModeCombo->findData(QStringLiteral("dgb")));
    });
    connect(m_autoFeeRadio, &QRadioButton::toggled, this, [this](bool checked) {
        if (!checked) return;
        m_feeModeCombo->setCurrentIndex(m_feeModeCombo->findData(QStringLiteral("auto")));
    });
    connect(m_paymasterFeeRadio, &QRadioButton::toggled, this, [this](bool checked) {
        if (!checked) return;
        m_feeModeCombo->setCurrentIndex(m_feeModeCombo->findData(QStringLiteral("paymaster")));
    });
    connect(m_feeModeCombo, qOverload<int>(&QComboBox::currentIndexChanged),
            this, [this] {
                invalidatePaymasterOfferPreview();
                onFeeModeChanged();
            });
    connect(m_subtractPaymasterFeeCheck, &QCheckBox::toggled, this, [this](bool checked) {
        if (!checked) setComposeInputIntent(ComposeInputIntent::AMOUNT);
        invalidatePaymasterOfferPreview();
        updateFeeDisplay();
    });
    connect(m_providerFirstCheck, &QCheckBox::toggled, this, [this] {
        invalidatePaymasterOfferPreview();
        m_form.updateSendButton();
    });
    connect(m_paymasterExplanationButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::showPaymasterExplanation);
    connect(m_advancedPaymasterButton, &QPushButton::toggled, this, [this](bool checked) {
        m_advancedPaymasterButton->setText(
            checked ? DigiDollarSendWidget::tr("Hide advanced Paymaster settings")
                    : DigiDollarSendWidget::tr("Advanced Paymaster settings"));
        onFeeModeChanged();
    });
    connect(m_configureClientSafetyButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::configureClientSafetyPolicy);
    connect(m_feeCapSpin, qOverload<int>(&QSpinBox::valueChanged), this, [this] {
        invalidatePaymasterOfferPreview();
        updateFeeDisplay();
    });
    connect(m_privacyCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        const bool high = m_privacyCombo->currentData().toString() == QStringLiteral("high");
        if (high) m_maxAttemptsSpin->setValue(1);
        m_maxAttemptsSpin->setEnabled(!high);
        invalidatePaymasterOfferPreview();
        m_form.updateSendButton();
    });
    connect(m_selectionCombo, qOverload<int>(&QComboBox::currentIndexChanged),
            this, [this] { invalidatePaymasterOfferPreview(); });
    connect(m_maxAttemptsSpin, qOverload<int>(&QSpinBox::valueChanged),
            this, [this] { invalidatePaymasterOfferPreview(); });
    connect(m_refreshOffersButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::refreshPaymasterOffers);
    connect(m_loadPersistedPaymasterSessionButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::loadSelectedPersistedPaymasterSession);
    connect(m_retrySessionButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::retryPaymasterSession);
    connect(m_increaseFeeSessionButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::reviewPaymasterFeeReplacement);
    connect(m_fallbackSessionButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::fallbackPaymasterSession);
    connect(m_recoverSessionButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::recoverPaymasterSessionToSelf);
    connect(m_abandonSessionButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::abandonUnsignedPaymasterSession);
    connect(m_cancelQuoteButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::cancelPaymasterQuote);
    connect(m_paymasterPrimaryButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::onPaymasterPrimaryAction);
    connect(m_cancelPreparationButton, &QPushButton::clicked,
            this, &PaymasterSendWidget::requestPaymasterPreparationCancellation);
    connect(m_paymasterMoreButton, &QPushButton::toggled,
            m_paymasterSecondaryActions, &QFrame::setVisible);
    connect(m_paymasterTechnicalButton, &QPushButton::toggled,
            m_paymasterTechnicalDetails, &QFrame::setVisible);
    connect(m_paymasterPollTimer, &QTimer::timeout,
            this, &PaymasterSendWidget::pollPaymasterSession);
    m_paymasterPollTimer->setObjectName("paymasterSessionPollTimer");
    m_paymasterPollTimer->setInterval(1500);
    m_paymasterPollTimer->setSingleShot(true);
}

void PaymasterSendWidget::updateFeeChoiceLayout()
{
    if (!m_feeChoicesLayout || !m_dgbFeeCard || !m_autoFeeCard || !m_paymasterFeeCard) return;

    const bool stack = width() < 980;
    const std::array<QFrame*, 3> cards{m_dgbFeeCard, m_autoFeeCard, m_paymasterFeeCard};
    for (QFrame* card : cards) m_feeChoicesLayout->removeWidget(card);
    for (int column = 0; column < 3; ++column) m_feeChoicesLayout->setColumnStretch(column, 0);
    for (int index = 0; index < static_cast<int>(cards.size()); ++index) {
        m_feeChoicesLayout->addWidget(cards[index], stack ? index : 0, stack ? 0 : index);
        if (!stack) m_feeChoicesLayout->setColumnStretch(index, 1);
    }
}

void PaymasterSendWidget::setupFeeSection()
{
    // This is intentionally a user decision about who funds the network fee,
    // not a raw protocol-mode selector. Own DGB remains the safe default;
    // Paymaster-specific limits and offer details stay hidden until relevant.
    m_feeFrame = new QFrame(this);
    m_feeFrame->setFrameStyle(QFrame::StyledPanel);
    m_feeFrame->setFrameShadow(QFrame::Sunken);
    m_feeFrame->setObjectName("feeFrame");

    m_feeLayout = new QGridLayout(m_feeFrame);
    m_feeLayout->setSpacing(8);
    m_feeLayout->setContentsMargins(10, 10, 10, 10);
    m_feeLayout->setHorizontalSpacing(12);
    m_feeLayout->setVerticalSpacing(8);

    m_feeHeading = new QLabel(DigiDollarSendWidget::tr("How should the network fee be paid?"), m_feeFrame);
    m_feeHeading->setObjectName("feeFundingHeading");
    QFont heading_font = m_feeHeading->font();
    heading_font.setBold(true);
    heading_font.setPointSize(heading_font.pointSize() + 1);
    m_feeHeading->setFont(heading_font);
    m_feeLayout->addWidget(m_feeHeading, 0, 0, 1, 2);

    m_feeIntroduction = new QLabel(DigiDollarSendWidget::tr(
        "Every $DD transfer needs a DigiByte network fee. This fee is paid "
        "separately and is never deducted from the amount received."), m_feeFrame);
    m_feeIntroduction->setObjectName("feeFundingIntroduction");
    m_feeIntroduction->setWordWrap(true);
    m_feeLayout->addWidget(m_feeIntroduction, 1, 0, 1, 2);

    m_feeChoicesFrame = new QFrame(m_feeFrame);
    m_feeChoicesFrame->setObjectName("feeFundingChoices");
    m_feeChoicesLayout = new QGridLayout(m_feeChoicesFrame);
    m_feeChoicesLayout->setContentsMargins(0, 0, 0, 0);
    m_feeChoicesLayout->setHorizontalSpacing(10);
    m_feeChoicesLayout->setVerticalSpacing(8);
    m_feeLayout->addWidget(m_feeChoicesFrame, 2, 0, 1, 2);

    auto* choices = new QButtonGroup(this);
    auto add_choice = [this, choices](QFrame*& card_member, QRadioButton*& radio,
                                      const QString& object_name,
                                      const QString& title, const QString& description,
                                      bool include_paymaster_help = false) {
        auto* card = new FeeFundingCard(m_feeFrame);
        card_member = card;
        card->setObjectName(object_name + QStringLiteral("Card"));
        card->setProperty("feeChoice", true);
        card->setProperty("feeSelected", false);
        card->setFrameShape(QFrame::StyledPanel);
        card->setCursor(Qt::PointingHandCursor);
        card->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        card->setMinimumHeight(112);
        auto* layout = new QVBoxLayout(card);
        layout->setContentsMargins(14, 10, 14, 10);
        layout->setSpacing(5);
        auto* title_row = new QHBoxLayout();
        radio = new QRadioButton(title, card);
        radio->setObjectName(object_name);
        radio->setAccessibleName(title);
        radio->setAccessibleDescription(description);
        QFont title_font = radio->font();
        title_font.setBold(true);
        radio->setFont(title_font);
        auto* selected_badge = new QLabel(DigiDollarSendWidget::tr("Selected"), card);
        selected_badge->setProperty("feeChoiceBadge", true);
        selected_badge->setAttribute(Qt::WA_TransparentForMouseEvents);
        selected_badge->hide();
        title_row->addWidget(radio, 1);
        title_row->addWidget(selected_badge, 0, Qt::AlignRight | Qt::AlignVCenter);
        auto* help = new QLabel(description, card);
        help->setObjectName(object_name + QStringLiteral("Description"));
        help->setProperty("feeChoiceDescription", true);
        help->setWordWrap(true);
        help->setTextInteractionFlags(Qt::TextSelectableByMouse);
        help->setAttribute(Qt::WA_TransparentForMouseEvents);
        layout->addLayout(title_row);
        layout->addWidget(help);
        if (include_paymaster_help) {
            m_paymasterExplanationButton = new QPushButton(DigiDollarSendWidget::tr("Learn how Paymasters work"), card);
            m_paymasterExplanationButton->setObjectName("paymasterExplanationButton");
            m_paymasterExplanationButton->setAccessibleDescription(
                DigiDollarSendWidget::tr("Explain Paymaster fees, privacy and transaction checks"));
            layout->addWidget(m_paymasterExplanationButton, 0, Qt::AlignLeft);
        }
        choices->addButton(radio);
        card->setChoiceButton(radio);
        connect(radio, &QRadioButton::toggled, card, [card, selected_badge](bool checked) {
            card->setProperty("feeSelected", checked);
            selected_badge->setVisible(checked);
            card->style()->unpolish(card);
            card->style()->polish(card);
            card->update();
        });
    };
    add_choice(m_dgbFeeCard, m_dgbFeeRadio, QStringLiteral("feeFundingDgb"),
               DigiDollarSendWidget::tr("Own DGB"),
               DigiDollarSendWidget::tr("Recommended · estimated ~0.1 DGB · no additional $DD fee."));
    add_choice(m_autoFeeCard, m_autoFeeRadio, QStringLiteral("feeFundingAuto"),
               DigiDollarSendWidget::tr("Automatic"),
               DigiDollarSendWidget::tr("Check DGB funding. Suitable own DGB requires selecting Own DGB explicitly; otherwise prepare a Paymaster offer."));
    add_choice(m_paymasterFeeCard, m_paymasterFeeRadio, QStringLiteral("feeFundingPaymaster"),
               DigiDollarSendWidget::tr("Paymaster"),
               DigiDollarSendWidget::tr("A provider supplies DGB; the additional $DD service fee may be zero."), true);
    updateFeeChoiceLayout();
    m_dgbFeeRadio->setChecked(true);

    // Keep the canonical RPC values in one internal control. It is deliberately
    // hidden; the explanatory radio choices above are the user-facing surface.
    m_feeModeCombo = new NoWheelComboBox(this);
    m_feeModeCombo->setObjectName("paymasterFeeMode");
    m_feeModeCombo->addItem(DigiDollarSendWidget::tr("Own DGB"), QStringLiteral("dgb"));
    m_feeModeCombo->addItem(DigiDollarSendWidget::tr("Automatic (check funding)"), QStringLiteral("auto"));
    m_feeModeCombo->addItem(DigiDollarSendWidget::tr("Paymaster Network"), QStringLiteral("paymaster"));
    m_feeModeCombo->hide();

    m_feeModeExplanation = new QLabel(m_feeFrame);
    m_feeModeExplanation->setObjectName("feeFundingModeExplanation");
    m_feeModeExplanation->setWordWrap(true);
    m_feeModeExplanation->setTextInteractionFlags(Qt::TextSelectableByMouse);
    // Retained as a hidden compatibility/accessibility source for existing
    // translations and tests. The visible summary below now carries the one
    // contextual explanation, avoiding duplicate paragraphs.
    m_feeModeExplanation->hide();

    m_feeSummary = new QLabel(m_feeFrame);
    m_feeSummary->setObjectName("feeFundingSummary");
    m_feeSummary->setWordWrap(true);
    m_feeSummary->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_feeSummary->setFrameShape(QFrame::StyledPanel);
    m_feeSummary->setMargin(8);
    m_feeLayout->addWidget(m_feeSummary, 3, 0, 1, 2);

    m_subtractPaymasterFeeCheck = new QCheckBox(
        DigiDollarSendWidget::tr("Deduct the Paymaster fee from the entered amount — the recipient receives less."),
        m_feeFrame);
    m_subtractPaymasterFeeCheck->setObjectName("subtractPaymasterFeeFromAmount");
    m_subtractPaymasterFeeCheck->setToolTip(DigiDollarSendWidget::tr(
        "The amount entered above becomes the exact maximum $DD outflow. Core accepts only "
        "an offer whose rounded service fee and recipient amount add up exactly to it."));
    m_subtractPaymasterFeeCheck->setAccessibleDescription(DigiDollarSendWidget::tr(
        "Use the entered amount as an exact total and subtract the authenticated "
        "Paymaster service fee before paying the recipient"));
    m_feeLayout->addWidget(m_subtractPaymasterFeeCheck, 4, 0);

    m_advancedPaymasterButton = new QPushButton(DigiDollarSendWidget::tr("Advanced Paymaster settings"), m_feeFrame);
    m_advancedPaymasterButton->setObjectName("advancedPaymasterSettingsToggle");
    m_advancedPaymasterButton->setCheckable(true);
    m_advancedPaymasterButton->setAccessibleDescription(
        DigiDollarSendWidget::tr("Show or hide optional provider, privacy and offer controls"));
    m_feeLayout->addWidget(m_advancedPaymasterButton, 4, 1, Qt::AlignRight);

    m_clientSafetyFrame = new QFrame(m_feeFrame);
    m_clientSafetyFrame->setObjectName("paymasterClientSafetyFrame");
    m_clientSafetyFrame->setFrameShape(QFrame::StyledPanel);
    DigiDollarStatus::SetBanner(m_clientSafetyFrame, DigiDollarStatus::Kind::WAITING);
    auto* safety_layout = new QHBoxLayout(m_clientSafetyFrame);
    m_clientSafetyStatus = new QLabel(
        DigiDollarSendWidget::tr("Checking this wallet's Paymaster service-fee limits…"), m_clientSafetyFrame);
    m_clientSafetyStatus->setObjectName("sendPaymasterClientSafetyStatus");
    m_clientSafetyStatus->setWordWrap(true);
    m_configureClientSafetyButton = new QPushButton(
        DigiDollarSendWidget::tr("Set service-fee limits…"), m_clientSafetyFrame);
    m_configureClientSafetyButton->setObjectName("configurePaymasterClientSafety");
    m_configureClientSafetyButton->setAccessibleDescription(
        DigiDollarSendWidget::tr("Configure wallet-local maximum Paymaster service fees"));
    safety_layout->addWidget(m_clientSafetyStatus, 1);
    safety_layout->addWidget(m_configureClientSafetyButton);
    m_feeLayout->addWidget(m_clientSafetyFrame, 6, 0, 1, 2);

    m_advancedPaymasterFrame = new QFrame(m_feeFrame);
    m_advancedPaymasterFrame->setObjectName("advancedPaymasterSettings");
    m_advancedPaymasterFrame->setFrameShape(QFrame::StyledPanel);
    auto* advanced_layout = new QGridLayout(m_advancedPaymasterFrame);

    auto* advanced_help = new QLabel(DigiDollarSendWidget::tr(
        "These controls are optional. Core always enforces the lower of this transfer's "
        "limit, the wallet-local safety limit and the provider's signed offer."),
        m_advancedPaymasterFrame);
    advanced_help->setObjectName("advancedPaymasterSettingsExplanation");
    advanced_help->setWordWrap(true);
    advanced_layout->addWidget(advanced_help, 0, 0, 1, 2);

    m_clientSafetyDetails = new QLabel(
        DigiDollarSendWidget::tr("Wallet protection details are being loaded…"), m_advancedPaymasterFrame);
    m_clientSafetyDetails->setObjectName("sendPaymasterClientSafetyDetails");
    m_clientSafetyDetails->setWordWrap(true);
    advanced_layout->addWidget(m_clientSafetyDetails, 1, 0, 1, 2);

    m_feeCapSpin = new PaymasterAmountSpinBox(m_advancedPaymasterFrame);
    m_feeCapSpin->setObjectName("paymasterFeeCap");
    m_feeCapSpin->setRange(0, 10000000);
    m_feeCapSpin->setValue(100);
    m_feeCapSpin->setToolTip(DigiDollarSendWidget::tr("Hard maximum Paymaster service fee; it can never be exceeded"));
    m_feeCapSpin->setAccessibleName(DigiDollarSendWidget::tr("Maximum additional Paymaster service fee"));
    advanced_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Maximum additional Paymaster fee:"), m_advancedPaymasterFrame), 2, 0);
    auto* fee_cap_layout = new QVBoxLayout();
    fee_cap_layout->setContentsMargins(0, 0, 0, 0);
    fee_cap_layout->addWidget(m_feeCapSpin);
    m_feeCapPercent = new QLabel(m_advancedPaymasterFrame);
    m_feeCapPercent->setObjectName("paymasterFeeCapPercent");
    m_feeCapPercent->setWordWrap(true);
    m_feeCapPercent->setToolTip(DigiDollarSendWidget::tr("Comparison only: changing the payment amount never increases your DD fee limit. The provider's actual fee is shown separately."));
    fee_cap_layout->addWidget(m_feeCapPercent);
    advanced_layout->addLayout(fee_cap_layout, 2, 1);

    m_maxAttemptsSpin = new NoWheelSpinBox(m_advancedPaymasterFrame);
    m_maxAttemptsSpin->setObjectName("paymasterMaximumAttempts");
    m_maxAttemptsSpin->setRange(1, 16);
    m_maxAttemptsSpin->setValue(3);
    m_maxAttemptsSpin->setToolTip(DigiDollarSendWidget::tr("Maximum number of strictly sequential provider attempts"));
    m_maxAttemptsSpin->setAccessibleName(DigiDollarSendWidget::tr("Maximum Paymaster provider attempts"));
    advanced_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Maximum provider attempts:"), m_advancedPaymasterFrame), 3, 0);
    advanced_layout->addWidget(m_maxAttemptsSpin, 3, 1);

    m_privacyCombo = new NoWheelComboBox(m_advancedPaymasterFrame);
    m_privacyCombo->setObjectName("paymasterPrivacy");
    m_privacyCombo->addItem(DigiDollarSendWidget::tr("Standard privacy (BIP324)"), QStringLiteral("standard"));
    m_privacyCombo->addItem(DigiDollarSendWidget::tr("High privacy (Tor only)"), QStringLiteral("high"));
    m_privacyCombo->setToolTip(DigiDollarSendWidget::tr(
        "Paymaster privacy improves pseudonymity but does not guarantee anonymity. "
        "The selected provider necessarily receives the payment details needed to sign."));
    m_privacyCombo->setAccessibleName(DigiDollarSendWidget::tr("Paymaster privacy profile"));
    m_selectionCombo = new NoWheelComboBox(m_advancedPaymasterFrame);
    m_selectionCombo->setObjectName("paymasterSelection");
    m_selectionCombo->addItem(DigiDollarSendWidget::tr("Lowest total cost"), QStringLiteral("lowest_total_cost"));
    m_selectionCombo->addItem(DigiDollarSendWidget::tr("Privacy weighted"), QStringLiteral("privacy_weighted"));
    m_selectionCombo->setAccessibleName(DigiDollarSendWidget::tr("Paymaster provider selection policy"));
    advanced_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Privacy:"), m_advancedPaymasterFrame), 4, 0);
    advanced_layout->addWidget(m_privacyCombo, 4, 1);
    advanced_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Provider selection:"), m_advancedPaymasterFrame), 5, 0);
    m_providerFirstCheck = new QCheckBox(DigiDollarSendWidget::tr("Paymaster signs first"), m_advancedPaymasterFrame);
    m_providerFirstCheck->setObjectName("paymasterProviderFirst");
    m_providerFirstCheck->setToolTip(DigiDollarSendWidget::tr(
        "You can cancel until your wallet signs and publishes. Provider-first publication requires standard privacy with the current relay."));
    m_providerFirstCheck->setVisible(Params().GetChainType() == ChainType::REGTEST);
    advanced_layout->addWidget(m_providerFirstCheck, 6, 0, 1, 2);
    advanced_layout->addWidget(m_selectionCombo, 5, 1);

    m_offerCheckFrame = new QFrame(m_feeFrame);
    m_offerCheckFrame->setObjectName("paymasterOfferCheckFrame");
    auto* offer_check_layout = new QGridLayout(m_offerCheckFrame);
    DigiDollarStatus::SetBanner(m_offerCheckFrame, DigiDollarStatus::Kind::INFO);
    offer_check_layout->setContentsMargins(16, 16, 16, 16);
    offer_check_layout->setHorizontalSpacing(12);
    offer_check_layout->setVerticalSpacing(6);
    offer_check_layout->setColumnStretch(1, 1);
    m_offerStateIcon = new QLabel(m_offerCheckFrame);
    m_offerStateIcon->setObjectName("paymasterOfferStateIcon");
    m_offerStateIcon->setTextFormat(Qt::PlainText);
    m_offerStateIcon->setAlignment(Qt::AlignCenter);
    m_offerStateIcon->setFixedSize(44, 44);
    offer_check_layout->addWidget(m_offerStateIcon, 0, 0, 2, 1, Qt::AlignTop);
    m_offerIconTimer = new QTimer(this);
    m_offerIconTimer->setObjectName("paymasterOfferIconTimer");
    m_offerIconTimer->setInterval(80);
    connect(m_offerIconTimer, &QTimer::timeout, this, &PaymasterSendWidget::renderOfferSpinner);
    m_offersStatus = new QLabel(
        DigiDollarSendWidget::tr("Public offers have not been checked yet."),
        m_offerCheckFrame);
    m_offersStatus->setObjectName("paymasterOffersStatus");
    m_offersStatus->setTextFormat(Qt::PlainText);
    m_offersStatus->setWordWrap(true);
    m_offersStatus->setAccessibleDescription(m_offersStatus->text());
    DigiDollarStatus::SetText(m_offersStatus, DigiDollarStatus::Kind::INFO);
    offer_check_layout->addWidget(m_offersStatus, 0, 1);
    m_refreshOffersButton = new QPushButton(DigiDollarSendWidget::tr("Check offers"), m_offerCheckFrame);
    m_refreshOffersButton->setObjectName("refreshPaymasterOffers");
    m_refreshOffersButton->setAutoDefault(false);
    m_refreshOffersButton->setDefault(false);
    m_refreshOffersButton->setToolTip(DigiDollarSendWidget::tr(
        "Read the latest public offers already known to this node. This does not contact a provider, reserve funds or authorize a payment."));
    m_refreshOffersButton->setAccessibleDescription(m_refreshOffersButton->toolTip());
    offer_check_layout->addWidget(m_refreshOffersButton, 0, 2, Qt::AlignRight | Qt::AlignTop);
    m_offersUpdated = new QLabel(m_offerCheckFrame);
    m_offersUpdated->setObjectName("paymasterOffersUpdated");
    m_offersUpdated->setTextFormat(Qt::PlainText);
    m_offersUpdated->setWordWrap(true);
    m_offersUpdated->setText(DigiDollarSendWidget::tr("Automatic check every 10 s while this form is open."));
    offer_check_layout->addWidget(m_offersUpdated, 2, 1, 1, 2);
    m_offerCheckHelp = new QLabel(DigiDollarSendWidget::tr(
                                            "Send payment verifies the selected provider and fee and may temporarily reserve $DD. You confirm before signing."),
                                        m_offerCheckFrame);
    m_offerCheckHelp->setObjectName("paymasterOfferCheckHelp");
    m_offerCheckHelp->setTextFormat(Qt::PlainText);
    m_offerCheckHelp->setWordWrap(true);
    m_offerCheckHelp->setToolTip(DigiDollarSendWidget::tr(
        "The preview reads public announcements already known to this node. It does not verify your fee limit, privacy choice or the provider connection. "
        "Preparation uses the latest offers and checks these requirements; it can still fail if no suitable provider is available. "
        "Neither checking offers nor preparing a payment authorizes a signature."));
    offer_check_layout->addWidget(m_offerCheckHelp, 1, 1, 1, 2);
    m_feeLayout->addWidget(m_offerCheckFrame, 5, 0, 1, 2);
    m_offerExpiryTimer = new QTimer(this);
    m_offerExpiryTimer->setObjectName("paymasterOfferExpiryTimer");
    m_offerExpiryTimer->setSingleShot(true);
    connect(m_offerExpiryTimer, &QTimer::timeout, this, &PaymasterSendWidget::expirePaymasterOfferPreview);
    m_offerCountdownTimer = new QTimer(this);
    m_offerCountdownTimer->setObjectName("paymasterOfferCountdownTimer");
    m_offerCountdownTimer->setInterval(1000);
    connect(m_offerCountdownTimer, &QTimer::timeout, this, &PaymasterSendWidget::updateOfferCountdowns);
    auto* offer_refresh_timer = new QTimer(this);
    offer_refresh_timer->setObjectName("paymasterOfferRefreshTimer");
    offer_refresh_timer->setInterval(10000);
    connect(offer_refresh_timer, &QTimer::timeout, this, &PaymasterSendWidget::pollPaymasterOffers);
    offer_refresh_timer->start();
    m_offersTable = new QTableWidget(0, 6, m_advancedPaymasterFrame);
    m_offersTable->setObjectName("paymasterOffers");
    QHeaderView* offers_header = m_offersTable->horizontalHeader();
    offers_header->setObjectName("paymasterOffersHeader");
    // QTableWidget constructs and may polish its internal header before the
    // caller can assign an object name. Re-polish it so the scoped header rule
    // wins immediately even when the application stylesheet was loaded first.
    offers_header->style()->unpolish(offers_header);
    offers_header->style()->polish(offers_header);
    // Row numbers do not add information to this read-only preview and would
    // otherwise expose a separately styled header strip beside the DD table.
    m_offersTable->verticalHeader()->hide();
    m_offersTable->setAccessibleName(DigiDollarSendWidget::tr("Eligible Paymaster offer preview"));
    m_offersTable->setAccessibleDescription(DigiDollarSendWidget::tr(
        "Read-only preview. Core authenticates and confirms the exact selected offer before signing."));
    m_offersTable->setHorizontalHeaderLabels({DigiDollarSendWidget::tr("Provider"), DigiDollarSendWidget::tr("Payment model"), DigiDollarSendWidget::tr("Service fee"),
                                               DigiDollarSendWidget::tr("Total $DD"), DigiDollarSendWidget::tr("Reliability"), DigiDollarSendWidget::tr("Announcement expires")});
    offers_header->setSectionResizeMode(QHeaderView::Stretch);
    m_offersTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_offersTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_offersTable->setSelectionMode(QAbstractItemView::NoSelection);
    m_offersTable->setFocusPolicy(Qt::StrongFocus);
    m_offersTable->setAlternatingRowColors(true);
    m_offersTable->setToolTip(DigiDollarSendWidget::tr(
        "Offer preview only. Core authenticates and selects the exact offer when the transfer is prepared."));
    m_offersTable->setMinimumHeight(130);
    advanced_layout->addWidget(m_offersTable, 8, 0, 1, 2);
    m_offerCardsFrame = new QFrame(m_feeFrame);
    m_offerCardsFrame->setObjectName("paymasterOfferCardsFrame");
    auto* cards_frame_layout = new QVBoxLayout(m_offerCardsFrame);
    cards_frame_layout->setContentsMargins(0, 0, 0, 0);
    auto* cards_heading = new QLabel(DigiDollarSendWidget::tr("Paymaster offers"), m_offerCardsFrame);
    QFont cards_font = cards_heading->font();
    cards_font.setBold(true);
    cards_heading->setFont(cards_font);
    cards_frame_layout->addWidget(cards_heading);
    auto* summary = new QLabel(m_offerCardsFrame);
    summary->setObjectName("paymasterOffersSummary");
    summary->setTextFormat(Qt::PlainText);
    summary->setWordWrap(true);
    cards_frame_layout->addWidget(summary);
    auto* scroll = new QScrollArea(m_offerCardsFrame);
    scroll->setObjectName("paymasterOfferCardsScroll");
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setMinimumHeight(240);
    scroll->setMaximumHeight(540);
    auto* cards = new QWidget(scroll);
    cards->setObjectName("paymasterOfferCards");
    auto* all_cards_layout = new QVBoxLayout(cards);
    all_cards_layout->setContentsMargins(0, 0, 0, 0);
    all_cards_layout->setSpacing(10);
    all_cards_layout->setAlignment(Qt::AlignTop);
    auto* selectable = new QWidget(cards);
    selectable->setObjectName("paymasterSelectableOffers");
    auto* selectable_layout = new QVBoxLayout(selectable);
    selectable_layout->setContentsMargins(0, 0, 0, 0);
    auto* selectable_heading = new QLabel(DigiDollarSendWidget::tr("Selectable · within your balance and fee limits"), selectable);
    selectable_heading->setFont(cards_font);
    selectable_layout->addWidget(selectable_heading);
    auto* selectable_cards = new QWidget(selectable);
    m_offerCardsLayout = new QVBoxLayout(selectable_cards);
    m_offerCardsLayout->setContentsMargins(0, 0, 0, 0);
    m_offerCardsLayout->setSpacing(10);
    m_offerCardsLayout->setAlignment(Qt::AlignTop);
    selectable_layout->addWidget(selectable_cards);
    all_cards_layout->addWidget(selectable);
    auto* excluded = new QFrame(cards);
    excluded->setObjectName("paymasterExcludedOffersFrame");
    auto* excluded_layout = new QVBoxLayout(excluded);
    excluded_layout->setContentsMargins(0, 8, 0, 0);
    auto* excluded_heading = new QLabel(DigiDollarSendWidget::tr("Unavailable · balance or fee limits"), excluded);
    excluded_heading->setFont(cards_font);
    excluded_layout->addWidget(excluded_heading);
    auto* excluded_help = new QLabel(DigiDollarSendWidget::tr("These published offers are shown for comparison. They cannot be selected with your current balance and fee limits."), excluded);
    excluded_help->setWordWrap(true);
    excluded_layout->addWidget(excluded_help);
    auto* excluded_cards = new QWidget(excluded);
    excluded_cards->setObjectName("paymasterExcludedOfferCards");
    auto* excluded_cards_layout = new QVBoxLayout(excluded_cards);
    excluded_cards_layout->setContentsMargins(0, 0, 0, 0);
    excluded_cards_layout->setSpacing(10);
    excluded_layout->addWidget(excluded_cards);
    excluded->hide();
    all_cards_layout->addWidget(excluded);
    scroll->setWidget(cards);
    cards_frame_layout->addWidget(scroll);
    m_offerSelectionGroup = new QButtonGroup(this);
    m_feeLayout->addWidget(m_offerCardsFrame, 7, 0, 1, 2);
    m_offerCardsFrame->hide();
    m_feeLayout->addWidget(m_advancedPaymasterFrame, 8, 0, 1, 2);

    m_persistedPaymasterSessionsFrame = new QFrame(m_feeFrame);
    m_persistedPaymasterSessionsFrame->setObjectName(
        "persistedPaymasterSessionsFrame");
    auto* persisted_layout = new QGridLayout(
        m_persistedPaymasterSessionsFrame);
    m_persistedSessionsStatus = new QLabel(
        DigiDollarSendWidget::tr("Interrupted Paymaster transfers:"),
        m_persistedPaymasterSessionsFrame);
    m_persistedSessionsStatus->setWordWrap(true);
    m_persistedSessionsStatus->setTextFormat(Qt::PlainText);
    m_sessionDiscoveryError = new QLabel(m_persistedPaymasterSessionsFrame);
    m_sessionDiscoveryError->setObjectName("paymasterSessionDiscoveryError");
    m_sessionDiscoveryError->setTextFormat(Qt::PlainText);
    m_sessionDiscoveryError->setWordWrap(true);
    m_sessionDiscoveryError->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_sessionDiscoveryError->hide();
    m_sessionDiscoveryProgress = new QProgressBar(m_persistedPaymasterSessionsFrame);
    m_sessionDiscoveryProgress->setObjectName("paymasterSessionDiscoveryProgress");
    m_sessionDiscoveryProgress->setRange(0, 0);
    m_sessionDiscoveryProgress->setTextVisible(false);
    m_sessionDiscoveryProgress->setAccessibleName(DigiDollarSendWidget::tr("Loading saved Paymaster transfers"));
    m_sessionDiscoveryProgress->hide();
    m_persistedSessionsStatus->setObjectName("persistedPaymasterSessionsStatus");
    m_persistedPaymasterSessions = new QComboBox(
        m_persistedPaymasterSessionsFrame);
    m_persistedPaymasterSessions->setObjectName(
        "persistedPaymasterSessions");
    m_persistedPaymasterSessions->setAccessibleDescription(DigiDollarSendWidget::tr(
        "Persisted wallet sessions found by Core. Selecting one never signs, broadcasts or recovers it."));
    m_loadPersistedPaymasterSessionButton = new QPushButton(
        DigiDollarSendWidget::tr("Review selected transfer"), m_persistedPaymasterSessionsFrame);
    m_loadPersistedPaymasterSessionButton->setObjectName(
        "loadPersistedPaymasterSession");
    persisted_layout->addWidget(m_persistedSessionsStatus, 0, 0, 1, 2);
    persisted_layout->addWidget(m_sessionDiscoveryProgress, 1, 0, 1, 2);
    persisted_layout->addWidget(m_sessionDiscoveryError, 2, 0, 1, 2);
    persisted_layout->addWidget(m_persistedPaymasterSessions, 3, 0);
    persisted_layout->addWidget(m_loadPersistedPaymasterSessionButton, 3, 1);
    m_feeLayout->addWidget(m_persistedPaymasterSessionsFrame, 9, 0, 1, 2);
    m_persistedPaymasterSessionsFrame->hide();

    auto* totals = new QFrame(m_feeFrame);
    totals->setObjectName("feeTotalsFrame");
    auto* totals_layout = new QGridLayout(totals);
    m_feeLabel = new QLabel(DigiDollarSendWidget::tr("Transaction fee:"), totals);
    m_feeLabel->setObjectName("feeLabel");
    m_feeLabel->setAlignment(Qt::AlignRight | Qt::AlignTrailing | Qt::AlignVCenter);
    m_feeLabel->setToolTip(DigiDollarSendWidget::tr("Network fee paid in DGB (not deducted from $DD amount)"));
    m_feeValue = new QLabel("~0.1 DGB", totals);
    m_feeValue->setObjectName("feeValue");
    QFont monospaceFont = GUIUtil::fixedPitchFont();
    m_feeValue->setFont(monospaceFont);
    m_feeValue->setToolTip(DigiDollarSendWidget::tr("Estimated network fee paid in DGB from your DGB balance"));
    totals_layout->addWidget(m_feeLabel, 0, 0);
    totals_layout->addWidget(m_feeValue, 0, 1);

    m_totalLabel = new QLabel(DigiDollarSendWidget::tr("Recipient receives:"), totals);
    m_totalLabel->setObjectName("totalLabel");
    m_totalLabel->setAlignment(Qt::AlignRight | Qt::AlignTrailing | Qt::AlignVCenter);
    m_totalLabel->setToolTip(DigiDollarSendWidget::tr("Exact DigiDollar amount delivered to the recipient"));
    QFont boldFont = m_totalLabel->font();
    boldFont.setBold(true);
    m_totalLabel->setFont(boldFont);
    m_totalValue = new QLabel("0.00 $DD", totals);
    m_totalValue->setObjectName("totalValue");
    m_totalValue->setFont(monospaceFont);
    m_totalValue->setToolTip(DigiDollarSendWidget::tr("The network or service fee is shown separately"));
    totals_layout->addWidget(m_totalLabel, 1, 0);
    totals_layout->addWidget(m_totalValue, 1, 1);
    totals_layout->setColumnStretch(1, 1);
    m_feeLayout->addWidget(totals, 8, 0, 1, 2);
    // The concise summary above already shows these values. Keep the legacy
    // labels available to existing update paths and accessibility tests without
    // presenting the same totals twice in the normal send flow.
    totals->hide();

    m_paymasterSessionFrame = new QFrame(m_feeFrame);
    m_paymasterSessionFrame->setObjectName("paymasterSessionFrame");
    m_paymasterSessionFrame->setFrameShape(QFrame::StyledPanel);
    auto* session_layout = new QGridLayout(m_paymasterSessionFrame);
    auto* session_heading = new QLabel(DigiDollarSendWidget::tr("Current Paymaster transfer"), m_paymasterSessionFrame);
    session_heading->setObjectName("paymasterSessionHeading");
    QFont session_heading_font = session_heading->font();
    session_heading_font.setBold(true);
    session_heading_font.setPointSize(session_heading_font.pointSize() + 1);
    session_heading->setFont(session_heading_font);
    session_layout->addWidget(session_heading, 0, 0, 1, 2);

    m_paymasterNextStepValue = new QLabel(DigiDollarSendWidget::tr("Checking the protected transfer…"), m_paymasterSessionFrame);
    m_paymasterNextStepValue->setObjectName("paymasterSessionNextStep");
    m_paymasterNextStepValue->setWordWrap(true);
    m_paymasterNextStepValue->setTextFormat(Qt::PlainText);
    m_paymasterNextStepValue->setAccessibleName(DigiDollarSendWidget::tr("Paymaster transfer status and next step"));
    session_layout->addWidget(m_paymasterNextStepValue, 1, 0, 1, 2);

    m_paymasterTransferValue = new QLabel(DigiDollarSendWidget::tr("—"), m_paymasterSessionFrame);
    m_paymasterTransferValue->setObjectName("paymasterSessionTransfer");
    m_paymasterTransferValue->setWordWrap(true);
    m_paymasterTransferValue->setTextFormat(Qt::PlainText);
    m_paymasterTransferValue->setAccessibleName(DigiDollarSendWidget::tr("Locked Paymaster transfer recipient and amount"));
    session_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Transfer:"), m_paymasterSessionFrame), 2, 0);
    session_layout->addWidget(m_paymasterTransferValue, 2, 1);

    m_paymasterIdentityValue = new QLabel(DigiDollarSendWidget::tr("Provider not selected yet"), m_paymasterSessionFrame);
    m_paymasterIdentityValue->setObjectName("paymasterSessionProvider");
    m_paymasterIdentityValue->setTextFormat(Qt::PlainText);
    m_paymasterIdentityValue->setTextInteractionFlags(Qt::TextSelectableByMouse);
    session_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Provider:"), m_paymasterSessionFrame), 3, 0);
    session_layout->addWidget(m_paymasterIdentityValue, 3, 1);
    m_paymasterCostValue = new QLabel(DigiDollarSendWidget::tr("No service fee authorized yet"), m_paymasterSessionFrame);
    m_paymasterCostValue->setObjectName("paymasterSessionCost");
    m_paymasterCostValue->setWordWrap(true);
    m_paymasterCostValue->setTextFormat(Qt::PlainText);
    session_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Cost:"), m_paymasterSessionFrame), 4, 0);
    session_layout->addWidget(m_paymasterCostValue, 4, 1);

    m_paymasterPrimaryButton = new QPushButton(DigiDollarSendWidget::tr("Check status"), m_paymasterSessionFrame);
    m_paymasterPrimaryButton->setObjectName("paymasterSessionPrimaryAction");
    m_paymasterPrimaryButton->setAccessibleDescription(
        DigiDollarSendWidget::tr("Perform the one recommended safe action for the protected Paymaster transfer"));
    session_layout->addWidget(m_paymasterPrimaryButton, 5, 0, 1, 2);

    auto* disclosure_row = new QHBoxLayout();
    m_paymasterMoreButton = new QPushButton(DigiDollarSendWidget::tr("More options"), m_paymasterSessionFrame);
    m_paymasterMoreButton->setObjectName("paymasterSessionMoreOptions");
    m_paymasterMoreButton->setCheckable(true);
    m_paymasterMoreButton->setAccessibleDescription(
        DigiDollarSendWidget::tr("Show additional actions that Core allows for this exact session"));
    m_paymasterTechnicalButton = new QPushButton(DigiDollarSendWidget::tr("Technical details"), m_paymasterSessionFrame);
    m_paymasterTechnicalButton->setObjectName("paymasterSessionTechnicalToggle");
    m_paymasterTechnicalButton->setCheckable(true);
    m_paymasterTechnicalButton->setAccessibleDescription(
        DigiDollarSendWidget::tr("Show raw wallet state and expiry information for troubleshooting"));
    disclosure_row->addWidget(m_paymasterMoreButton);
    disclosure_row->addWidget(m_paymasterTechnicalButton);
    disclosure_row->addStretch();
    m_cancelPreparationButton = new QPushButton(DigiDollarSendWidget::tr("Cancel preparation"), m_paymasterSessionFrame);
    m_cancelPreparationButton->setObjectName("cancelPaymasterPreparation");
    m_cancelPreparationButton->setToolTip(DigiDollarSendWidget::tr(
        "Stop requesting the offer. Your funds remain protected until Core confirms safe unsigned cancellation."));
    disclosure_row->addWidget(m_cancelPreparationButton);
    session_layout->addLayout(disclosure_row, 6, 0, 1, 2);

    m_paymasterSecondaryActions = new QFrame(m_paymasterSessionFrame);
    m_paymasterSecondaryActions->setObjectName("paymasterSessionSecondaryActions");
    auto* secondary_layout = new QGridLayout(m_paymasterSecondaryActions);
    secondary_layout->setContentsMargins(0, 4, 0, 0);
    m_retrySessionButton = new QPushButton(DigiDollarSendWidget::tr("Retry the exact provider step"), m_paymasterSecondaryActions);
    m_retrySessionButton->setObjectName("retryPaymasterSession");
    m_retrySessionButton->setToolTip(DigiDollarSendWidget::tr(
        "Idempotently retry only the already persisted provider step; this never selects a different transaction"));
    m_increaseFeeSessionButton = new QPushButton(DigiDollarSendWidget::tr("Increase miner fee…"), m_paymasterSecondaryActions);
    m_increaseFeeSessionButton->setObjectName("increasePaymasterMinerFee");
    m_fallbackSessionButton = new QPushButton(DigiDollarSendWidget::tr("Try another Paymaster"), m_paymasterSecondaryActions);
    m_fallbackSessionButton->setObjectName("fallbackPaymasterSession");
    m_fallbackSessionButton->setToolTip(
        DigiDollarSendWidget::tr("Try another provider with the same reserved inputs if this unsigned order allows a switch."));
    m_recoverSessionButton = new QPushButton(DigiDollarSendWidget::tr("Cancel payment…"), m_paymasterSessionFrame);
    m_recoverSessionButton->setObjectName("recoverPaymasterSession");
    m_recoverSessionButton->setToolTip(DigiDollarSendWidget::tr(
        "Prepare a return to this wallet with a different Paymaster. The original payment may still confirm first."));
    m_abandonSessionButton = new QPushButton(
        DigiDollarSendWidget::tr("Cancel unsigned payment…"), m_paymasterSessionFrame);
    m_abandonSessionButton->setObjectName("abandonUnsignedPaymasterSession");
    m_abandonSessionButton->setToolTip(DigiDollarSendWidget::tr(
        "Release the reserved funds when Core confirms that no payment signature left this wallet."));
    m_leaveObservationButton = new QPushButton(DigiDollarSendWidget::tr("Back to transfers"), m_paymasterSessionFrame);
    m_leaveObservationButton->setObjectName("leavePaymasterObservation");
    m_leaveObservationButton->setToolTip(DigiDollarSendWidget::tr(
        "Leave this transfer open. Its reserved funds stay protected and a signed payment may still confirm."));
    connect(m_leaveObservationButton, &QPushButton::clicked, this, [this] {
        const auto request_id = m_send.view().requestId;
        const bool persisted = m_send.view().sessionPersisted;
        if (!m_walletModel || m_privacy || !m_send.leaveObservation()) return;
        if (!persisted && !m_unverifiedRequestIds.contains(request_id)) m_unverifiedRequestIds.push_back(request_id);
        stopPaymasterPolling();
        m_sessionObservationPending = false;
        m_closeSessionAfterObservation = false;
        m_sessionChooserActive = true;
        m_form.onClearClicked();
        invalidatePaymasterOfferPreview();
        discoverPersistedPaymasterSessions();
    });
    m_cancelQuoteButton = new QPushButton(DigiDollarSendWidget::tr("Stop automatic checks"), m_paymasterSecondaryActions);
    m_cancelQuoteButton->setObjectName("stopPaymasterAutomaticChecks");
    m_cancelQuoteButton->setToolTip(DigiDollarSendWidget::tr("Stop polling without releasing any durable reservation"));
    disclosure_row->addWidget(m_abandonSessionButton);
    disclosure_row->addWidget(m_recoverSessionButton);
    disclosure_row->addWidget(m_leaveObservationButton);
    secondary_layout->addWidget(m_retrySessionButton, 0, 0);
    secondary_layout->addWidget(m_fallbackSessionButton, 0, 1);
    secondary_layout->addWidget(m_cancelQuoteButton, 1, 0, 1, 2);
    secondary_layout->addWidget(m_increaseFeeSessionButton, 2, 0, 1, 2);
    session_layout->addWidget(m_paymasterSecondaryActions, 7, 0, 1, 2);

    m_paymasterTechnicalDetails = new QFrame(m_paymasterSessionFrame);
    m_paymasterTechnicalDetails->setObjectName("paymasterSessionTechnicalDetails");
    auto* technical_layout = new QGridLayout(m_paymasterTechnicalDetails);
    technical_layout->setContentsMargins(0, 4, 0, 0);
    m_paymasterStateValue = new QLabel(DigiDollarSendWidget::tr("No active session"), m_paymasterTechnicalDetails);
    m_paymasterStateValue->setObjectName("paymasterSessionState");
    m_paymasterStateValue->setTextFormat(Qt::PlainText);
    m_paymasterStateValue->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_paymasterExpiryValue = new QLabel(DigiDollarSendWidget::tr("—"), m_paymasterTechnicalDetails);
    m_paymasterExpiryValue->setTextFormat(Qt::PlainText);
    technical_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Core state:"), m_paymasterTechnicalDetails), 0, 0);
    technical_layout->addWidget(m_paymasterStateValue, 0, 1);
    technical_layout->addWidget(new QLabel(DigiDollarSendWidget::tr("Valid until:"), m_paymasterTechnicalDetails), 1, 0);
    technical_layout->addWidget(m_paymasterExpiryValue, 1, 1);
    session_layout->addWidget(m_paymasterTechnicalDetails, 8, 0, 1, 2);

    m_feeLayout->addWidget(m_paymasterSessionFrame, 10, 0, 1, 2);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_paymasterNotice = new QLabel(this);
    m_paymasterNotice->setObjectName("paymasterTransferNotice");
    m_paymasterNotice->setTextFormat(Qt::PlainText);
    m_paymasterNotice->setWordWrap(true);
    DigiDollarStatus::SetBanner(m_paymasterNotice, DigiDollarStatus::Kind::INFO);
    m_paymasterNotice->hide();
    layout->addWidget(m_paymasterNotice);
    m_historyStatus = new QLabel(this);
    m_historyStatus->setObjectName("paymasterHistoryWaitStatus");
    m_historyStatus->setTextFormat(Qt::PlainText);
    m_historyStatus->setWordWrap(true);
    m_historyStatus->hide();
    m_historyStatusTimer = new QTimer(this);
    m_historyStatusTimer->setSingleShot(true);
    m_historyStatusTimer->setInterval(500);
    connect(m_historyStatusTimer, &QTimer::timeout, this, &PaymasterSendWidget::updateHistoryWaitState);
    layout->addWidget(m_historyStatus);
    layout->addWidget(m_feeFrame);

    m_advancedPaymasterFrame->hide();
    m_paymasterSessionFrame->hide();
    m_paymasterSecondaryActions->hide();
    m_paymasterTechnicalDetails->hide();
    onFeeModeChanged();
}

bool PaymasterSendWidget::paymasterOnlySelected() const
{
    return feeMode() == QStringLiteral("paymaster");
}

bool PaymasterSendWidget::paymasterModeSelected() const
{
    return feeMode() != QStringLiteral("dgb");
}

bool PaymasterSendWidget::providerFirstSelected() const
{
    return hasInvoiceLink() || (m_providerFirstCheck && m_providerFirstCheck->isChecked() &&
        Params().GetChainType() == ChainType::REGTEST && paymasterModeSelected());
}

QString PaymasterSendWidget::relayProfileProblem(bool opening_voucher_invoice) const
{
    using namespace DigiDollar::Paymaster;
    if (!opening_voucher_invoice && !providerFirstSelected()) return {};
    const auto privacy = m_privacyCombo->currentData().toString() == QLatin1String("high")
        ? PrivacyProfile::HIGH : PrivacyProfile::STANDARD;
    std::string error;
    if (!CheckPaymentRelayProfile(privacy, CollaborativeSigningOrder::PROVIDER_FIRST, error)) {
        return ProviderFirstPrivacyWarning();
    }
    return {};
}

QString PaymasterSendWidget::feeMode() const
{
    if (usesRecoveryReturnInputs() || hasInvoiceLink()) return QStringLiteral("paymaster");
    return m_feeModeCombo ? m_feeModeCombo->currentData().toString() : QStringLiteral("dgb");
}

void PaymasterSendWidget::setInvoiceLink(const QString& uri)
{
    if (m_invoiceLink == uri) return;
    m_invoiceLink = uri;
    m_invoiceVoucher.clear();
    m_subtractPaymasterFeeCheck->setChecked(false);
    setComposeInputIntent(ComposeInputIntent::AMOUNT);
    invalidatePaymasterOfferPreview();
    onFeeModeChanged();
}

void PaymasterSendWidget::onFeeModeChanged()
{
    const QString mode = feeMode();
    if (m_dgbFeeRadio && mode == QStringLiteral("dgb")) m_dgbFeeRadio->setChecked(true);
    if (m_autoFeeRadio && mode == QStringLiteral("auto")) m_autoFeeRadio->setChecked(true);
    if (m_paymasterFeeRadio && mode == QStringLiteral("paymaster")) m_paymasterFeeRadio->setChecked(true);
    const bool paymaster_enabled = paymasterModeSelected();
    if (!paymaster_enabled && m_subtractPaymasterFeeCheck) {
        m_subtractPaymasterFeeCheck->setChecked(false);
        setComposeInputIntent(ComposeInputIntent::AMOUNT);
    }
    if (m_subtractPaymasterFeeCheck) {
        m_subtractPaymasterFeeCheck->setVisible(paymaster_enabled);
    }
    m_form.updatePaymasterFormMode(paymaster_enabled);
    if (m_advancedPaymasterButton) m_advancedPaymasterButton->setVisible(paymaster_enabled);
    if (m_clientSafetyFrame) m_clientSafetyFrame->setVisible(paymaster_enabled);
    if (m_advancedPaymasterFrame) {
        m_advancedPaymasterFrame->setVisible(
            paymaster_enabled && m_advancedPaymasterButton->isChecked());
    }
    updateClientSafetyDisplay();
    updateFeeDisplay();
    updatePaymasterFocusMode();
    m_form.updateSendButton();
    updateHistoryWaitState();
}

bool PaymasterSendWidget::historyBlocksPreparation() const
{
    return m_walletModel && preparesPaymasterPayment() &&
        (m_walletModel->digiDollarHistoryRefreshInProgress() ||
         !m_walletModel->digiDollarHistoryRefreshError().isEmpty());
}

void PaymasterSendWidget::updateHistoryWaitState()
{
    if (!m_historyStatus || (m_walletModel && !m_walletModel->isWalletViewSelected())) return;
    const bool waiting = m_walletModel && m_walletModel->digiDollarHistoryRefreshInProgress();
    const bool failed = m_walletModel && !m_walletModel->digiDollarHistoryRefreshError().isEmpty();
    if (waiting && !m_historyWaitStarted.isValid()) {
        m_historyWaitStarted.start();
        m_historyStatusTimer->start();
    } else if (!waiting) {
        m_historyWaitStarted.invalidate();
        m_historyStatusTimer->stop();
    }
    m_send.historyWaiting(waiting);
    // Gate immediately, but do not insert/remove a banner for a fast warm
    // refresh. Retain a visible error/wait banner throughout a retry.
    const bool show_wait = waiting && (m_historyStatus->isVisible() || m_historyWaitStarted.elapsed() >= 500);
    m_historyStatus->setVisible(paymasterModeSelected() && (show_wait || (!waiting && failed)));
    if (waiting || failed) {
        const QString text = waiting
            ? m_send.view().requestId.isEmpty()
                ? DigiDollarSendWidget::tr("Waiting for the full DigiDollar history check on this node. No Paymaster payment has been started. Offers and payment preparation become available automatically when the check finishes; this wait does not consume the payment timeout.")
                : DigiDollarSendWidget::tr("DigiDollar history is being checked on this node. Unsigned Paymaster preparation waits without consuming its timeout. Existing transfers and their protected inputs are kept; this check does not approve or cancel a payment.")
            : DigiDollarSendWidget::tr("The DigiDollar history check could not be completed. New Paymaster preparation remains paused. Check offers again to retry the history check; no new payment has been started.");
        m_historyStatus->setText(text);
        DigiDollarStatus::SetBanner(m_historyStatus, waiting ? DigiDollarStatus::Kind::WAITING : DigiDollarStatus::Kind::ACTION);
        m_historyDeferredRefresh = true;
    }
    m_form.updateSendButton();
    updateOfferCheckControls();
    if (!waiting && !failed && m_historyDeferredRefresh && m_walletModel && !m_send.view().busy) {
        m_historyDeferredRefresh = false;
        refreshClientSafetyStatus();
        if (!m_sessionDiscoveryReady) discoverPersistedPaymasterSessions();
        if (m_send.view().requestId.isEmpty()) {
            pollPaymasterOffers();
        } else if (canContinueActivePaymasterSend()) {
            schedulePaymasterPoll(/*state_changed=*/false);
        }
    }
    if (!waiting && !failed) schedulePaymasterSessionObservation();
}

QString PaymasterSendWidget::friendlyPaymasterSessionStatus() const
{
    if (m_send.view().preparationCancelRequested) {
        return DigiDollarSendWidget::tr("Cancellation requested. Waiting for the current wallet operation to finish, then checking safe unsigned closure. No payment will be approved by this preparation.");
    }
    if (m_send.view().busy) {
        return DigiDollarSendWidget::tr("Core is securely checking the current Paymaster transfer. Please wait.");
    }
    if (!m_send.view().sessionPersisted && m_send.canLeaveObservation()) {
        return DigiDollarSendWidget::tr(
                   "This wallet has no record of request %1. An older backup can omit payments. "
                   "Back to transfers keeps this ID available until you close the wallet. "
                   "Check the original wallet before paying again.")
            .arg(m_send.view().requestId);
    }
    if (!m_send.view().observationAvailable && !m_send.view().requestId.isEmpty()) {
        return DigiDollarSendWidget::tr("Current payment or recovery status is unavailable. The existing transfer remains protected; check its current wallet state before continuing.");
    }
    if (m_send.view().confirmationState == QStringLiteral("payment_confirmed")) {
        return DigiDollarSendWidget::tr("Transfer confirmed. The recipient has received the DigiDollar payment.");
    }
    if (m_send.view().confirmationState == QStringLiteral("recovery_confirmed")) {
        if (m_send.view().recoveryInputs.empty() || !IsCanonicalNonNullPaymasterHash(m_send.view().providerId)) {
            return DigiDollarSendWidget::tr("Cancellation confirmed. The wallet is still checking whether a new payment can safely use the returned funds.");
        }
        return DigiDollarSendWidget::tr("Cancellation confirmed. A new payment to this recipient will spend the returned funds.");
    }
    if (m_send.view().sessionState == QStringLiteral("CONFIRMED") ||
        m_send.view().sessionState == QStringLiteral("CANCELED_SAFE")) {
        return DigiDollarSendWidget::tr("This session is closed. A current payment or recovery confirmation is unavailable.");
    }
    if (m_send.allows(QStringLiteral("resume_provider_signature"))) {
        return DigiDollarSendWidget::tr("Waiting for the Paymaster to sign the approved offer. Publishing the payment requires separate confirmation.");
    }
    if (m_send.view().artifact == QStringLiteral("none") &&
        (m_send.allows(QStringLiteral("publish")) || m_send.allows(QStringLiteral("unlock_to_publish")))) {
        return DigiDollarSendWidget::tr("The Paymaster has signed. You can publish this payment or cancel it.");
    }
    if (m_send.canLeaveObservation() && m_send.view().artifact == QStringLiteral("none")) {
        return DigiDollarSendWidget::tr(
            "Only status checks are available. An earlier payment may still confirm. "
            "Back to transfers keeps this transfer open and any reserved funds protected.");
    }
    if (m_send.view().sessionState == QStringLiteral("AWAITING_USER_SIGNATURE")) {
        if (m_send.view().offerReadyForReview) {
            return DigiDollarSendWidget::tr("The exact offer is ready. Review the provider, recipient amount and fee before authorizing payment.");
        }
        if (canContinueActivePaymasterSend()) {
            return DigiDollarSendWidget::tr("Waiting for the provider's exact offer. Preparation continues automatically; no refresh or payment approval is needed yet.");
        }
        return DigiDollarSendWidget::tr("Preparation is paused. Continue preparation to load and verify the offer. No payment has been authorized.");
    }
    if (m_send.view().recoveryActive && m_send.view().activeRecoveryParams.isArray()) {
        return m_send.view().recoveryAuthorizationCommitment.isEmpty()
            ? DigiDollarSendWidget::tr("Preparing alternative recovery automatically. You will review the exact wallet returns and fees before a recovery transaction is signed.")
            : DigiDollarSendWidget::tr("Completing the exact recovery you authorized. No additional authorization or offer search is needed.");
    }
    if (m_send.view().sessionState == QStringLiteral("PENDING_PROVIDER")) {
        if (m_send.view().allowedActions.contains(QStringLiteral("abandon_unsigned")) &&
            m_send.view().pendingPhase == QStringLiteral("CLIENT_SIGNATURE_LOCAL")) {
            return DigiDollarSendWidget::tr("The payment signature is still in this wallet. Cancel payment releases the reserved funds immediately and without a fee.");
        }
        if (m_send.view().artifact == QStringLiteral("alternative_recovery")) {
            return m_send.view().recoverySigned
                ? DigiDollarSendWidget::tr("The cancellation transaction has been signed. Check which transaction confirms before sending this payment again.")
                : DigiDollarSendWidget::tr("Cancellation is still in preparation. The original payment may still confirm. Check the current status to see which action is available.");
        }
        if (m_send.view().artifact == QStringLiteral("user_psbt") ||
            m_send.view().artifact == QStringLiteral("final_transaction")) {
            return DigiDollarSendWidget::tr("This payment has been signed. If the Paymaster is unavailable, use Cancel payment to prepare a return to this wallet. Wait for confirmed cancellation before sending to this recipient again.");
        }
        return DigiDollarSendWidget::tr("Waiting for the selected provider. Check the current status for available actions.");
    }
    if (m_send.view().sessionState == QStringLiteral("MEMPOOL") ||
        m_send.view().sessionState == QStringLiteral("STEMPOOL")) {
        return DigiDollarSendWidget::tr("The transaction was submitted and is waiting for blockchain confirmation.");
    }
    if (m_send.view().unsignedClosed) {
        return DigiDollarSendWidget::tr("This request is closed. No payment was sent and its reservation was released. You can start a new transfer.");
    }
    if (m_send.view().sessionState == QStringLiteral("FAILED")) {
        if (m_send.view().artifact == QStringLiteral("none")) {
            return DigiDollarSendWidget::tr("This attempt failed before a transaction was signed. Check the protected wallet state; Core will offer only cancellation or provider fallback actions that are still provably safe.");
        }
        if (!m_send.view().artifact.isEmpty()) {
            return DigiDollarSendWidget::tr("The transfer needs recovery attention. A transaction authorization may already exist, so the reserved DigiDollar remains protected.");
        }
        return DigiDollarSendWidget::tr("The transfer needs attention. Check the exact session before choosing a recovery action.");
    }
    if (m_send.view().sessionState == QStringLiteral("CONFLICTED")) {
        return DigiDollarSendWidget::tr("A transaction conflict was detected. Check the protected session before taking further action.");
    }
    if (m_send.view().sessionState == QStringLiteral("CREATED") &&
        m_send.view().sessionPersisted && m_send.view().address.isEmpty()) {
        return DigiDollarSendWidget::tr("Preparation stopped before payment details were saved. Cancel this unsigned request, then prepare the payment again.");
    }
    if (m_send.view().sessionState == QStringLiteral("AWAITING_WALLET_UNLOCK")) {
        return DigiDollarSendWidget::tr("Wallet unlock is required to continue. Use Unlock and continue; a new offer search is not needed.");
    }
    if (m_send.view().sessionState == QStringLiteral("CREATED") ||
        m_send.view().sessionState == QStringLiteral("INPUTS_RESERVED")) {
        if (!canContinueActivePaymasterSend()) {
            if (m_send.allows(QStringLiteral("abandon_unsigned")) && !m_send.allows(QStringLiteral("fallback")) &&
                !m_send.allows(QStringLiteral("resume"))) {
                return DigiDollarSendWidget::tr("Preparation cannot continue with this order. Cancel the unsigned payment before selecting a new offer.");
            }
            return DigiDollarSendWidget::tr("Preparation is paused. Check the current status to see which continuation is safe; refreshing the offer list will not advance this request.");
        }
        if (m_paymasterTransportState == QStringLiteral("waiting_capacity")) {
            return DigiDollarSendWidget::tr("Waiting for a free payment connection. Preparation continues automatically; no new offer search is needed.");
        }
        if (m_paymasterTransportState == QStringLiteral("connecting") ||
            m_paymasterTransportState == QStringLiteral("handshaking")) {
            return DigiDollarSendWidget::tr("Provider found. Establishing the secure connection… This continues automatically; no refresh is needed.");
        }
        return DigiDollarSendWidget::tr("Requesting and verifying the exact provider offer… This continues automatically; no refresh is needed. No service fee has been authorized.");
    }
    return DigiDollarSendWidget::tr("The Paymaster transfer is protected. Check its current wallet state before continuing.");
}

void PaymasterSendWidget::updatePaymasterFocusMode()
{
    // A durable session owns the recipient, amount, inputs, and authorization
    // choices shown here. Keep this view separate from composing an unrelated
    // transfer, including when Core can only refresh an open restored order.
    if (!m_feeChoicesFrame || !m_paymasterSessionFrame) return;
    const bool focus = !m_send.view().requestId.isEmpty();
    // A closed session permits composing another transfer, independently of
    // whether retained artifacts can still prove its outcome.
    const bool completed = m_send.view().observationAvailable && (m_send.view().unsignedClosed ||
        m_send.allows(QStringLiteral("dismiss")) ||
        m_send.view().sessionState == QStringLiteral("CONFIRMED") ||
        m_send.view().sessionState == QStringLiteral("CANCELED_SAFE") ||
        m_send.view().confirmationState == QStringLiteral("payment_confirmed") ||
        m_send.view().confirmationState == QStringLiteral("recovery_confirmed"));
    const auto core_allows = [this](const QString& action) {
        return m_send.view().allowedActionsKnown &&
            m_send.view().allowedActions.contains(action);
    };

    m_feeHeading->setVisible(!focus);
    if (focus) m_persistedPaymasterSessionsFrame->hide();
    m_feeIntroduction->setVisible(!focus);
    m_feeChoicesFrame->setVisible(!focus && !hasInvoiceLink());
    m_feeSummary->setVisible(!focus);
    m_subtractPaymasterFeeCheck->setVisible(!focus && paymasterModeSelected() && !hasInvoiceLink());
    m_advancedPaymasterButton->setVisible(!focus && paymasterModeSelected() && !hasInvoiceLink());
    m_clientSafetyFrame->setVisible(!focus && paymasterModeSelected());
    m_advancedPaymasterFrame->setVisible(
        !focus && paymasterModeSelected() && !hasInvoiceLink() && m_advancedPaymasterButton->isChecked());
    m_paymasterSessionFrame->setVisible(focus);

    m_form.setPaymasterFormFocus(focus);
    if (!focus && usesRecoveryReturnInputs()) {
        m_form.m_coinControlButton->setEnabled(false);
        m_form.m_useAvailableBalanceButton->setEnabled(false);
    }

    updateOfferCheckControls();
    m_cancelPreparationButton->setVisible(focus &&
        (canCancelPaymasterPreparation() || m_send.view().preparationCancelRequested));
    m_cancelPreparationButton->setEnabled(canCancelPaymasterPreparation());
    if (!focus) return;

    m_paymasterTransferValue->setText(
        m_send.view().address.isEmpty()
            ? DigiDollarSendWidget::tr("Recipient and amount are not yet available for this transfer.")
            : DigiDollarSendWidget::tr("%1 to %2").arg(m_form.formatDDAmount(m_send.view().amount),
                                  m_send.view().address));
    m_paymasterNextStepValue->setText(friendlyPaymasterSessionStatus());

    const bool artifact_none = m_send.view().artifact == QStringLiteral("none");
    const bool signed_artifact = m_send.view().artifact == QStringLiteral("user_psbt") ||
                                 m_send.view().artifact == QStringLiteral("final_transaction") ||
                                 m_send.view().artifact == QStringLiteral("alternative_recovery");
    const bool exact_offer_reviewable =
        m_send.view().sessionState == QStringLiteral("AWAITING_USER_SIGNATURE") &&
        m_send.view().offerReadyForReview && artifact_none && core_allows(QStringLiteral("resume"));
    const bool unlock_and_resume =
        m_send.view().sessionState == QStringLiteral("AWAITING_WALLET_UNLOCK") &&
        artifact_none && core_allows(QStringLiteral("resume"));
    const bool preparation_resumable =
        (m_send.view().sessionState == QStringLiteral("CREATED") ||
         m_send.view().sessionState == QStringLiteral("INPUTS_RESERVED") ||
         (m_send.view().sessionState == QStringLiteral("AWAITING_USER_SIGNATURE") && !m_send.view().offerReadyForReview)) &&
        artifact_none && core_allows(QStringLiteral("resume"));
    const bool fallback_state =
        m_send.view().sessionState == QStringLiteral("INPUTS_RESERVED") ||
        m_send.view().sessionState == QStringLiteral("AWAITING_WALLET_UNLOCK") ||
        m_send.view().sessionState == QStringLiteral("AWAITING_USER_SIGNATURE") ||
        m_send.view().sessionState == QStringLiteral("AUTHORIZED");
    const bool fallback_attempt =
        m_send.view().attemptState == QStringLiteral("CANDIDATE") ||
        m_send.view().attemptState == QStringLiteral("QUOTED") ||
        m_send.view().attemptState == QStringLiteral("QUOTE_EXPIRED") ||
        (m_send.view().attemptState == QStringLiteral("REJECTED") &&
         m_send.view().sessionState == QStringLiteral("INPUTS_RESERVED"));
    const bool safe_fallback = m_send.view().sessionPersisted && artifact_none &&
                               fallback_state && fallback_attempt &&
                               core_allows(QStringLiteral("fallback"));
    const bool signed_state_consistent =
        m_send.view().sessionState == QStringLiteral("AUTHORIZED") ||
        m_send.view().sessionState == QStringLiteral("PENDING_PROVIDER") ||
        m_send.view().sessionState == QStringLiteral("STEMPOOL") ||
        m_send.view().sessionState == QStringLiteral("MEMPOOL") ||
        m_send.view().sessionState == QStringLiteral("FAILED") ||
        m_send.view().sessionState == QStringLiteral("CONFLICTED");
    const bool recovery_not_expired =
        m_send.view().recoverySigned || m_send.view().recoveryExpiresAt <= 0 ||
        m_send.view().recoveryExpiresAt > QDateTime::currentSecsSinceEpoch();
    const bool safe_recovery = m_send.view().sessionPersisted && signed_artifact &&
                               signed_state_consistent && !completed &&
                               recovery_not_expired &&
                               (core_allows(QStringLiteral("cancel_to_self")) ||
                                core_allows(QStringLiteral("recover")));
    const bool can_abandon_local = m_send.view().sessionPersisted &&
        m_send.view().sessionState == QStringLiteral("PENDING_PROVIDER") &&
        m_send.view().artifact == QStringLiteral("user_psbt") &&
        m_send.view().pendingPhase == QStringLiteral("CLIENT_SIGNATURE_LOCAL") &&
        !completed && core_allows(QStringLiteral("abandon_unsigned"));
    const bool unlock_to_publish = core_allows(QStringLiteral("unlock_to_publish"));
    const bool ready_to_publish = m_send.view().sessionPersisted && artifact_none && !completed &&
        (core_allows(QStringLiteral("publish")) || unlock_to_publish) &&
        IsCanonicalNonNullPaymasterHash(m_send.view().publicationCommitment);
    const bool provider_pending = m_send.view().sessionPersisted && artifact_none && !completed &&
        core_allows(QStringLiteral("resume_provider_signature"));
    const bool recovered = m_send.view().confirmationState == QStringLiteral("recovery_confirmed");
    const bool replacement_available = !m_send.view().recoveryInputs.empty() &&
        IsCanonicalNonNullPaymasterHash(m_send.view().providerId);
    if (completed && (!recovered || replacement_available)) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::NEW_TRANSFER;
        m_paymasterPrimaryButton->setText(recovered
            ? DigiDollarSendWidget::tr("Choose another Paymaster")
            : DigiDollarSendWidget::tr("Start a new transfer"));
    } else if (can_abandon_local) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::ABANDON;
        m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Cancel payment…"));
    } else if (m_paymasterRecheckRequired) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::REFRESH;
        m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Check current status"));
    } else if (ready_to_publish) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::PUBLISH;
        m_paymasterPrimaryButton->setText(unlock_to_publish
            ? DigiDollarSendWidget::tr("Unlock and publish payment…")
            : DigiDollarSendWidget::tr("Publish payment…"));
    } else if (provider_pending) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::RESUME_PROVIDER_SIGNATURE;
        m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Resume approved signature request"));
    } else if (exact_offer_reviewable) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::REVIEW_OFFER;
        m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Review exact offer"));
    } else if (unlock_and_resume || preparation_resumable) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::RESUME;
        m_paymasterPrimaryButton->setText(
            unlock_and_resume ? DigiDollarSendWidget::tr("Unlock and continue")
                              : DigiDollarSendWidget::tr("Resume preparation"));
    } else if (safe_fallback) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::FALLBACK;
        m_paymasterPrimaryButton->setText(
            m_send.view().attemptState == QStringLiteral("REJECTED")
                ? DigiDollarSendWidget::tr("Check another offer")
                : DigiDollarSendWidget::tr("Try another Paymaster"));
    } else if (m_send.shouldSuggestRecovery(QDateTime::currentSecsSinceEpoch()) && safe_recovery) {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::RECOVER;
        m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Cancel payment and return funds…"));
    } else {
        m_paymasterPrimaryAction = PaymasterPrimaryAction::REFRESH;
        m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Check current status"));
    }

    const bool have_persisted = m_send.view().sessionPersisted;
    const bool unsigned_state_consistent = fallback_state ||
        m_send.view().sessionState == QStringLiteral("CREATED") ||
        m_send.view().sessionState == QStringLiteral("FAILED");
    const bool consistent_artifact_state =
        (artifact_none && unsigned_state_consistent) ||
        (signed_artifact && signed_state_consistent);
    const bool can_retry = have_persisted && signed_artifact &&
        signed_state_consistent && !completed &&
        core_allows(QStringLiteral("retry_same"));
    const bool can_increase_fee = have_persisted && !completed && core_allows(QStringLiteral("replacement_status"));
    const bool no_pending_provider_action =
        m_send.view().pendingPhase.isEmpty() || m_send.view().pendingPhase == QStringLiteral("NONE");
    const bool can_fallback = safe_fallback;
    const bool can_abandon = have_persisted && artifact_none && (unsigned_state_consistent || ready_to_publish || provider_pending) &&
                             no_pending_provider_action && !completed &&
                             core_allows(QStringLiteral("abandon_unsigned"));
    const bool can_recover = safe_recovery;
    const bool can_stop = m_paymasterPollTimer->isActive() &&
                          consistent_artifact_state && !completed;
    m_retrySessionButton->setVisible(can_retry);
    m_increaseFeeSessionButton->setVisible(can_increase_fee);
    m_fallbackSessionButton->setVisible(
        can_fallback && m_paymasterPrimaryAction != PaymasterPrimaryAction::FALLBACK);
    m_abandonSessionButton->setVisible(can_abandon && !canCancelPaymasterPreparation());
    m_leaveObservationButton->setVisible(m_send.canLeaveObservation());
    m_recoverSessionButton->setVisible(
        can_recover && m_paymasterPrimaryAction != PaymasterPrimaryAction::RECOVER);
    m_cancelQuoteButton->setVisible(can_stop);
    const bool have_more = can_retry || can_increase_fee || can_fallback || can_stop;
    m_paymasterMoreButton->setVisible(have_more);
    if (!have_more) {
        m_paymasterMoreButton->setChecked(false);
        m_paymasterSecondaryActions->hide();
    }
    bool primary_allowed{false};
    switch (m_paymasterPrimaryAction) {
    case PaymasterPrimaryAction::PUBLISH:
        primary_allowed = ready_to_publish;
        break;
    case PaymasterPrimaryAction::RESUME_PROVIDER_SIGNATURE:
        primary_allowed = provider_pending && !canContinueActivePaymasterSend();
        if (!primary_allowed) m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Waiting for Paymaster signature…"));
        break;
    case PaymasterPrimaryAction::REFRESH:
        primary_allowed = !m_send.view().allowedActionsKnown ||
            core_allows(QStringLiteral("refresh"));
        break;
    case PaymasterPrimaryAction::RESUME:
    case PaymasterPrimaryAction::REVIEW_OFFER:
        primary_allowed = core_allows(QStringLiteral("resume"));
        break;
    case PaymasterPrimaryAction::FALLBACK:
        primary_allowed = can_fallback;
        break;
    case PaymasterPrimaryAction::ABANDON:
        primary_allowed = can_abandon_local;
        break;
    case PaymasterPrimaryAction::RECOVER:
        primary_allowed = can_recover;
        break;
    case PaymasterPrimaryAction::NEW_TRANSFER:
        primary_allowed = completed;
        break;
    }
    const bool live_recovery = m_send.view().recoveryActive && m_send.view().activeRecoveryParams.isArray();
    m_recoverSessionButton->setEnabled(m_walletModel && !m_send.view().busy && !live_recovery);
    const bool live_preparation = canContinueActivePaymasterSend() && m_send.view().authorizationCommitment.isEmpty();
    if (live_preparation) {
        m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Preparing payment…"));
    }
    if (live_recovery) m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Preparing recovery…"));
    if (m_send.view().preparationCancelRequested) {
        m_paymasterPrimaryButton->setText(DigiDollarSendWidget::tr("Canceling preparation…"));
    }
    // Even starting a new transfer requires a fresh closure observation.
    m_paymasterPrimaryButton->setEnabled(
        m_walletModel && !m_send.view().busy && !m_send.view().preparationCancelRequested &&
        !live_preparation && !live_recovery && primary_allowed);
    applyPaymasterPrivacy();
}

void PaymasterSendWidget::onPaymasterPrimaryAction()
{
    switch (m_paymasterPrimaryAction) {
    case PaymasterPrimaryAction::PUBLISH:
        publishPaymasterSession();
        break;
    case PaymasterPrimaryAction::RESUME_PROVIDER_SIGNATURE:
        if (m_privacy || m_send.view().busy || canContinueActivePaymasterSend()) return;
        refreshPaymasterSessionForAction(QStringLiteral("resume_provider_signature"),
                                         [guard = QPointer<PaymasterSendWidget>(this), commitment = m_send.view().publicationCommitment] {
                                             if (!guard || guard->m_privacy || commitment.isEmpty()) return;
                                             guard->executePaymasterTransfer(guard->m_send.view().address, guard->m_send.view().amountCents,
                                                                             /*allow_unlock=*/false, /*retry_transport=*/true, commitment);
                                         });
        break;
    case PaymasterPrimaryAction::REVIEW_OFFER:
    case PaymasterPrimaryAction::RESUME:
        refreshPaymasterSessionForAction(
            QStringLiteral("resume"),
            [guard = QPointer<PaymasterSendWidget>(this)] {
                if (!guard) return;
                guard->executePaymasterTransfer(
                    guard->m_send.view().address,
                    guard->m_send.view().amountCents,
                    guard->m_send.view().sessionState ==
                        QStringLiteral("AWAITING_WALLET_UNLOCK"), /*retry_transport=*/true);
            });
        break;
    case PaymasterPrimaryAction::FALLBACK:
        fallbackPaymasterSession();
        break;
    case PaymasterPrimaryAction::ABANDON:
        cancelUnsignedPaymasterSession(/*confirm=*/true);
        break;
    case PaymasterPrimaryAction::RECOVER:
        recoverPaymasterSessionToSelf();
        break;
    case PaymasterPrimaryAction::NEW_TRANSFER:
        if (m_send.view().busy || !m_walletModel) return;
        m_closeSessionAfterObservation = true;
        queuePaymasterSessionObservation();
        break;
    case PaymasterPrimaryAction::REFRESH:
        refreshPaymasterSessionState();
        break;
    }
}

void PaymasterSendWidget::publishPaymasterSession()
{
    if (!m_walletModel || m_privacy || m_send.view().busy) return;
    const QString action = m_send.allows(QStringLiteral("unlock_to_publish"))
        ? QStringLiteral("unlock_to_publish") : QStringLiteral("publish");
    refreshPaymasterSessionForAction(action,
        [guard = QPointer<PaymasterSendWidget>(this), action] {
            if (!guard || guard->m_privacy || guard->m_send.view().artifact != QStringLiteral("none")) return;
            const auto token = guard->m_send.replyToken();
            const auto commitment = guard->m_send.view().publicationCommitment;
            guard->setPaymasterBusy(true);
            const auto answer = guard->m_form.showDialog(
                QMessageBox::Question, DigiDollarSendWidget::tr("Publish Paymaster payment"),
                DigiDollarSendWidget::tr("Send to %1\n%2\n\nSign and publish this payment?")
                    .arg(guard->m_send.view().address, guard->m_paymasterCostValue->text()),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
            if (!guard || !guard->m_send.accepts(token) || !guard->m_walletModel) return;
            if (answer != QMessageBox::Yes || guard->m_privacy ||
                !guard->m_send.allows(action) ||
                commitment != guard->m_send.view().publicationCommitment) {
                guard->setPaymasterBusy(false);
                return;
            }
            guard->stopPaymasterPolling();
            UniValue lookup{UniValue::VOBJ};
            lookup.pushKV("request_id", guard->m_send.view().requestId.toStdString());
            UniValue options{UniValue::VOBJ};
            options.pushKV("authorization_commitment", commitment.toStdString());
            UniValue params{UniValue::VARR};
            params.push_back(std::move(lookup));
            params.push_back("publish");
            params.push_back(std::move(options));
            // Hold the temporary unlock only for publication. Core rechecks
            // the actual publish action and commitment under the wallet lock.
            guard->executePaymasterRpcAsync("resolvepaymastersession", std::move(params),
                [guard](UniValue result, QString error) {
                    if (!guard) return;
                    if (error == QStringLiteral("PAYMASTER_WALLET_UNLOCK_CANCELLED")) {
                        guard->setPaymasterBusy(false);
                        guard->refreshPaymasterSessionState();
                        return;
                    }
                    if (error.isEmpty() && guard->updatePaymasterSessionView(result, &error)) {
                        const auto completion_token = guard->m_send.replyToken();
                        const bool complete = guard->handleAuthoritativePaymasterCompletion(result);
                        if (!guard || !guard->m_send.accepts(completion_token)) return;
                        guard->setPaymasterBusy(false);
                        if (!complete) guard->schedulePaymasterPoll(/*state_changed=*/true);
                        return;
                    }
                    guard->m_send.observationFailed();
                    guard->setPaymasterBusy(false);
                    guard->showPaymasterWarning(DigiDollarSendWidget::tr("Paymaster publication status unavailable"),
                        DigiDollarSendWidget::tr("Check the payment status before trying again.\n\nTechnical details: %1").arg(error));
                }, /*needs_unlock=*/true);
        });
}

void PaymasterSendWidget::clearCompletedPaymasterSession()
{
    const bool recovered = m_send.view().confirmationState == QStringLiteral("recovery_confirmed");
    const QString recipient = m_send.view().address;
    const CAmount amount = m_send.view().amountCents;
    const QString privacy = m_send.view().sessionPrivacy;
    const QString previous_provider = m_send.view().providerId;
    const UniValue return_inputs = m_send.view().recoveryInputs;
    if (recovered && (return_inputs.empty() || !IsCanonicalNonNullPaymasterHash(previous_provider))) return;
    if (!m_send.clearAfterClosure()) return;
    m_providerFirstReplacement.reset();
    m_replacementInputs = recovered ? return_inputs : UniValue{UniValue::VARR};
    m_replacedProvider = recovered ? previous_provider : QString{};
    stopPaymasterPolling();
    m_composeInputIntent = ComposeInputIntent::AMOUNT;
    if (m_subtractPaymasterFeeCheck) m_subtractPaymasterFeeCheck->setChecked(false);
    m_paymasterMoreButton->setChecked(false);
    m_paymasterTechnicalButton->setChecked(false);
    m_paymasterStateValue->setText(DigiDollarSendWidget::tr("No active session"));
    m_paymasterIdentityValue->setText(DigiDollarSendWidget::tr("Provider not selected yet"));
    m_paymasterCostValue->setText(DigiDollarSendWidget::tr("No service fee authorized yet"));
    m_paymasterExpiryValue->setText(DigiDollarSendWidget::tr("—"));
    m_form.clearInputFields();
    const bool retry_draft = recovered && !recipient.isEmpty() && amount > 0;
    if (retry_draft) {
        const int privacy_index = m_privacyCombo->findData(privacy);
        if (privacy_index >= 0) m_privacyCombo->setCurrentIndex(privacy_index);
        m_paymasterFeeRadio->setChecked(true);
        m_form.m_addressEdit->setText(recipient);
        m_form.m_amountEdit->setText(QString::number(amount / 100.0, 'f', 2));
    }
    // Completion may already have cleared the fields while the durable session
    // still suppressed offer invalidation. Discard that previous offer too.
    invalidatePaymasterOfferPreview();
    if (retry_draft) {
        setOfferCheckStatus(OfferCheckState::NOT_CHECKED,
                            DigiDollarSendWidget::tr("Check offers to choose another Paymaster."));
    } else {
        setOfferCheckStatus(OfferCheckState::NEEDS_AMOUNT,
                            DigiDollarSendWidget::tr("Enter a valid $DD amount, then check offers."));
    }
    updateFeeDisplay();
    updatePaymasterFocusMode();
    m_form.updateSendButton();
    if (m_sessionChooserActive) discoverPersistedPaymasterSessions();
}

void PaymasterSendWidget::showPaymasterExplanation()
{
    QMessageBox::information(
        this, DigiDollarSendWidget::tr("What is a Paymaster?"),
        DigiDollarSendWidget::tr("A Paymaster is an independent provider that supplies the DGB needed for "
           "the DigiByte network fee.\n\n"
           "• User-paid offer: you pay an additional service fee in $DD.\n"
           "• Sponsored offer: the provider pays the network fee and charges no $DD service fee.\n\n"
           "The provider never receives your wallet keys. Your wallet reconstructs and checks "
           "the complete transaction locally, and you see the exact provider and service fee "
           "again before your wallet signs.\n\n"
           "A provider necessarily receives the payment details needed to participate. "
           "Paymaster transport improves pseudonymity but does not provide complete anonymity."));
}

void PaymasterSendWidget::configureClientSafetyPolicy()
{
    if (!m_walletModel) {
        m_form.showWarning(DigiDollarSendWidget::tr("Paymaster service-fee limits"),
                    DigiDollarSendWidget::tr("Select an available wallet before configuring its limits."));
        return;
    }

    if (m_send.view().busy || m_privacy) return;
    const uint64_t wallet_generation = m_send.view().walletGeneration;
    QDialog dialog(this);
    const QPointer<PaymasterSendWidget> lifetime{this};
    // This is a DigiDollar-owned dialog, so give the shared theme a stable
    // selector instead of inheriting the application's blue default dialog
    // palette. The selector also scopes visible spin-box arrows to this modal.
    dialog.setObjectName(QStringLiteral("digiDollarClientSafetyDialog"));
    dialog.setWindowTitle(DigiDollarSendWidget::tr("Set Paymaster service-fee limits"));
    dialog.setMinimumWidth(520);
    auto* layout = new QVBoxLayout(&dialog);
    auto* explanation = new QLabel(DigiDollarSendWidget::tr(
        "These wallet-local limits protect your $DD. A Paymaster offer can never charge more "
        "than the lower of these limits and the limit selected for the transfer. Limits are "
        "not shared with providers. The percentage uses the actual rounded fee divided by the amount received. Zero permits only free offers."), &dialog);
    explanation->setWordWrap(true);
    layout->addWidget(explanation);

    auto* form = new QFormLayout();
    auto* per_transfer = new PaymasterAmountSpinBox(&dialog);
    per_transfer->setObjectName("clientSafetyPerTransferDialog");
    per_transfer->setRange(0, 10000000);
    per_transfer->setValue(static_cast<int>(m_clientSafetyMaximumPerTransaction));
    auto* per_day = new PaymasterAmountSpinBox(&dialog);
    per_day->setObjectName("clientSafetyPerDayDialog");
    per_day->setRange(0, 10000000);
    per_day->setValue(static_cast<int>(m_clientSafetyMaximumPerDay));
    auto* percentage = new QDoubleSpinBox(&dialog);
    percentage->setObjectName("clientSafetyPercentDialog");
    percentage->setLocale(QLocale::c());
    percentage->setRange(0, 100);
    percentage->setDecimals(2);
    percentage->setSingleStep(0.1);
    percentage->setSuffix(QStringLiteral(" %"));
    percentage->setValue(m_clientSafetyMaximumBps < 0 ? 1.0 : m_clientSafetyMaximumBps / 100.0);
    form->addRow(DigiDollarSendWidget::tr("Maximum effective service fee:"), percentage);
    form->addRow(DigiDollarSendWidget::tr("Maximum per transfer:"), per_transfer);
    form->addRow(DigiDollarSendWidget::tr("Maximum in a rolling day:"), per_day);
    layout->addLayout(form);

    auto* recommendation = new QLabel(
        DigiDollarSendWidget::tr("Recommended starting values: 1.00 DD per transfer and "
           "10.00 DD per rolling day, with a 1% effective fee ceiling. This allows a 0.01 DD fee on 1.00 DD received. Changes take effect only after saving."), &dialog);
    recommendation->setWordWrap(true);
    layout->addWidget(recommendation);
    auto* restore = new QPushButton(DigiDollarSendWidget::tr("Restore recommended limits"), &dialog);
    restore->setObjectName(QStringLiteral("clientSafetyRestoreDefaultsButton"));
    connect(restore, &QPushButton::clicked, &dialog, [per_transfer, per_day, percentage] {
        percentage->setValue(1.0);
        per_transfer->setValue(100);
        per_day->setValue(1000);
    });
    layout->addWidget(restore);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dialog);
    buttons->setObjectName(QStringLiteral("clientSafetyDialogButtons"));
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    setPaymasterBusy(true);
    const auto answer = dialog.exec();
    if (!lifetime || wallet_generation != m_send.view().walletGeneration || !m_walletModel) return;
    setPaymasterBusy(false);
    if (answer != QDialog::Accepted || m_privacy) return;
    if (per_day->value() < per_transfer->value()) {
        m_form.showWarning(DigiDollarSendWidget::tr("Invalid Paymaster service-fee limits"),
                    DigiDollarSendWidget::tr("The rolling-day limit must be at least as large as the per-transfer limit."));
        return;
    }

    // Invalidate a status read that may still contain the policy from before
    // this edit. The exact write acknowledgement below remains authoritative
    // until its own follow-up refresh completes.
    ++m_clientSafetyRefreshGeneration;
    UniValue policy{UniValue::VOBJ};
    const qint64 requested_per_transaction = per_transfer->value();
    const qint64 requested_per_day = per_day->value();
    const qint64 requested_bps = qRound64(percentage->value() * 100);
    policy.pushKV("maximum_service_fee_bps", requested_bps);
    policy.pushKV("maximum_service_fee_per_transaction_cents",
                  requested_per_transaction);
    policy.pushKV("maximum_service_fee_per_day_cents", requested_per_day);
    UniValue params{UniValue::VARR};
    params.push_back(std::move(policy));
    m_configureClientSafetyButton->setEnabled(false);
    m_clientSafetyStatus->setText(DigiDollarSendWidget::tr("Saving wallet-local Paymaster service-fee limits…"));
    QPointer<PaymasterSendWidget> guard{this};
    WalletModel* requested_model = m_walletModel;
    executePaymasterRpcAsync("setpaymasterclientsafetypolicy", std::move(params),
        [guard, requested_model, requested_per_transaction,
         requested_per_day, requested_bps](UniValue result, QString error) {
            if (!guard || guard->m_walletModel != requested_model) return;
            guard->m_configureClientSafetyButton->setEnabled(true);
            if (!error.isEmpty()) {
                guard->m_clientSafetyStatusKnown = true;
                guard->m_clientSafetyConfigured = false;
                guard->m_clientSafetyError = error;
                guard->updateClientSafetyDisplay();
                if (!guard->showPaymasterWarning(DigiDollarSendWidget::tr("Paymaster service-fee limits"),
                                         ClientSafetyPolicyErrorMessage(error))) return;
                return;
            }
            qint64 persisted_per_transaction{0};
            qint64 persisted_per_day{0};
            qint64 persisted_bps{-1};
            if (!DecodeClientSafetyPolicy(
                    result, persisted_per_transaction, persisted_per_day, persisted_bps) ||
                persisted_bps != requested_bps ||
                persisted_per_transaction != requested_per_transaction ||
                persisted_per_day != requested_per_day) {
                const QString malformed = DigiDollarSendWidget::tr(
                    "Core did not confirm the exact wallet-local Paymaster service-fee limits. The controls remain fail-closed until status is refreshed.");
                guard->m_clientSafetyStatusKnown = true;
                guard->m_clientSafetyConfigured = false;
                guard->m_clientSafetyError = malformed;
                guard->updateClientSafetyDisplay();
                if (!guard->showPaymasterWarning(
                    DigiDollarSendWidget::tr("Paymaster service-fee limits"), malformed)) return;
                return;
            }
            guard->m_clientSafetyMaximumPerTransaction =
                persisted_per_transaction;
            guard->m_clientSafetyMaximumPerDay = persisted_per_day;
            guard->m_clientSafetyMaximumBps = persisted_bps;
            guard->invalidatePaymasterOfferPreview();
            guard->m_clientSafetyStatusKnown = true;
            guard->m_clientSafetyConfigured = true;
            guard->m_clientSafetyError.clear();
            if (guard->m_feeCapSpin->value() > guard->m_clientSafetyMaximumPerTransaction) {
                guard->m_feeCapSpin->setValue(
                    static_cast<int>(guard->m_clientSafetyMaximumPerTransaction));
            }
            guard->refreshClientSafetyStatus();
        });
}

void PaymasterSendWidget::refreshClientSafetyStatus()
{
    if (m_walletModel && !m_walletModel->isWalletViewSelected()) return;
    if (m_walletModel && m_walletModel->digiDollarHistoryRefreshInProgress()) {
        m_historyDeferredRefresh = true;
        return;
    }
    if (!m_walletModel) {
        m_clientSafetyStatusKnown = false;
        m_clientSafetyConfigured = false;
        updateClientSafetyDisplay();
        return;
    }
    m_clientSafetyStatusKnown = false;
    m_clientSafetyError.clear();
    updateClientSafetyDisplay();
    QPointer<PaymasterSendWidget> guard{this};
    WalletModel* requested_model = m_walletModel;
    const uint64_t refresh_generation = ++m_clientSafetyRefreshGeneration;
    executePaymasterRpcAsync("getpaymasterclientsafetystatus", UniValue{UniValue::VARR},
        [guard, requested_model, refresh_generation](UniValue result,
                                                      QString error) {
            if (!guard || guard->m_walletModel != requested_model ||
                guard->m_clientSafetyRefreshGeneration !=
                    refresh_generation) {
                return;
            }
            bool configured{false};
            qint64 maximum_per_transaction{0};
            qint64 maximum_per_day{0};
            qint64 maximum_bps{-1};
            qint64 active_reservations{0};
            qint64 reserved_cents{0};
            qint64 spent_cents{0};
            qint64 available_cents{0};
            if (error.isEmpty() &&
                !DecodeClientSafetyStatus(
                    result, configured, maximum_per_transaction,
                    maximum_per_day, maximum_bps, active_reservations, reserved_cents,
                    spent_cents, available_cents)) {
                error = DigiDollarSendWidget::tr(
                    "Core returned an incomplete Paymaster client-safety status. No provider fee is authorized until a complete refresh succeeds.");
            }
            guard->m_clientSafetyStatusKnown = true;
            guard->m_clientSafetyConfigured = error.isEmpty() && configured;
            guard->m_clientSafetyError = error;
            if (guard->m_clientSafetyConfigured) {
                if (guard->m_clientSafetyMaximumBps != maximum_bps ||
                    guard->m_clientSafetyMaximumPerTransaction != maximum_per_transaction ||
                    guard->m_clientSafetyMaximumPerDay != maximum_per_day ||
                    guard->m_clientSafetyAvailableTodayCents != available_cents) {
                    guard->invalidatePaymasterOfferPreview();
                }
                guard->m_clientSafetyMaximumPerTransaction =
                    maximum_per_transaction;
                guard->m_clientSafetyMaximumPerDay = maximum_per_day;
                guard->m_clientSafetyMaximumBps = maximum_bps;
                guard->m_clientSafetyActiveReservations = active_reservations;
                guard->m_clientSafetyReservedCents = reserved_cents;
                guard->m_clientSafetySpentTodayCents = spent_cents;
                guard->m_clientSafetyAvailableTodayCents = available_cents;
                if (guard->m_feeCapSpin->value() > guard->m_clientSafetyMaximumPerTransaction) {
                    guard->m_feeCapSpin->setValue(
                        static_cast<int>(guard->m_clientSafetyMaximumPerTransaction));
                }
            }
            guard->updateClientSafetyDisplay();
            guard->updateFeeDisplay();
            guard->m_form.updateSendButton();
        });
}

void PaymasterSendWidget::updateClientSafetyDisplay()
{
    if (!m_clientSafetyStatus || !m_configureClientSafetyButton) return;
    m_configureClientSafetyButton->setEnabled(m_walletModel && !m_send.view().busy);
    m_clientSafetyStatus->setToolTip(QString());
    if (!m_walletModel) {
        DigiDollarStatus::SetBanner(m_clientSafetyFrame, DigiDollarStatus::Kind::INFO);
        m_clientSafetyStatus->setText(
            DigiDollarSendWidget::tr("ℹ Select a wallet to check its Paymaster service-fee limits."));
        if (m_clientSafetyDetails) m_clientSafetyDetails->setText(DigiDollarSendWidget::tr("No wallet selected."));
    } else if (!m_clientSafetyStatusKnown) {
        DigiDollarStatus::SetBanner(m_clientSafetyFrame, DigiDollarStatus::Kind::WAITING);
        m_clientSafetyStatus->setText(
            DigiDollarSendWidget::tr("… Checking this wallet's Paymaster service-fee limits…"));
        if (m_clientSafetyDetails) m_clientSafetyDetails->setText(DigiDollarSendWidget::tr("Loading wallet protection details…"));
    } else if (!m_clientSafetyError.isEmpty()) {
        DigiDollarStatus::SetBanner(m_clientSafetyFrame, DigiDollarStatus::Kind::ERR);
        m_clientSafetyStatus->setText(DigiDollarSendWidget::tr(
            "✕ Paymaster unavailable · wallet protection could not be read. "
            "Open Advanced Paymaster settings for technical details."));
        m_clientSafetyStatus->setToolTip(m_clientSafetyError);
        if (m_clientSafetyDetails) m_clientSafetyDetails->setText(m_clientSafetyError);
    } else if (!m_clientSafetyConfigured) {
        DigiDollarStatus::SetBanner(m_clientSafetyFrame, DigiDollarStatus::Kind::ACTION);
        m_clientSafetyStatus->setText(DigiDollarSendWidget::tr(
            "! Action required · Set wallet-local Paymaster service-fee limits before sending. "
            "They cap how much $DD a provider may charge."));
        if (m_clientSafetyDetails) m_clientSafetyDetails->setText(DigiDollarSendWidget::tr("No wallet-local Paymaster limits are saved."));
    } else {
        DigiDollarStatus::SetBanner(m_clientSafetyFrame, DigiDollarStatus::Kind::SUCCESS);
        m_clientSafetyStatus->setText(DigiDollarSendWidget::tr(
            "✓ Service-fee limits: %1 per payment · %2 per rolling 24 h")
            .arg(formatCents(m_clientSafetyMaximumPerTransaction),
                 formatCents(m_clientSafetyMaximumPerDay)));
        const QString percentage = m_clientSafetyMaximumBps < 0
            ? DigiDollarSendWidget::tr("Percentage limit not configured; review service-fee limits.")
            : DigiDollarSendWidget::tr("Maximum effective fee: %1% of the amount received.").arg(QString::number(m_clientSafetyMaximumBps / 100.0, 'f', 2));
        m_clientSafetyStatus->setText(m_clientSafetyStatus->text() + QStringLiteral(" · ") + percentage);
        if (m_clientSafetyMaximumBps < 0) DigiDollarStatus::SetBanner(m_clientSafetyFrame, DigiDollarStatus::Kind::ACTION);
        m_clientSafetyStatus->setToolTip(DigiDollarSendWidget::tr(
            "Available today: %1\nReserved: %2 in %3 session(s)\nSpent today: %4\n"
            "The transfer-specific limit can only reduce these wallet limits.")
            .arg(formatCents(m_clientSafetyAvailableTodayCents),
                 formatCents(m_clientSafetyReservedCents))
            .arg(m_clientSafetyActiveReservations)
            .arg(formatCents(m_clientSafetySpentTodayCents)));
        if (m_clientSafetyDetails) {
            m_clientSafetyDetails->setText(DigiDollarSendWidget::tr(
                "Available today: %1 · reserved: %2 in %3 session(s) · spent today: %4. "
                "The transfer-specific limit below can only reduce these wallet limits.")
                .arg(formatCents(m_clientSafetyAvailableTodayCents),
                     formatCents(m_clientSafetyReservedCents))
                .arg(m_clientSafetyActiveReservations)
                .arg(formatCents(m_clientSafetySpentTodayCents)));
        }
    }
    m_clientSafetyFrame->setAccessibleDescription(m_clientSafetyStatus->text());
    // Pending/failed policy reads must immediately withdraw the old readiness
    // indication, including before an asynchronous refresh returns.
    updateOfferCheckControls();
    m_form.updateSendButton();
}

void PaymasterSendWidget::setPaymasterBusy(bool busy)
{
    if (!busy && m_offerCheckFrame) m_offerCheckFrame->setProperty("refreshPending", false);
    if (busy && m_paymasterPollTimer) {
        // A mutation or user-confirmation sequence owns the session while it
        // is busy. Pause the single-shot poll without resetting its backoff;
        // the result handler will explicitly reschedule when appropriate.
        m_paymasterPollTimer->stop();
    }
    m_send.setBusy(busy);
    m_form.updateSendButton();
    const bool idle_with_wallet = !busy && m_walletModel;
    updateOfferCheckControls();
    updateClientSafetyDisplay();
    const bool have_persisted_session =
        !m_send.view().requestId.isEmpty() && m_send.view().sessionPersisted;
    m_retrySessionButton->setEnabled(idle_with_wallet &&
                                     have_persisted_session);
    m_increaseFeeSessionButton->setEnabled(idle_with_wallet && have_persisted_session);
    m_fallbackSessionButton->setEnabled(idle_with_wallet &&
                                        have_persisted_session);
    m_recoverSessionButton->setEnabled(idle_with_wallet &&
                                       have_persisted_session);
    m_abandonSessionButton->setEnabled(idle_with_wallet &&
                                       have_persisted_session);
    m_cancelQuoteButton->setEnabled(idle_with_wallet &&
                                    have_persisted_session);
    m_paymasterPrimaryButton->setEnabled(idle_with_wallet);
    updatePaymasterFocusMode();
    if (!busy && m_historyDeferredRefresh && m_walletModel &&
        !m_walletModel->digiDollarHistoryRefreshInProgress() &&
        m_walletModel->digiDollarHistoryRefreshError().isEmpty()) {
        QTimer::singleShot(0, this, [this] { updateHistoryWaitState(); });
    }
    if (!busy) schedulePaymasterSessionObservation();
}

void PaymasterSendWidget::reportPaymasterOperationNotStarted(
    const QString& reason)
{
    if (m_paymasterStateValue) {
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Paymaster operation not started: %1").arg(reason));
    }
    applyPaymasterPrivacy();
}

void PaymasterSendWidget::discoverPersistedPaymasterSessions(bool user_requested)
{
    if (!m_walletModel || !m_walletModel->isWalletViewSelected() || !m_send.view().requestId.isEmpty() || m_sessionDiscoveryPending) return;
    m_sessionDiscoveryReady = false;
    if (m_walletModel->digiDollarHistoryRefreshInProgress()) {
        m_historyDeferredRefresh = true;
        return;
    }
    m_sessionDiscoveryPending = true;
    m_persistedPaymasterSessions->clear();
    m_persistedPaymasterSessions->hide();
    m_persistedPaymasterSessionsFrame->show();
    m_persistedSessionsStatus->setText(DigiDollarSendWidget::tr("Checking saved Paymaster transfers…"));
    m_sessionDiscoveryError->clear();
    m_sessionDiscoveryError->hide();
    m_sessionDiscoveryProgress->show();
    DigiDollarStatus::SetBanner(m_persistedPaymasterSessionsFrame, DigiDollarStatus::Kind::WAITING);
    m_loadPersistedPaymasterSessionButton->setText(DigiDollarSendWidget::tr("Loading transfers…"));
    m_loadPersistedPaymasterSessionButton->show();
    m_loadPersistedPaymasterSessionButton->setEnabled(false);
    m_form.updateSendButton();

    requestPersistedPaymasterSessionPage(user_requested, {},
        std::make_shared<UniValue>(UniValue::VARR), m_send.view().walletGeneration);
}

void PaymasterSendWidget::requestPersistedPaymasterSessionPage(bool user_requested, std::string cursor,
    std::shared_ptr<UniValue> collected, uint64_t wallet_generation)
{
    if (!m_walletModel || m_send.view().walletGeneration != wallet_generation) return;
    m_sessionDiscoveryPending = true;
    UniValue options{UniValue::VOBJ};
    options.pushKV("active_only", true);
    // Limits bound scanned rows, including provider/inactive history. Continue
    // through empty pages without presenting an incomplete active-session set.
    options.pushKV("limit", 100);
    if (!cursor.empty()) options.pushKV("cursor", cursor);
    UniValue params{UniValue::VARR};
    params.push_back(std::move(options));
    executePaymasterRpcAsync(
        "listdigidollarsendsessions", std::move(params),
        [guard = QPointer<PaymasterSendWidget>(this), user_requested, cursor, collected, wallet_generation](
            UniValue result, QString error) {
            if (!guard || guard->m_send.view().walletGeneration != wallet_generation) return;
            guard->m_sessionDiscoveryPending = false;
            guard->m_sessionDiscoveryProgress->hide();
            const auto failed = [&](const QString& detail, bool reservation_conflict = false) {
                guard->m_send.observationFailed();
                guard->updatePaymasterFocusMode();
                guard->m_loadPersistedPaymasterSessionButton->setText(DigiDollarSendWidget::tr("Retry loading transfers"));
                guard->m_persistedSessionsStatus->setText(DigiDollarSendWidget::tr("Saved transfers could not be read completely. New Paymaster payments remain paused."));
                const QString guidance = reservation_conflict
                    ? DigiDollarSendWidget::tr("Core found a conflict between a saved transfer and an input reservation. Retrying the same data will not fix it. Keep the saved transfers for diagnosis; do not manually release their inputs.")
                    : DigiDollarSendWidget::tr("Loading failed. Retry once the cause below is resolved; no payment was started by this check.");
                const QString message = guidance + QStringLiteral("\n\n") + DigiDollarSendWidget::tr("Technical details: %1").arg(detail.left(2048));
                guard->m_sessionDiscoveryError->setText(message);
                guard->m_sessionDiscoveryError->show();
                DigiDollarStatus::SetBanner(guard->m_persistedPaymasterSessionsFrame, DigiDollarStatus::Kind::ERR);
                guard->applyPaymasterPrivacy();
                guard->m_form.updateSendButton();
                // Automatic startup checks stay inline. An explicit retry must
                // report a repeated failure even when the RPC finishes instantly.
                if (user_requested && !guard->m_privacy) {
                    if (!guard->showPaymasterWarning(DigiDollarSendWidget::tr("Saved transfers unavailable"), message)) return;
                }
            };
            if (!error.isEmpty()) {
                failed(error, error.contains(QStringLiteral("PAYMASTER_RESERVATION_SESSION_CONFLICT")));
                return;
            }
            if (!result.isObject() || !result.find_value("active_only").isBool() ||
                !result.find_value("active_only").get_bool() || !result.find_value("sessions").isArray()) {
                failed(QStringLiteral("PAYMASTER_SESSION_LIST_INVALID_RESPONSE"));
                return;
            }
            const UniValue& page = result.find_value("sessions");
            const UniValue& next_cursor = result.find_value("next_cursor");
            qint64 count{0};
            if (!ReadInt64(result, "count", count) || count < 0 ||
                count != static_cast<qint64>(page.size()) || page.size() > 100 ||
                (!next_cursor.isNull() && !next_cursor.isStr()) ||
                (next_cursor.isStr() && (!DigiDollar::Paymaster::IsCanonicalRequestId(next_cursor.get_str()) ||
                                        next_cursor.get_str() <= cursor))) {
                failed(QStringLiteral("PAYMASTER_SESSION_LIST_INVALID_COUNT_OR_CURSOR"));
                return;
            }
            for (const auto& entry : page.getValues()) collected->push_back(entry);
            if (collected->size() > 100) {
                failed(DigiDollarSendWidget::tr("More saved transfers exist than this view can load. Inspect the remaining pages with listdigidollarsendsessions in the RPC console."));
                return;
            }
            if (next_cursor.isStr()) {
                guard->m_sessionDiscoveryProgress->show();
                guard->requestPersistedPaymasterSessionPage(user_requested, next_cursor.get_str(), collected, wallet_generation);
                return;
            }
            const UniValue& sessions = *collected;

            struct ListedSession {
                QString request_id;
                QString state;
                qint64 amount_cents{-1};
            };
            std::vector<ListedSession> decoded;
            decoded.reserve(sessions.size());
            QStringList request_ids;
            bool have_batches{false};
            for (const UniValue& session : sessions.getValues()) {
                if (!session.isObject()) {
                    failed(QStringLiteral("PAYMASTER_SESSION_LIST_INVALID_ENTRY"));
                    return;
                }
                const UniValue& request = session.find_value("request_id");
                const UniValue& session_id = session.find_value("session_id");
                const UniValue& state = session.find_value("session_state");
                if (!request.isStr() || !session_id.isStr() ||
                    !state.isStr()) {
                    failed(QStringLiteral("PAYMASTER_SESSION_LIST_INVALID_ENTRY"));
                    return;
                }
                ListedSession entry;
                entry.request_id = QString::fromStdString(request.get_str());
                entry.state = QString::fromStdString(state.get_str());
                const QString session_hash =
                    QString::fromStdString(session_id.get_str());
                if (!DigiDollar::Paymaster::IsCanonicalRequestId(
                        entry.request_id.toStdString()) ||
                    !IsCanonicalNonNullPaymasterHash(session_hash) ||
                    !IsKnownSessionState(entry.state) ||
                    request_ids.contains(entry.request_id)) {
                    failed(QStringLiteral("PAYMASTER_SESSION_LIST_INVALID_ENTRY"));
                    return;
                }
                request_ids.push_back(entry.request_id);
                const UniValue& amount =
                    session.find_value("requested_amount_cents");
                if (!amount.isNull() &&
                    (!ReadInt64(session, "requested_amount_cents",
                                entry.amount_cents) ||
                     entry.amount_cents <= 0 ||
                     entry.amount_cents >
                         DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS)) {
                    failed(QStringLiteral("PAYMASTER_SESSION_LIST_INVALID_ENTRY"));
                    return;
                }
                if (session.exists("is_batch") && !session.find_value("is_batch").isBool()) {
                    failed(QStringLiteral("PAYMASTER_SESSION_LIST_INVALID_ENTRY"));
                    return;
                }
                // This form can only restore single-recipient orders. Keep
                // batch reservations in Core and leave ordinary DD available.
                if (session.find_value("is_batch").isTrue()) {
                    have_batches = true;
                } else {
                    decoded.push_back(std::move(entry));
                }
            }

            // Reconcile local lookup keys only after validating the complete
            // list. A missing row on an active-only page never proves absence.
            for (const auto& id : request_ids)
                guard->m_unverifiedRequestIds.removeAll(id);
            const bool have_unverified = !guard->m_unverifiedRequestIds.isEmpty();
            guard->m_sessionDiscoveryReady = true;
            guard->m_sessionDiscoveryError->clear();
            guard->m_sessionDiscoveryError->hide();
            DigiDollarStatus::SetBanner(guard->m_persistedPaymasterSessionsFrame, DigiDollarStatus::Kind::INFO);
            guard->m_persistedPaymasterSessionsFrame->hide();
            guard->m_form.updateSendButton();
            if (decoded.empty() && !have_batches && !have_unverified) {
                guard->m_sessionChooserActive = false;
                return;
            }
            // After leaving a selected transfer, keep the remaining entries
            // accessible without replacing the user's retained draft.
            if (decoded.size() == 1 && !have_batches && !have_unverified && !guard->m_sessionChooserActive) {
                guard->activatePersistedPaymasterSession(
                    decoded.front().request_id);
                return;
            }

            guard->m_sessionChooserActive = true;
            QString status = have_batches ? DigiDollarSendWidget::tr("Saved batch payments remain protected. Manage them by RPC using listdigidollarsendsessions. Only single payments can be reviewed here.") : DigiDollarSendWidget::tr("Saved transfers remain protected and may still confirm. Check their status before paying again.");
            if (have_unverified) {
                if (!have_batches && decoded.empty()) status.clear();
                if (!status.isEmpty()) status += QLatin1Char('\n');
                status += DigiDollarSendWidget::tr("Unverified request IDs are kept here until you close the wallet. Check the original wallet before paying again.");
            }
            guard->m_persistedSessionsStatus->setText(status);
            guard->m_loadPersistedPaymasterSessionButton->setText(DigiDollarSendWidget::tr("Review selected transfer"));
            guard->m_loadPersistedPaymasterSessionButton->setVisible(!decoded.empty() || have_unverified);
            guard->m_persistedPaymasterSessions->setVisible(!decoded.empty() || have_unverified);
            guard->m_persistedPaymasterSessions->clear();
            for (const ListedSession& entry : decoded) {
                const QString amount = entry.amount_cents > 0 ? guard->formatCents(entry.amount_cents) : DigiDollarSendWidget::tr("amount unavailable");
                guard->m_persistedPaymasterSessions->addItem(
                    DigiDollarSendWidget::tr("%1 · %2 · request %3…%4")
                        .arg(entry.state, amount, entry.request_id.left(8), entry.request_id.right(8)),
                    entry.request_id);
            }
            for (const auto& id : guard->m_unverifiedRequestIds) {
                guard->m_persistedPaymasterSessions->addItem(DigiDollarSendWidget::tr("Unverified request %1").arg(id), id);
            }
            guard->m_persistedPaymasterSessionsFrame->show();
            guard->applyPaymasterPrivacy();
        });
}

void PaymasterSendWidget::loadSelectedPersistedPaymasterSession()
{
    if (!m_sessionDiscoveryReady) {
        discoverPersistedPaymasterSessions(/*user_requested=*/true);
        return;
    }
    if (!m_walletModel || m_send.view().busy ||
        m_persistedPaymasterSessions->currentIndex() < 0) {
        reportPaymasterOperationNotStarted(
            !m_walletModel ? DigiDollarSendWidget::tr("wallet is no longer available") :
            m_send.view().busy ? DigiDollarSendWidget::tr("another Paymaster operation is still active") :
                              DigiDollarSendWidget::tr("no persisted transfer is selected"));
        return;
    }
    const QString request_id =
        m_persistedPaymasterSessions->currentData().toString();
    if (!DigiDollar::Paymaster::IsCanonicalRequestId(
            request_id.toStdString())) {
        reportPaymasterOperationNotStarted(
            DigiDollarSendWidget::tr("the selected persisted request identifier is invalid"));
        return;
    }
    activatePersistedPaymasterSession(request_id);
}

void PaymasterSendWidget::activatePersistedPaymasterSession(
    const QString& request_id)
{
    if (!m_walletModel || !m_send.view().requestId.isEmpty() ||
        !DigiDollar::Paymaster::IsCanonicalRequestId(
            request_id.toStdString())) {
        return;
    }
    using Source = PaymasterQt::SendController::RequestSource;
    const auto source = m_unverifiedRequestIds.contains(request_id) ? Source::UNVERIFIED : Source::PERSISTED;
    if (!m_send.restoreRequest(request_id, source)) return;
    m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Checking the Paymaster request in this wallet…"));
    m_persistedPaymasterSessionsFrame->hide();
    m_paymasterSessionFrame->show();
    updatePaymasterFocusMode();
    applyPaymasterPrivacy();
    // This is deliberately read-only. The user must explicitly choose every
    // subsequent resume, retry or recovery action returned by Core.
    refreshPaymasterSessionState();
}

bool PaymasterSendWidget::hasCurrentPaymasterOffer() const
{
    // A Qt dispatcher can retain a stale positive remainingTime() until it
    // processes timers. Independently check monotonic elapsed time so a queued
    // expiry callback cannot leave an expired preview usable in this turn.
    return m_offerCheckState == OfferCheckState::FOUND && m_offerExpiryTimer &&
           m_offerExpiryTimer->isActive() && m_offerExpiryTimer->remainingTime() > 0 &&
           m_offerPreviewClock.isValid() && m_offerPreviewClock.elapsed() < m_offerExpiryTimer->interval();
}

bool PaymasterSendWidget::hasOwnDgbForFees() const
{
    // This cheap compose check uses the wallet's cached spendable balance.
    // Core still decides whether suitable inputs cover the actual network fee.
    const auto available = m_walletModel ? m_walletModel->getSpendableDGBBalance() : std::nullopt;
    return available && *available > 0;
}

bool PaymasterSendWidget::preparesPaymasterPayment() const
{
    const auto available = m_walletModel ? m_walletModel->getSpendableDGBBalance() : std::nullopt;
    return paymasterModeSelected() && (paymasterOnlySelected() || (available && *available == 0));
}

bool PaymasterSendWidget::hasFeeFundingCandidate() const
{
    if (m_send.view().requestId.isEmpty() && !relayProfileProblem().isEmpty()) return false;
    if (hasInvoiceLink()) return m_walletModel && isReady();
    if (!paymasterOnlySelected() && (!m_walletModel || !m_walletModel->getSpendableDGBBalance())) return false;
    return m_walletModel && ((!paymasterOnlySelected() && hasOwnDgbForFees()) ||
                            (paymasterModeSelected() && hasMatchingPaymasterOffer() && paymentAmountProblem().isEmpty()));
}

bool PaymasterSendWidget::hasMatchingPaymasterOffer() const
{
    if (hasInvoiceLink()) return false;
    const auto input = m_form.paymentInput();
    return input.amount_valid && hasCurrentPaymasterOffer() &&
           m_paymasterPreviewRecipientCents >= 0 && m_paymasterPreviewServiceFeeCents >= 0 &&
           (subtractFee() ? m_paymasterPreviewTotalCents == input.amount_cents
                          : m_paymasterPreviewRecipientCents == input.amount_cents);
}

QString PaymasterSendWidget::paymentAmountProblem() const
{
    // Compose-only, using the cached wallet balance and the selected public
    // offer. Core still checks the actual inputs and authenticates the quote.
    // Automatic may check suitable DGB without requiring a provider offer.
    // A direct payment still requires an explicit Own DGB selection.
    if (hasInvoiceLink() || !m_send.view().requestId.isEmpty() || !m_form.m_balanceKnown ||
        !preparesPaymasterPayment()) return {};
    if (hasMatchingPaymasterOffer()) {
        const QString problem = offerFundingProblem(m_paymasterPreviewTotalCents);
        return !problem.isEmpty() && m_privacy
            ? DigiDollarSendWidget::tr("The available $DD cannot fund this offer. Disable privacy mode to review payment costs.") : problem;
    }
    // When every fee-eligible offer is unfundable, explain the cheapest one.
    // Excluded entries never become provider bindings or authorize a payment.
    qint64 cheapest{-1};
    if (m_offerCheckState == OfferCheckState::UNAVAILABLE) {
        for (const auto& offer : m_advertisedOffers.getValues()) {
            if (offer.find_value("eligible").isFalse()) continue;
            const qint64 total = offer.find_value("user_total_cents").getInt<qint64>();
            if (cheapest < 0 || total < cheapest) cheapest = total;
        }
    }
    const QString problem = cheapest < 0 ? QString{} : offerFundingProblem(cheapest);
    return !problem.isEmpty() && m_privacy
        ? DigiDollarSendWidget::tr("The available $DD cannot fund this offer. Disable privacy mode to review payment costs.") : problem;
}

QString PaymasterSendWidget::offerFundingProblem(qint64 total_cents) const
{
    const qint64 available = std::llround(m_form.paymentInput().available_balance * 100);
    const qint64 shortfall = total_cents - available;
    if (shortfall > 0) {
        return DigiDollarSendWidget::tr(
            "Not enough $DD for this offer. Total: %1; available: %2; missing: %3. "
            "Reduce the amount, deduct the service fee from the amount, or choose a cheaper offer.")
            .arg(formatCents(total_cents), formatCents(available), formatCents(shortfall));
    }
    const qint64 remaining = available - total_cents;
    const CAmount minimum = Params().GetDigiDollarParams().minOutputAmount;
    // Every spendable DD output is at least the consensus minimum. If the
    // entire remaining balance is smaller, leaving a separate input unspent
    // cannot avoid sub-minimum change. No coin selection or wallet lock is
    // needed for this necessary (not sufficient) funding check.
    if (remaining > 0 && remaining < minimum) {
        return DigiDollarSendWidget::tr(
            "This payment would leave %1, below the minimum $DD change of %2. "
            "Reduce the total by at least %3, or use \"Empty wallet with Paymaster\" to leave no change.")
            .arg(formatCents(remaining), formatCents(minimum), formatCents(minimum - remaining));
    }
    return {};
}

QString PaymasterSendWidget::feeFundingProblem() const
{
    if (const QString problem = relayProfileProblem(); !problem.isEmpty()) return problem;
    if (!paymasterOnlySelected() && m_walletModel && !m_walletModel->getSpendableDGBBalance()) {
        return DigiDollarSendWidget::tr("Available DGB balance is unknown. Wait for a valid wallet balance before preparing this payment.");
    }
    const QString problem = paymentAmountProblem();
    if (!problem.isEmpty()) return problem;
    if (paymasterModeSelected() && m_offerCheckState == OfferCheckState::UNAVAILABLE) {
        return DigiDollarSendWidget::tr("No listed Paymaster offer fits your balance and fee limits. Review the unavailable offers below.");
    }
    if (paymasterModeSelected() && hasCurrentPaymasterOffer() && !hasMatchingPaymasterOffer()) {
        return DigiDollarSendWidget::tr("Choose an available Paymaster offer before preparing this payment.");
    }
    return !paymasterModeSelected()
        ? DigiDollarSendWidget::tr("No spendable DGB for the network fee. Add DGB or select Paymaster funding.")
        : paymasterOnlySelected()
            ? DigiDollarSendWidget::tr("Wait for a current Paymaster offer or check offers again. Preparation becomes available automatically when an offer is found.")
            : DigiDollarSendWidget::tr("No spendable DGB and no current Paymaster offer. Add DGB or wait for an offer; the button updates automatically.");
}

bool PaymasterSendWidget::hasBalanceForOfferSearch() const
{
    const auto input = m_form.paymentInput();
    // Discovery only needs the entered DD amount. Requiring the maximum fee
    // here would hide affordable sponsored/cheaper offers. The selected offer's
    // actual total and minimum change remain checked by paymentAmountProblem().
    return m_form.m_balanceKnown && input.amount_valid && input.amount_cents > 0 &&
           input.amount_cents <= std::llround(input.available_balance * 100);
}

void PaymasterSendWidget::updateOfferSearchBalance()
{
    // Reserved inputs can reduce the displayed balance during a live payment.
    // That must never affect its review, cancellation or recovery controls.
    if (!m_walletModel || !m_send.view().requestId.isEmpty()) return;
    const auto input = m_form.paymentInput();
    const bool blocked = !m_form.m_balanceKnown || input.available_balance <= 0 ||
                         (input.amount_valid && input.amount_cents > std::llround(input.available_balance * 100));
    if (blocked) {
        if (m_offerCheckState != OfferCheckState::NEEDS_BALANCE) {
            // Also invalidate an in-flight directory reply; a balance change
            // must not bring back an old green banner or selectable cards.
            invalidatePaymasterOfferPreview(/*preserve_choice=*/true);
            m_offerCheckFrame->setProperty("refreshPending", false);
        }
        setOfferCheckStatus(OfferCheckState::NEEDS_BALANCE,
            !m_form.m_balanceKnown
                ? (m_form.m_balanceError.isEmpty()
                       ? DigiDollarSendWidget::tr("Checking available $DD balance…")
                       : DigiDollarSendWidget::tr("Available $DD balance could not be read."))
                : DigiDollarSendWidget::tr("Not enough available $DD for this payment."));
    } else if (m_offerCheckState == OfferCheckState::NEEDS_BALANCE) {
        setOfferCheckStatus(OfferCheckState::NOT_CHECKED,
            DigiDollarSendWidget::tr("Offers not checked. Check offers or wait for the automatic check."));
    }
}

void PaymasterSendWidget::updateOfferCheckControls()
{
    if (m_offerCardsFrame) {
        m_offerCardsFrame->setVisible(hasBalanceForOfferSearch() && preparesPaymasterPayment() && m_send.view().requestId.isEmpty() &&
                                      !m_privacy && (!m_offerPreview.empty() || !m_offerCardsFrame->property("excludedOffers").toByteArray().isEmpty()));
        m_offerCardsFrame->setEnabled((!m_send.view().busy || m_offerCheckFrame->property("refreshPending").toBool()) && !m_privacy && !historyBlocksPreparation());
    }
    if (m_offerCountdownTimer) {
        updateOfferCountdowns();
        if (m_offerCardsFrame && m_offerCardsFrame->isVisible() && !m_privacy && m_offerExpiryTimer->isActive()) {
            if (!m_offerCountdownTimer->isActive()) m_offerCountdownTimer->start();
        } else {
            m_offerCountdownTimer->stop();
        }
    }
    if (!m_offerCheckFrame) return;
    m_offerCheckFrame->setVisible(paymasterModeSelected() && m_send.view().requestId.isEmpty());
    const bool checking = m_offerCheckState == OfferCheckState::CHECKING || m_offerCheckFrame->property("refreshPending").toBool();
    m_refreshOffersButton->setText(checking                                                                                     ? DigiDollarSendWidget::tr("Checking…") :
                                   (m_offerCheckState == OfferCheckState::EMPTY || m_offerCheckState == OfferCheckState::UNAVAILABLE) ? DigiDollarSendWidget::tr("Check again") :
                                   m_offerCheckState == OfferCheckState::FAILED                                                 ? DigiDollarSendWidget::tr("Try again") :
                                   (m_offerCheckState == OfferCheckState::FOUND || m_offerCheckState == OfferCheckState::STALE) ? DigiDollarSendWidget::tr("Refresh offers") :
                                                                                                                                  DigiDollarSendWidget::tr("Check offers"));
    m_refreshOffersButton->setEnabled(m_walletModel && hasBalanceForOfferSearch() && !m_send.view().busy &&
                                      !m_walletModel->digiDollarHistoryRefreshInProgress() &&
                                      !checking && m_send.view().requestId.isEmpty());
    if (m_offerCheckHelp) {
        if (const QString problem = relayProfileProblem(); !problem.isEmpty()) {
            m_offerCheckHelp->setText(problem);
        } else if (m_offerCheckState == OfferCheckState::NEEDS_BALANCE) {
            m_offerCheckHelp->setText(DigiDollarSendWidget::tr("A Paymaster supplies the DGB network fee. You still need the $DD to send. Offer checks resume automatically when enough $DD is available."));
        } else if (!paymasterOnlySelected() && hasOwnDgbForFees()) {
            m_offerCheckHelp->setText(DigiDollarSendWidget::tr("Automatic uses your DGB first. Core checks whether it covers the network fee; any Paymaster fallback requires approval of the exact fee."));
        } else if (m_offerCheckState == OfferCheckState::UNAVAILABLE) {
            m_offerCheckHelp->setText(DigiDollarSendWidget::tr("No offer is selectable with your current balance and fee limits. Review the reasons below, reduce the amount, or deduct the service fee from the amount."));
        } else if (m_offerCheckState == OfferCheckState::FOUND && !hasMatchingPaymasterOffer()) {
            m_offerCheckHelp->setText(DigiDollarSendWidget::tr("Choose an available offer below. Your previous choice is no longer usable for this payment."));
        } else if (m_offerCheckState == OfferCheckState::FOUND && !isReady()) {
            m_offerCheckHelp->setText(DigiDollarSendWidget::tr("Offers are listed for comparison. Preparation remains blocked until the wallet checks and service-fee settings are ready."));
        } else if (m_offerCheckState == OfferCheckState::EMPTY) {
            m_offerCheckHelp->setText(DigiDollarSendWidget::tr("No published offer currently matches this amount and your limits. Availability can change while provider capacity is reserved. Check again, use your own DGB, or review the amount and service-fee limits."));
        } else if (!paymasterOnlySelected() && !hasCurrentPaymasterOffer()) {
            m_offerCheckHelp->setText(DigiDollarSendWidget::tr("No spendable DGB and no current Paymaster offer. Add DGB or wait for an offer; the button updates automatically."));
        } else {
            m_offerCheckHelp->setText(m_offerCheckState == OfferCheckState::FOUND ? DigiDollarSendWidget::tr("Offers may become unavailable before the displayed expiry time. Availability is checked automatically when you prepare your payment. Preparing may temporarily reserve $DD; you approve the exact provider and fee before signing.") :
                                     m_offerCheckState == OfferCheckState::FAILED ? DigiDollarSendWidget::tr("Try the offer check again before preparing a payment.") :
                                     m_offerCheckState == OfferCheckState::STALE ? DigiDollarSendWidget::tr("The offer must be checked again before preparing a payment.") :
                                     DigiDollarSendWidget::tr("Preparation becomes available automatically when an offer is found."));
        }
    }
    updateOfferCheckIcon();
}

void PaymasterSendWidget::renderOfferSpinner()
{
    // Presentation only: reuse the status-bar animation without any RPC work.
    const qreal ratio = devicePixelRatioF();
    QPixmap pixmap(QString(":/animation/spinner-%1").arg(m_offerIconFrame, 3, 10, QLatin1Char('0')));
    pixmap = pixmap.scaled(QSize(qRound(36 * ratio), qRound(36 * ratio)), Qt::KeepAspectRatio, Qt::SmoothTransformation);
    pixmap.setDevicePixelRatio(ratio);
    {
        QPainter painter(&pixmap);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(pixmap.rect(), m_offerStateIcon->palette().color(QPalette::WindowText));
    }
    m_offerStateIcon->setPixmap(pixmap);
    m_offerIconFrame = (m_offerIconFrame + 1) % SPINNER_FRAMES;
}

void PaymasterSendWidget::updateOfferCheckIcon()
{
    if (!m_offerStateIcon || !m_offerIconTimer) return;
    m_offerIconTimer->stop();
    // Directory announcements are cached advertisements, not a live capacity
    // check. A matching fee and balance must never imply provider readiness.
    const auto kind = m_privacy                                          ? DigiDollarStatus::Kind::INFO :
                      m_offerCheckState == OfferCheckState::CHECKING     ? DigiDollarStatus::Kind::WAITING :
                      m_offerCheckState == OfferCheckState::FAILED       ? DigiDollarStatus::Kind::ERR :
                      m_offerCheckState == OfferCheckState::NEEDS_AMOUNT ? DigiDollarStatus::Kind::ACTION :
                                                                           DigiDollarStatus::Kind::INFO;
    DigiDollarStatus::SetBanner(m_offerCheckFrame, kind);
    DigiDollarStatus::SetText(m_offersStatus, kind);
    DigiDollarStatus::SetText(m_offerStateIcon, kind);
    m_offerStateIcon->setVisible(!m_privacy && m_walletModel);
    if (m_privacy || !m_walletModel) {
        m_offerStateIcon->clear();
        m_offerStateIcon->setAccessibleName(QString{});
        return;
    }
    m_offerStateIcon->setAccessibleName(m_offersStatus->text());
    if (m_offerCheckState == OfferCheckState::CHECKING) {
        renderOfferSpinner();
        if (m_offerStateIcon->isVisible()) m_offerIconTimer->start();
    } else {
        const bool neutral = m_offerCheckState == OfferCheckState::EMPTY || m_offerCheckState == OfferCheckState::NEEDS_BALANCE ||
                             m_offerCheckState == OfferCheckState::UNAVAILABLE || m_offerCheckState == OfferCheckState::FOUND;
        const QString symbol = kind == DigiDollarStatus::Kind::SUCCESS                                                           ? QStringLiteral("✓") :
                               m_offerCheckState == OfferCheckState::FAILED || m_offerCheckState == OfferCheckState::NEEDS_AMOUNT ? QStringLiteral("!") :
                               m_offerCheckState == OfferCheckState::STALE                                                        ? QStringLiteral("↻") :
                               neutral                                                                                          ? QStringLiteral("—") :
                                                                                                                                    QStringLiteral("?");
        m_offerStateIcon->setText(symbol);
    }
}

void PaymasterSendWidget::setOfferCheckStatus(OfferCheckState state, const QString& text)
{
    m_offerCheckState = state;
    m_offersStatus->setText(text);
    m_offersStatus->setAccessibleDescription(text);
    if (state == OfferCheckState::FOUND || state == OfferCheckState::EMPTY || state == OfferCheckState::UNAVAILABLE) {
        const QDateTime checked_at = QDateTime::currentDateTime();
        m_offersUpdated->setText(DigiDollarSendWidget::tr("List updated: %1 · Automatic check every 10 s")
                                     .arg(QLocale().toString(checked_at.time(), QLocale::LongFormat)));
        m_offersUpdated->setToolTip(DigiDollarSendWidget::tr(
            "This is the local list update time, not a connection test. A stopped provider can remain listed until its last signed announcement expires (up to 10 minutes).") +
            QStringLiteral("\n") + QLocale().toString(checked_at, QLocale::LongFormat));
    } else if (state == OfferCheckState::NEEDS_BALANCE) {
        m_offersUpdated->setText(DigiDollarSendWidget::tr("Offer checks paused until the available $DD balance covers the amount."));
        m_offersUpdated->setToolTip(QString{});
    } else {
        m_offersUpdated->setText(DigiDollarSendWidget::tr("Automatic check every 10 s while this form is open."));
        m_offersUpdated->setToolTip(QString{});
    }
    updateOfferCheckControls();
    applyPaymasterPrivacy();
    m_form.updateSendButton();
}

void PaymasterSendWidget::expirePaymasterOfferPreview()
{
    if (!m_send.view().requestId.isEmpty()) return;
    invalidatePaymasterOfferPreview();
    setOfferCheckStatus(OfferCheckState::STALE, DigiDollarSendWidget::tr(
        "The public-offer preview has expired."));
    updateFeeDisplay();
}

void PaymasterSendWidget::clearOfferCards()
{
    if (m_offerCountdownTimer) m_offerCountdownTimer->stop();
    if (m_offerCardsFrame) m_offerCardsFrame->setProperty("renderedOfferCards", QVariant{});
    if (!m_offerCardsLayout) return;
    ClearOfferWidgets(m_offerCardsLayout);
    auto* excluded = m_offerCardsFrame->findChild<QFrame*>("paymasterExcludedOffersFrame");
    ClearOfferWidgets(excluded->findChild<QWidget*>("paymasterExcludedOfferCards")->layout());
    excluded->setProperty("renderedExcludedOffers", QVariant{});
    excluded->hide();
    m_offerCardsFrame->findChild<QLabel*>("paymasterOffersSummary")->clear();
    m_offerCardsFrame->hide();
}

void PaymasterSendWidget::updateOfferCountdowns()
{
    if (m_privacy || !m_offerCardsFrame || !m_offerPreviewClock.isValid() || m_advertisedOffers.empty()) return;
    qint64 earliest_expiry = std::numeric_limits<qint64>::max();
    for (const auto& offer : m_advertisedOffers.getValues()) {
        earliest_expiry = std::min(earliest_expiry, offer.find_value("expires_at").getInt<qint64>());
    }
    // Reuse the validated preview's monotonic deadline. Drawing a countdown
    // cannot extend its lifetime, rebuild cards or trigger a directory request.
    const qint64 remaining_ms = std::max<qint64>(0, m_offerExpiryTimer->interval() - m_offerPreviewClock.elapsed());
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (auto* label : m_offerCardsFrame->findChildren<QLabel*>("paymasterOfferCountdown")) {
        const qint64 expires_at = label->property("expiresAt").toLongLong();
        const qint64 seconds = std::max<qint64>(0, std::min(expires_at - now,
            expires_at - earliest_expiry + (remaining_ms + 999) / 1000));
        const QString duration = QStringLiteral("%1:%2").arg(seconds / 60, 2, 10, QLatin1Char('0'))
                                                       .arg(seconds % 60, 2, 10, QLatin1Char('0'));
        label->setText(seconds > 0 ? DigiDollarSendWidget::tr("Expires in %1").arg(duration)
                                   : DigiDollarSendWidget::tr("Expired"));
    }
}

void PaymasterSendWidget::selectOfferCard(int index, bool manual)
{
    if (index < 0 || static_cast<size_t>(index) >= m_offerPreview.size()) return;
    const UniValue& offer = m_offerPreview[index];
    if (!m_form.m_balanceKnown || !offerFundingProblem(offer.find_value("user_total_cents").getInt<qint64>()).isEmpty()) return;
    m_selectedOfferProvider = QString::fromStdString(offer.find_value("provider_id").get_str());
    m_selectedOfferId = QString::fromStdString(offer.find_value("offer_id").get_str());
    m_offerManuallySelected = manual;
    m_paymasterPreviewRecipientCents = offer.find_value("payment_cents").getInt<qint64>();
    m_paymasterPreviewServiceFeeCents = offer.find_value("service_fee_cents").getInt<qint64>();
    m_paymasterPreviewTotalCents = offer.find_value("user_total_cents").getInt<qint64>();
    updateFeeDisplay();
    m_form.updateSendButton();
}

void PaymasterSendWidget::updateOfferEligibility()
{
    if (!m_send.view().requestId.isEmpty() || !hasBalanceForOfferSearch()) return;
    const qint64 available = std::llround(m_form.paymentInput().available_balance * 100);
    if (m_offerBalanceCents == available) return;
    if (!m_advertisedOffers.empty() &&
        (!m_offerPreviewClock.isValid() || !m_offerExpiryTimer->isActive() ||
         m_offerPreviewClock.elapsed() >= m_offerExpiryTimer->interval())) {
        expirePaymasterOfferPreview();
        return;
    }
    // Set this before rendering: choosing a card also updates the cost summary.
    m_offerBalanceCents = available;
    m_offerPreview = UniValue{UniValue::VARR};
    UniValue excluded_offers{UniValue::VARR};
    m_offersTable->setRowCount(0);
    m_paymasterPreviewRecipientCents = -1;
    m_paymasterPreviewServiceFeeCents = -1;
    m_paymasterPreviewTotalCents = -1;
    const auto payment = m_form.paymentInput();
    const bool linked = matchesProviderFirstReplacement(m_form.m_addressEdit->text().trimmed(), payment.amount_cents);
    int row{0};
    for (const auto& offer : m_advertisedOffers.getValues()) {
        const QString provider_id = QString::fromStdString(offer.find_value("provider_id").get_str());
        if (provider_id == m_replacedProvider ||
            (linked && provider_id == m_providerFirstReplacement->provider_id)) continue;
        const QString funding_problem = offerFundingProblem(offer.find_value("user_total_cents").getInt<qint64>());
        if (offer.find_value("eligible").isFalse() || !funding_problem.isEmpty()) {
            UniValue excluded = offer;
            // Local display diagnostics only. The original validated directory
            // entries are retained to re-evaluate later balance changes.
            excluded.pushKV("funding_problem", funding_problem.toStdString());
            excluded_offers.push_back(std::move(excluded));
            continue;
        }
        m_offerPreview.push_back(offer);
        m_offersTable->insertRow(row);
        const QString provider = QString::fromStdString(offer.find_value("display_name").get_str());
        const QString model = QString::fromStdString(offer.find_value("funding_model").get_str());
        const qint64 fee = offer.find_value("service_fee_cents").getInt<qint64>();
        const qint64 payment = offer.find_value("payment_cents").getInt<qint64>();
        const qint64 total = offer.find_value("user_total_cents").getInt<qint64>();
        const int fee_rate_bps = offer.find_value("fee_rate_bps").getInt<int>();
        const qint64 maximum_service_fee_cents = offer.find_value("maximum_user_paid_service_fee_cents").getInt<qint64>();
        const bool enough = offer.find_value("reputation_sufficient_data").get_bool();
        const QString reputation = enough
            ? DigiDollarSendWidget::tr("%1%").arg(offer.find_value("success_rate_basis_points").getInt<int>() / 100.0, 0, 'f', 2)
            : DigiDollarSendWidget::tr("New provider — not enough history yet");
        const qint64 expiry = offer.find_value("expires_at").getInt<qint64>();
        QString fee_display = DigiDollarSendWidget::tr("%1 (≈ %2%)").arg(formatCents(fee), PaymasterEffectivePercent(fee, payment));
        if (maximum_service_fee_cents > 0) {
            fee_display += DigiDollarSendWidget::tr(" · max %1").arg(formatCents(maximum_service_fee_cents));
        }
        const QStringList cells{provider, friendlyFundingModel(model), fee_display, formatCents(total), reputation,
                                QDateTime::fromSecsSinceEpoch(expiry).toLocalTime().toString(Qt::ISODate)};
        for (int column = 0; column < cells.size(); ++column) {
            auto* item = new QTableWidgetItem(cells[column]);
            item->setToolTip(QString::fromStdString(offer.find_value("provider_id").get_str()) + QStringLiteral("\n") +
                             QString::fromStdString(offer.find_value("policy_hash").get_str()) +
                             DigiDollarSendWidget::tr("\nRate: %1%; maximum service fee: %2")
                                 .arg(QString::number(fee_rate_bps / 100.0, 'f', 2),
                                      maximum_service_fee_cents == 0 ? DigiDollarSendWidget::tr("no cap") : formatCents(maximum_service_fee_cents)));
            m_offersTable->setItem(row, column, item);
        }
        ++row;
    }
    m_offerCardsFrame->setProperty("excludedOffers", excluded_offers.empty() ? QByteArray{} : QByteArray::fromStdString(excluded_offers.write()));
    const auto state = row > 0 ? OfferCheckState::FOUND :
        m_advertisedOffers.empty() ? OfferCheckState::EMPTY : OfferCheckState::UNAVAILABLE;
    setOfferCheckStatus(state, row > 0
        ? DigiDollarSendWidget::tr("Matching Paymaster offers: %1").arg(row)
        : m_advertisedOffers.empty()
            ? DigiDollarSendWidget::tr("No matching public Paymaster offer currently listed.")
            : DigiDollarSendWidget::tr("Published Paymaster offers are currently unavailable for this payment."));
    if (!m_privacy) renderOfferCards();
}

void PaymasterSendWidget::renderExcludedOfferCards()
{
    auto* section = m_offerCardsFrame->findChild<QFrame*>("paymasterExcludedOffersFrame");
    auto* cards = section->findChild<QWidget*>("paymasterExcludedOfferCards");
    const QByteArray contents = m_offerCardsFrame->property("excludedOffers").toByteArray();
    UniValue offers{UniValue::VARR};
    // These are already validated display diagnostics. They never become a
    // selectable preview, a provider binding or a financial authorization.
    if (!contents.isEmpty() && (!offers.read(contents.toStdString()) || !offers.isArray())) offers = UniValue{UniValue::VARR};
    m_offerCardsFrame->findChild<QLabel*>("paymasterOffersSummary")->setText(
        DigiDollarSendWidget::tr("%1 selectable · %2 unavailable")
            .arg(static_cast<qulonglong>(m_offerPreview.size())).arg(static_cast<qulonglong>(offers.size())));
    section->setVisible(!offers.empty());
    if (contents == section->property("renderedExcludedOffers").toByteArray()) return;
    ClearOfferWidgets(cards->layout());
    for (size_t index = 0; index < offers.size(); ++index) {
        const auto& offer = offers[index];
        auto* card = new QFrame(cards);
        card->setObjectName(QStringLiteral("paymasterExcludedOfferCard%1").arg(static_cast<qulonglong>(index)));
        card->setProperty("feeExcluded", true);
        card->setStyleSheet(QStringLiteral(
            "QFrame[feeExcluded=\"true\"] { border: 1px solid rgba(128, 128, 128, 150); border-radius: 8px; background-color: rgba(128, 128, 128, 30); }"
            "QLabel { border: none; background: transparent; }"));
        card->setFocusPolicy(Qt::NoFocus);
        auto* layout = new QVBoxLayout(card);
        layout->setContentsMargins(14, 12, 14, 12);
        layout->setSpacing(6);
        const auto add_label = [card, layout](const QString& text) {
            auto* label = new QLabel(text, card);
            label->setTextFormat(Qt::PlainText);
            label->setWordWrap(true);
            label->setProperty("offerCardText", true);
            layout->addWidget(label);
            return label;
        };
        const QString name = QString::fromStdString(offer.find_value("display_name").get_str()).trimmed();
        const QString model = friendlyFundingModel(QString::fromStdString(offer.find_value("funding_model").get_str()));
        auto* title = add_label(DigiDollarSendWidget::tr("%1 · %2")
            .arg(name.isEmpty() ? DigiDollarSendWidget::tr("Paymaster") : name, model));
        title->setObjectName("paymasterExcludedOfferTitle");
        QFont font = title->font();
        font.setBold(true);
        title->setFont(font);
        title->setProperty("offerCardEmphasis", true);
        const bool fee_excluded = offer.find_value("eligible").isFalse();
        add_label(fee_excluded ? DigiDollarSendWidget::tr("Not selectable · fee limit exceeded")
                               : DigiDollarSendWidget::tr("Not selectable · insufficient balance or invalid change"));
        const QString provider_id = QString::fromStdString(offer.find_value("provider_id").get_str());
        add_label(DigiDollarSendWidget::tr("Provider ID: %1…").arg(provider_id.left(12)))->setToolTip(provider_id);
        layout->addWidget(OfferCountdownLabel(card, offer.find_value("expires_at").getInt<qint64>()));
        const qint64 payment = offer.find_value("payment_cents").getInt<qint64>();
        const qint64 fee = offer.find_value("service_fee_cents").getInt<qint64>();
        add_label(DigiDollarSendWidget::tr("Recipient receives: %1").arg(formatCents(payment)));
        add_label(DigiDollarSendWidget::tr("Service fee: %1 (effective %2%)")
            .arg(formatCents(fee), PaymasterEffectivePercent(fee, payment)));
        add_label(DigiDollarSendWidget::tr("Total from your wallet: %1")
            .arg(formatCents(offer.find_value("user_total_cents").getInt<qint64>())));
        QString reason;
        if (fee_excluded) {
            reason = offer.find_value("fee_limit_reason").get_str() == "percentage"
                ? DigiDollarSendWidget::tr("Above your %1% limit after rounding to 0.01 DD.")
                  .arg(QString::number(offer.find_value("maximum_service_fee_bps").getInt<int>() / 100.0, 'f', 2))
            : DigiDollarSendWidget::tr("Above your current service-fee allowance of %1 per payment or rolling day.")
                  .arg(formatCents(offer.find_value("available_service_fee_cents").getInt<qint64>()));
        }
        const QString funding_problem = QString::fromStdString(offer.find_value("funding_problem").get_str());
        if (!funding_problem.isEmpty()) {
            if (!reason.isEmpty()) reason += QStringLiteral("\n");
            reason += funding_problem;
        }
        auto* reason_label = add_label(reason);
        reason_label->setObjectName("paymasterExcludedOfferReason");
        reason_label->setFont(font);
        reason_label->setProperty("offerCardEmphasis", true);
        card->setAccessibleName(title->text());
        card->setAccessibleDescription(DigiDollarSendWidget::tr("Not selectable. %1").arg(reason));
        cards->layout()->addWidget(card);
    }
    section->setProperty("renderedExcludedOffers", contents);
}

void PaymasterSendWidget::renderOfferCards()
{
    if (m_privacy) { clearOfferCards(); return; }
    renderExcludedOfferCards();
    m_offerCardsFrame->findChild<QWidget*>("paymasterSelectableOffers")->setVisible(!m_offerPreview.empty());
    if (m_offerPreview.empty()) {
        ClearOfferWidgets(m_offerCardsLayout);
        m_offerCardsFrame->setProperty("renderedOfferCards", QVariant{});
        updateOfferCheckControls();
        return;
    }
    auto offers = m_offerPreview.getValues();
    std::stable_sort(offers.begin(), offers.end(), [](const UniValue& lhs, const UniValue& rhs) {
        const bool lhs_failed = lhs.find_value("recommendation_deprioritized").isTrue();
        const bool rhs_failed = rhs.find_value("recommendation_deprioritized").isTrue();
        if (lhs_failed != rhs_failed) return !lhs_failed;
        return lhs.find_value("service_fee_cents").getInt<qint64>() <
               rhs.find_value("service_fee_cents").getInt<qint64>();
    });
    m_offerPreview = UniValue{UniValue::VARR};
    for (const auto& offer : offers) m_offerPreview.push_back(offer);
    const std::string contents = m_offerPreview.write();
    if (contents == m_offerCardsFrame->property("renderedOfferCards").toByteArray().toStdString() &&
        m_offerCardsLayout->count() == static_cast<int>(offers.size())) {
        // Preserve focus, selection and layout for an unchanged directory
        // response. The current validated preview still owns all bindings.
        selectOfferCard(m_offerSelectionGroup->checkedId(), m_offerManuallySelected);
        updateOfferCheckControls();
        return;
    }
    ClearOfferWidgets(m_offerCardsLayout);
    int selected{0};
    if (m_offerManuallySelected) {
        bool found{false};
        for (int index = 0; index < static_cast<int>(offers.size()); ++index) {
            const auto& offer = offers[index];
            if (QString::fromStdString(offer.find_value("provider_id").get_str()) == m_selectedOfferProvider &&
                QString::fromStdString(offer.find_value("offer_id").get_str()) == m_selectedOfferId) {
                selected = index;
                found = true;
                break;
            }
        }
        if (!found) {
            selected = -1;
            setPaymasterNotice(DigiDollarSendWidget::tr("The selected offer is no longer available for this payment. Choose another available offer before sending."));
        }
    }
    for (int index = 0; index < static_cast<int>(offers.size()); ++index) {
        const UniValue& offer = offers[index];
        const QString provider_id = QString::fromStdString(offer.find_value("provider_id").get_str());
        const QString name = QString::fromStdString(offer.find_value("display_name").get_str()).trimmed();
        auto* card = new FeeFundingCard(m_offerCardsLayout->parentWidget());
        card->setObjectName(QStringLiteral("paymasterOfferCard%1").arg(index));
        card->setProperty("feeChoice", true);
        card->setProperty("feeSelected", false);
        card->setProperty("providerId", provider_id);
        card->setProperty("offerId", QString::fromStdString(offer.find_value("offer_id").get_str()));
        card->setCursor(Qt::PointingHandCursor);
        auto* layout = new QVBoxLayout(card);
        layout->setContentsMargins(14, 12, 14, 12);
        layout->setSpacing(6);
        auto* heading = new QHBoxLayout();
        auto* choice = new QRadioButton(card);
        choice->setObjectName(QStringLiteral("paymasterOfferChoice%1").arg(index));
        card->setChoiceButton(choice);
        m_offerSelectionGroup->addButton(choice, index);
        auto add_label = [card](const QString& text) {
            auto* label = new QLabel(text, card);
            label->setProperty("offerCardText", true);
            label->setTextFormat(Qt::PlainText);
            label->setWordWrap(true);
            label->setAttribute(Qt::WA_TransparentForMouseEvents);
            return label;
        };
        auto* title = add_label(name.isEmpty() ? DigiDollarSendWidget::tr("Paymaster") : name);
        QFont title_font = title->font();
        title_font.setBold(true);
        title->setFont(title_font);
        title->setProperty("offerCardEmphasis", true);
        heading->addWidget(choice);
        heading->addWidget(title, 1);
        if (index == 0) {
            auto* recommended = add_label(DigiDollarSendWidget::tr("Recommended"));
            recommended->setObjectName("paymasterRecommendedOffer");
            recommended->setProperty("feeChoiceBadge", true);
            recommended->setProperty("offerCardText", false);
            recommended->setAttribute(Qt::WA_TransparentForMouseEvents, false);
            const bool cheaper_deprioritized = std::any_of(offers.begin(), offers.end(), [&](const UniValue& other) {
                return other.find_value("service_fee_cents").getInt<qint64>() < offer.find_value("service_fee_cents").getInt<qint64>();
            });
            recommended->setToolTip(cheaper_deprioritized
                ? DigiDollarSendWidget::tr("Lowest service fee among selectable offers without an earlier incomplete attempt. Cheaper offers are ranked lower because an earlier attempt did not complete.")
                : DigiDollarSendWidget::tr("Currently the lowest service fee among selectable offers for this payment."));
            heading->addWidget(recommended);
        }
        layout->addLayout(heading);
        auto* identity = add_label(DigiDollarSendWidget::tr("Provider ID: %1…").arg(provider_id.left(12)));
        identity->setToolTip(provider_id);
        layout->addWidget(identity);
        layout->addWidget(OfferCountdownLabel(card, offer.find_value("expires_at").getInt<qint64>()));
        const qint64 payment = offer.find_value("payment_cents").getInt<qint64>();
        const qint64 fee = offer.find_value("service_fee_cents").getInt<qint64>();
        const qint64 total = offer.find_value("user_total_cents").getInt<qint64>();
        const QString recipient_text = DigiDollarSendWidget::tr("Recipient receives: %1").arg(formatCents(payment));
        const QString fee_text = DigiDollarSendWidget::tr("Service fee: %1 (≈ %2%)")
                                     .arg(formatCents(fee), PaymasterEffectivePercent(fee, payment));
        const QString total_text = DigiDollarSendWidget::tr("Total from your wallet: %1").arg(formatCents(total));
        layout->addWidget(add_label(recipient_text));
        layout->addWidget(add_label(fee_text));
        auto* total_label = add_label(total_text);
        total_label->setFont(title_font);
        total_label->setProperty("offerCardEmphasis", true);
        total_label->setObjectName("paymasterOfferCardTotal");
        layout->addWidget(total_label);
        const bool failed = offer.find_value("recommendation_deprioritized").isTrue();
        layout->addWidget(add_label(failed
            ? DigiDollarSendWidget::tr("An earlier attempt did not complete. Other available providers are recommended first.")
            : friendlyFundingModel(QString::fromStdString(offer.find_value("funding_model").get_str()))));
        choice->setAccessibleName(title->text());
        choice->setAccessibleDescription(provider_id + QStringLiteral("\n") + recipient_text + QStringLiteral("\n") +
                                         fee_text + QStringLiteral("\n") + total_text);
        connect(choice, &QRadioButton::toggled, card, [this, card, index](bool checked) {
            card->setProperty("feeSelected", checked);
            card->style()->unpolish(card);
            card->style()->polish(card);
            card->update();
            if (checked) selectOfferCard(index, /*manual=*/true);
        });
        m_offerCardsLayout->addWidget(card);
    }
    const bool manual = m_offerManuallySelected;
    if (selected >= 0) m_offerSelectionGroup->button(selected)->setChecked(true);
    selectOfferCard(selected, manual);
    m_offerCardsFrame->setProperty("renderedOfferCards", QByteArray::fromStdString(contents));
    updateOfferCheckControls();
}

void PaymasterSendWidget::invalidatePaymasterOfferPreview(bool preserve_choice)
{
    if (!m_send.view().requestId.isEmpty()) return;
    // A safely closed/uncreated attempt's diagnostic describes the old draft.
    // Keep it during background refresh, but not after editing payment terms.
    if (!preserve_choice) setPaymasterNotice(QString{});
    ++m_paymasterOfferPreviewGeneration;
    if (m_offerExpiryTimer) m_offerExpiryTimer->stop();
    m_offerPreviewClock.invalidate();
    if (m_offerCardsFrame) m_offerCardsFrame->setProperty("excludedOffers", QVariant{});
    const bool had_preview =
        m_offerCheckState != OfferCheckState::NOT_CHECKED ||
        m_paymasterPreviewRecipientCents >= 0 ||
        m_paymasterPreviewServiceFeeCents >= 0 ||
        m_paymasterPreviewTotalCents >= 0 ||
        (m_offersTable && m_offersTable->rowCount() > 0);
    m_paymasterPreviewRecipientCents = -1;
    m_paymasterPreviewServiceFeeCents = -1;
    m_paymasterPreviewTotalCents = -1;
    m_offerPreview = UniValue{UniValue::VARR};
    m_advertisedOffers = UniValue{UniValue::VARR};
    m_offerBalanceCents = -1;
    clearOfferCards();
    if (!preserve_choice) {
        m_selectedOfferProvider.clear();
        m_selectedOfferId.clear();
        m_offerManuallySelected = false;
    }
    if (m_offersTable) m_offersTable->setRowCount(0);
    if (had_preview && m_offersStatus) {
        setOfferCheckStatus(OfferCheckState::STALE, DigiDollarSendWidget::tr(
            "Offer inputs changed; the preview needs updating."));
    }
}

void PaymasterSendWidget::pollPaymasterOffers()
{
    // This only reads the local directory. It never requests a quote, opens a
    // Direct connection or reserves funds. Invisible/active forms stay idle.
    if (!isVisible() || m_privacy || !paymasterModeSelected() || !m_walletModel ||
        m_send.view().busy || !m_send.view().requestId.isEmpty() ||
        !m_sessionDiscoveryReady || !hasBalanceForOfferSearch()) return;
    requestPaymasterOffers(/*background=*/true);
}

void PaymasterSendWidget::refreshPaymasterOffers()
{
    requestPaymasterOffers(/*background=*/false);
}

void PaymasterSendWidget::requestPaymasterOffers(bool background)
{
    if (hasInvoiceLink() || (m_walletModel && !m_walletModel->isWalletViewSelected())) return;
    if (!relayProfileProblem().isEmpty()) {
        setOfferCheckStatus(OfferCheckState::FAILED, DigiDollarSendWidget::tr("The selected signing order is unavailable with High privacy."));
        return;
    }
    updateOfferSearchBalance();
    if (m_offerCheckState == OfferCheckState::NEEDS_BALANCE) return;
    if (m_walletModel && (m_walletModel->digiDollarHistoryRefreshInProgress() ||
                         !m_walletModel->digiDollarHistoryRefreshError().isEmpty())) {
        m_historyDeferredRefresh = true;
        if (!background && !m_walletModel->digiDollarHistoryRefreshInProgress()) {
            m_walletModel->getDigiDollarTransactionHistoryAsync(0, 0, {});
        }
        updateHistoryWaitState();
        return;
    }
    const auto input = m_form.paymentInput();
    if (!m_walletModel || m_send.view().busy || !m_send.view().requestId.isEmpty()) {
        reportPaymasterOperationNotStarted(
            !m_walletModel ? DigiDollarSendWidget::tr("wallet is no longer available") :
                             DigiDollarSendWidget::tr("another Paymaster operation is still active"));
        return;
    }
    const bool keep_display = m_offerCheckState == OfferCheckState::FOUND || m_offerCheckState == OfferCheckState::EMPTY || m_offerCheckState == OfferCheckState::UNAVAILABLE;
    if (keep_display) {
        // A directory read grants no authority. Keep the last display and its
        // expiry timer; busy still blocks preparation until validation ends.
        ++m_paymasterOfferPreviewGeneration;
    } else {
        invalidatePaymasterOfferPreview(/*preserve_choice=*/true);
    }
    const CAmount amount_cents = input.amount_cents;
    if (!input.amount_valid || amount_cents <= 0) {
        setOfferCheckStatus(OfferCheckState::NEEDS_AMOUNT, DigiDollarSendWidget::tr("Enter a valid $DD amount, then check offers."));
        m_form.showWarning(DigiDollarSendWidget::tr("Paymaster offers"), DigiDollarSendWidget::tr("Enter an amount before refreshing offers."));
        return;
    }
    m_offerCheckFrame->setProperty("refreshPending", keep_display);
    if (!keep_display) setOfferCheckStatus(OfferCheckState::CHECKING, DigiDollarSendWidget::tr("Checking Paymaster offers…"));
    setPaymasterBusy(true);
    UniValue params{UniValue::VARR};
    params.push_back(amount_cents);
    UniValue preview_options{UniValue::VOBJ};
    preview_options.pushKV(
        "subtract_paymaster_fee_from_amount",
        m_subtractPaymasterFeeCheck && m_subtractPaymasterFeeCheck->isChecked());
    preview_options.pushKV("maximum_paymaster_fee_cents", m_feeCapSpin->value());
    preview_options.pushKV("privacy", m_privacyCombo->currentData().toString().toStdString());
    preview_options.pushKV("include_fee_rejected", true);
    if (providerFirstSelected()) {
        preview_options.pushKV("signing_order", "provider_first");
    }
    const bool subtract_from_amount =
        m_subtractPaymasterFeeCheck &&
        m_subtractPaymasterFeeCheck->isChecked();
    const uint64_t preview_generation = m_paymasterOfferPreviewGeneration;
    params.push_back(std::move(preview_options));
    QPointer<PaymasterSendWidget> guard{this};
    executePaymasterRpcAsync("getpaymasteroffers", std::move(params),
        [guard, background, preview_generation, amount_cents,
         subtract_from_amount](UniValue result, QString error) {
            if (!guard) return;
            if (guard->m_paymasterOfferPreviewGeneration !=
                    preview_generation || !guard->hasBalanceForOfferSearch()) {
                // Inputs changed while this asynchronous preview was in
                // flight. Keep the invalidated state instead of presenting a
                // response bound to the old amount or limits.
                guard->setPaymasterBusy(false);
                guard->updateOfferSearchBalance();
                return;
            }
            guard->m_offersTable->setRowCount(0);
            guard->m_paymasterPreviewRecipientCents = -1;
            guard->m_paymasterPreviewServiceFeeCents = -1;
            guard->m_paymasterPreviewTotalCents = -1;
            if (!error.isEmpty()) {
                guard->invalidatePaymasterOfferPreview(/*preserve_choice=*/true);
                guard->setOfferCheckStatus(OfferCheckState::FAILED,
                    IsClientSafetyPolicyError(error) ? ClientSafetyPolicyErrorMessage(error) :
                        DigiDollarSendWidget::tr("Public offers could not be checked. Try again."));
                if (!background) if (!guard->showPaymasterWarning(DigiDollarSendWidget::tr("Paymaster offers unavailable"),
                                                         ClientSafetyPolicyErrorMessage(error))) return;
                guard->setPaymasterBusy(false);
                return;
            }
            const auto fail_malformed = [guard, background] {
                guard->invalidatePaymasterOfferPreview(/*preserve_choice=*/true);
                guard->m_offersTable->setRowCount(0);
                guard->m_paymasterPreviewRecipientCents = -1;
                guard->m_paymasterPreviewServiceFeeCents = -1;
                guard->m_paymasterPreviewTotalCents = -1;
                guard->setOfferCheckStatus(OfferCheckState::FAILED, DigiDollarSendWidget::tr(
                    "Offer check failed: the response was malformed. Check node and wallet status before trying again. No fee was authorized."));
                if (!background) if (!guard->showPaymasterWarning(
                    DigiDollarSendWidget::tr("Paymaster offers unavailable"),
                    DigiDollarSendWidget::tr("Core returned an invalid Paymaster offer preview. Refresh node and wallet status before trying again."))) return;
                guard->setPaymasterBusy(false);
            };
            constexpr size_t MAX_PAYMASTER_OFFER_RESPONSE{
                DigiDollar::Paymaster::MAX_DIRECTORY_ENTRIES *
                DigiDollar::Paymaster::MAX_ANNOUNCEMENT_OFFERS};
            if (!result.isArray() ||
                result.size() > MAX_PAYMASTER_OFFER_RESPONSE) {
                fail_malformed();
                return;
            }
            try {
                for (const UniValue& offer : result.getValues()) {
                    const UniValue& display_name = offer.find_value("display_name");
                    const UniValue& funding_model = offer.find_value("funding_model");
                    const UniValue& service_fee = offer.find_value("service_fee_cents");
                    const UniValue& payment = offer.find_value("payment_cents");
                    const UniValue& total = offer.find_value("user_total_cents");
                    const UniValue& fee_rate = offer.find_value("fee_rate_bps");
                    const UniValue& maximum_service_fee =
                        offer.find_value(
                            "maximum_user_paid_service_fee_cents");
                    const UniValue& enough = offer.find_value("reputation_sufficient_data");
                    const UniValue& deprioritized = offer.find_value("recommendation_deprioritized");
                    const UniValue& success_rate = offer.find_value("success_rate_basis_points");
                    const UniValue& expiry = offer.find_value("expires_at");
                    const UniValue& provider_id = offer.find_value("provider_id");
                    const UniValue& offer_id = offer.find_value("offer_id");
                    const UniValue& policy_hash = offer.find_value("policy_hash");
                    const UniValue& subtract =
                        offer.find_value("subtract_paymaster_fee_from_amount");
                    const UniValue& eligible = offer.find_value("eligible");
                    const UniValue& fee_reason = offer.find_value("fee_limit_reason");
                    const UniValue& percentage_limit = offer.find_value("maximum_service_fee_bps");
                    const UniValue& available_fee = offer.find_value("available_service_fee_cents");
                    if ((!eligible.isNull() && !eligible.isBool()) ||
                        (eligible.isFalse()
                             ? (!fee_reason.isStr() ||
                                (fee_reason.get_str() != "percentage" && fee_reason.get_str() != "absolute_or_daily") ||
                                !percentage_limit.isNum() || !available_fee.isNum() ||
                                percentage_limit.getInt<int>() < -1 || percentage_limit.getInt<int>() > 10000 ||
                                (fee_reason.get_str() == "percentage" && percentage_limit.getInt<int>() < 0) ||
                                available_fee.getInt<qint64>() < 0 ||
                                available_fee.getInt<qint64>() > DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS)
                             : (!fee_reason.isNull() || !percentage_limit.isNull() || !available_fee.isNull()))) {
                        fail_malformed();
                        return;
                    }
                    if (!offer.isObject() || !display_name.isStr() ||
                        !funding_model.isStr() || !service_fee.isNum() ||
                        !payment.isNum() || !total.isNum() ||
                        !fee_rate.isNum() || !maximum_service_fee.isNum() ||
                        !enough.isBool() ||
                        (!deprioritized.isNull() && !deprioritized.isBool()) ||
                        !expiry.isNum() || !provider_id.isStr() ||
                        !offer_id.isStr() || !policy_hash.isStr() ||
                        !subtract.isBool() ||
                        (enough.get_bool() && !success_rate.isNum())) {
                        fail_malformed();
                        return;
                    }
                    const std::string model = funding_model.get_str();
                    const std::string provider = provider_id.get_str();
                    const std::string bound_offer = offer_id.get_str();
                    const std::string bound_policy = policy_hash.get_str();
                    const qint64 fee_cents = service_fee.getInt<qint64>();
                    const qint64 payment_cents = payment.getInt<qint64>();
                    const qint64 total_cents = total.getInt<qint64>();
                    const int fee_rate_bps = fee_rate.getInt<int>();
                    const qint64 maximum_service_fee_cents =
                        maximum_service_fee.getInt<qint64>();
                    const qint64 expires_at = expiry.getInt<qint64>();
                    const int success_bps = enough.get_bool()
                        ? success_rate.getInt<int>() : 0;
                    const QString display =
                        QString::fromStdString(display_name.get_str());
                    const QDateTime expiry_time =
                        QDateTime::fromSecsSinceEpoch(expires_at);
                    if ((model != "user_paid" && model != "sponsored") ||
                        display.size() > 128 ||
                        display_name.get_str().size() > 512 ||
                        fee_cents < 0 || payment_cents <= 0 ||
                        fee_cents > DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS ||
                        fee_rate_bps < 0 || fee_rate_bps > 10000 ||
                        fee_rate_bps % 10 != 0 ||
                        maximum_service_fee_cents < 0 ||
                        maximum_service_fee_cents >
                            DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS ||
                        payment_cents >
                            DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS ||
                        payment_cents >
                            std::numeric_limits<qint64>::max() - fee_cents ||
                        total_cents != payment_cents + fee_cents ||
                        (subtract_from_amount
                             ? total_cents != amount_cents
                             : payment_cents != amount_cents) ||
                                                (model == "sponsored" &&
                                                 (fee_cents != 0 || fee_rate_bps != 0 ||
                                                    maximum_service_fee_cents != 0)) ||
                        !IsCanonicalNonNullPaymasterHash(
                            QString::fromStdString(provider)) ||
                        !IsCanonicalNonNullPaymasterHash(
                            QString::fromStdString(bound_offer)) ||
                        !IsCanonicalNonNullPaymasterHash(
                            QString::fromStdString(bound_policy)) ||
                        !expiry_time.isValid() ||
                        expires_at <= QDateTime::currentSecsSinceEpoch() ||
                        subtract.get_bool() != subtract_from_amount ||
                        success_bps < 0 ||
                        success_bps > 10000) {
                        fail_malformed();
                        return;
                    }
                }
            } catch (const std::exception&) {
                fail_malformed();
                return;
            }
            guard->m_advertisedOffers = result;
            guard->m_offerBalanceCents = -1;
            if (!result.empty()) {
                qint64 earliest_expiry = std::numeric_limits<qint64>::max();
                for (const auto& offer : result.getValues()) {
                    earliest_expiry = std::min(earliest_expiry, offer.find_value("expires_at").getInt<qint64>());
                }
                const qint64 remaining_seconds = earliest_expiry - QDateTime::currentSecsSinceEpoch();
                if (remaining_seconds <= 0) {
                    guard->expirePaymasterOfferPreview();
                    guard->setPaymasterBusy(false);
                    return;
                } else {
                    guard->m_offerPreviewClock.start();
                    guard->m_offerExpiryTimer->start(static_cast<int>(std::min<qint64>(remaining_seconds, std::numeric_limits<int>::max() / 1000) * 1000));
                }
            }
            guard->updateOfferEligibility();
            guard->setPaymasterBusy(false);
            guard->updateFeeDisplay();
            guard->applyPaymasterPrivacy();
        });
}

std::optional<qint64> PaymasterSendWidget::orderFeeCap() const
{
    const UniValue& original = m_send.view().sendTemplate.isArray()
        ? m_send.view().sendTemplate : m_send.view().restoredSendParams;
    if (!original.isArray() || original.size() != 7) return std::nullopt;
    const UniValue& options = original[6];
    if (!options.find_value("request_id").isStr() ||
        options.find_value("request_id").get_str() != m_send.view().requestId.toStdString() ||
        !options.find_value("maximum_paymaster_fee_cents").isNum()) return std::nullopt;
    return options.find_value("maximum_paymaster_fee_cents").getInt<qint64>();
}

bool PaymasterSendWidget::matchesProviderFirstReplacement(const QString& address, CAmount amount) const
{
    return m_providerFirstReplacement && address == m_providerFirstReplacement->recipient &&
        amount == m_providerFirstReplacement->amount &&
        m_providerFirstCheck->isChecked() &&
        m_privacyCombo->currentData().toString() == m_providerFirstReplacement->privacy &&
        !m_subtractPaymasterFeeCheck->isChecked() && !sendsAllSpendableDD() && paymasterOnlySelected();
}

QString PaymasterSendWidget::requestInvoiceVoucher(const QString& uri, const QString& address, CAmount amount_cents)
{
    const auto invoice = PaymasterQt::ParseInvoiceLink(uri);
    if (!invoice || !invoice->amount || invoice->address != address.toStdString() ||
        invoice->amount->value != amount_cents) {
        m_form.showWarning(DigiDollarSendWidget::tr("DigiDollar invoice"),
            DigiDollarSendWidget::tr("This payment must use the recipient and amount in the invoice."));
        return {};
    }
    const QPointer<PaymasterSendWidget> guard{this};
    const auto token = m_send.replyToken();
    bool accepted{false};
    const QString voucher = QInputDialog::getText(this, DigiDollarSendWidget::tr("Merchant voucher"),
        DigiDollarSendWidget::tr("Enter the private voucher supplied with this invoice."),
        QLineEdit::Password, {}, &accepted).trimmed();
    if (!guard || !m_send.accepts(token) || !accepted) return {};
    DigiDollar::Paymaster::MerchantVoucher decoded;
    std::string error;
    const std::string encoded = voucher.toStdString();
    const auto script = GetScriptForDestination(CDigiDollarAddress{invoice->address}.GetDigiDollarDestination());
    if (encoded.size() > DigiDollar::Paymaster::MerchantVoucher::MAX_SERIALIZED_SIZE * 2 ||
        !IsHex(encoded) || !DigiDollar::Paymaster::DecodeMerchantVoucher(ParseHex(encoded), decoded, error) ||
        !DigiDollar::Paymaster::ValidateMerchantVoucherReference(decoded, *invoice, script, error)) {
        m_form.showWarning(DigiDollarSendWidget::tr("Invalid merchant voucher"),
            DigiDollarSendWidget::tr("The voucher does not match this invoice. The payment was not authorized."));
        return {};
    }
    return voucher;
}

UniValue PaymasterSendWidget::buildPaymasterSendParams(const QString& address, CAmount amount_cents,
                                                      const QString& invoice_uri, const QString& voucher) const
{
    // Keep the exact original order through review, unlock, retries and
    // provider fallback. Re-reading editable controls here can change the
    // canonical request after Core has already reserved its inputs.
    const UniValue& original = m_send.view().sendTemplate.isArray()
        ? m_send.view().sendTemplate : m_send.view().restoredSendParams;
    if (original.isArray() && original.size() == 7 &&
        original[6].find_value("request_id").isStr() &&
        original[6].find_value("request_id").get_str() == m_send.view().requestId.toStdString()) {
        UniValue params{UniValue::VARR};
        for (size_t i = 0; i < 6; ++i)
            params.push_back(original[i]);
        UniValue options{UniValue::VOBJ};
        for (const auto& key : original[6].getKeys()) {
            if (key != "prepare_only" && key != "authorization_commitment" && key != "retry_transport") {
                options.pushKV(key, original[6].find_value(key));
            }
        }
        if (m_send.view().merchantVoucherRequired && !m_send.view().sendTemplate.isArray()) {
            if (invoice_uri.isEmpty() || voucher.isEmpty()) return {};
            options.pushKV("invoice_uri", invoice_uri.toStdString());
            options.pushKV("merchant_voucher", voucher.toStdString());
        }
        if (m_send.view().authorizationCommitment.isEmpty())
            options.pushKV("prepare_only", true);
        else
            options.pushKV("authorization_commitment", m_send.view().authorizationCommitment.toStdString());
        params.push_back(std::move(options));
        return params;
    }
    if (m_send.view().sessionPersisted) return UniValue{};
    const auto input = m_form.paymentInput();
    UniValue params{UniValue::VARR};
    params.push_back(address.toStdString());
    params.push_back(amount_cents);
    params.push_back(input.comment.toStdString());
    params.push_back(0);
    if (usesRecoveryReturnInputs()) {
        params.push_back(m_replacementInputs);
    } else if (!input.selected_inputs.empty()) {
        UniValue selected{UniValue::VARR};
        for (const COutPoint& outpoint : input.selected_inputs) {
            UniValue input{UniValue::VOBJ};
            input.pushKV("txid", outpoint.hash.GetHex());
            input.pushKV("vout", outpoint.n);
            selected.push_back(std::move(input));
        }
        params.push_back(std::move(selected));
    } else {
        params.push_back(UniValue{});
    }
    params.push_back("cents"); // Upstream amount_unit precedes Paymaster options.
    UniValue options{UniValue::VOBJ};
    const bool invoice = hasInvoiceLink();
    const bool linked = !invoice && matchesProviderFirstReplacement(address, amount_cents);
    // Paymaster preparation must never become direct-spend authorization.
    // Freeze the effective mode in the existing immutable request template.
    options.pushKV("fee_mode", preparesPaymasterPayment() ? "paymaster" : feeMode().toStdString());
    options.pushKV("request_id", m_send.view().requestId.toStdString());
    options.pushKV("maximum_paymaster_fee_cents", m_feeCapSpin->value());
    // The pinned alternate provider is the only attempt in this draft.
    options.pushKV("maximum_provider_attempts", usesRecoveryReturnInputs() || linked || invoice ? 1 : m_maxAttemptsSpin->value());
    options.pushKV("privacy", m_privacyCombo->currentData().toString().toStdString());
    options.pushKV("selection", m_selectionCombo->currentData().toString().toStdString());
    // A positive cached balance is only a fee-input candidate. Preserve the
    // chosen fallback pair while Core checks exact AUTO funding sufficiency.
    if (hasMatchingPaymasterOffer() && paymasterModeSelected() && !m_selectedOfferProvider.isEmpty()) {
        options.pushKV("preferred_provider_id", m_selectedOfferProvider.toStdString());
        options.pushKV("preferred_offer_id", m_selectedOfferId.toStdString());
    }
    if (providerFirstSelected()) {
        options.pushKV("signing_order", "provider_first");
    }
    if (invoice) {
        options.pushKV("invoice_uri", m_invoiceLink.toStdString());
        options.pushKV("merchant_voucher", m_invoiceVoucher.toStdString());
    }
    if (linked) {
        options.pushKV("previous_session_id", m_providerFirstReplacement->session_id.toStdString());
    }
    options.pushKV("subtract_paymaster_fee_from_amount", subtractFee());
    options.pushKV("send_all_spendable_dd", !invoice && sendsAllSpendableDD());
    if (m_send.view().authorizationCommitment.isEmpty()) {
        options.pushKV("prepare_only", true);
    } else {
        options.pushKV("authorization_commitment",
                       m_send.view().authorizationCommitment.toStdString());
    }
    params.push_back(std::move(options));
    return params;
}

void PaymasterSendWidget::executePaymasterRpcAsync(
    std::string command, UniValue params, WalletModel::RpcCallback callback, bool needs_unlock)
{
    executePaymasterRpcAsyncDetailed(std::move(command), std::move(params),
        [callback = std::move(callback)](UniValue result, WalletModel::RpcError error) mutable {
            callback(std::move(result), error.failed ? std::move(error.message) : QString{});
        }, needs_unlock);
}

void PaymasterSendWidget::executePaymasterRpcAsyncDetailed(
    std::string command, UniValue params, WalletModel::DetailedRpcCallback callback, bool needs_unlock)
{
    if (m_walletModel && !m_walletModel->isWalletViewSelected()) return;
    const auto token = m_send.replyToken();
    const bool session_request = command == "resolvepaymastersession" || command == "getdigidollarsendsession";
    const bool session_list = command == "listdigidollarsendsessions";
    QPointer<PaymasterSendWidget> guard{this};
    // The same UUID can be selected again. Drop a late error before it can
    // invalidate the newer observation. Discovery remains wallet-scoped.
    const auto current = [guard, token, session_request] {
        return guard && (session_request ? guard->m_send.accepts(token) : guard->m_send.view().walletGeneration == token.wallet);
    };
    WalletModel::DetailedRpcCallback bound =
        [guard, current, observing = session_request || session_list, callback = std::move(callback)](UniValue result, WalletModel::RpcError error) mutable {
            if (!current()) return;
            if (observing && error.failed) guard->m_send.observationFailed();
            callback(std::move(result), std::move(error));
        };
    if (needs_unlock && (m_paymasterAsyncRpcExecutorForTesting || m_paymasterRpcExecutorForTesting) && m_walletModel) {
        auto unlock = PaymasterQt::RequestUnlock(*m_walletModel);
        if (!current()) return;
        if (!unlock->isValid()) {
            UniValue data{UniValue::VOBJ};
            data.pushKV("paymaster_code", "PAYMASTER_WALLET_UNLOCK_CANCELLED");
            data.pushKV("disposition", "user_decision");
            bound({}, {true, 0, QStringLiteral("PAYMASTER_WALLET_UNLOCK_CANCELLED"), std::move(data)});
            return;
        }
        bound = [unlock = std::move(unlock), callback = std::move(bound)](UniValue result, WalletModel::RpcError error) mutable {
            unlock.reset();
            callback(std::move(result), std::move(error));
        };
    }
    if (m_paymasterAsyncRpcExecutorForTesting) {
        try {
            m_paymasterAsyncRpcExecutorForTesting(command, params,
                [bound](UniValue result, QString message) mutable {
                    bound(std::move(result), {!message.isEmpty(), 0, std::move(message), {}});
                });
        } catch (const UniValue& error) { bound({}, WalletModel::RpcError::fromRpc(error));
        } catch (const std::exception& error) { bound({}, {true, 0, QString::fromUtf8(error.what()), {}});
        } catch (...) { bound({}, {true, 0, DigiDollarSendWidget::tr("Unknown RPC error"), {}}); }
        return;
    }
    if (m_paymasterRpcExecutorForTesting) {
        UniValue result;
        WalletModel::RpcError error;
        try { result = m_paymasterRpcExecutorForTesting(command, params);
        } catch (const UniValue& rpc_error) { error = WalletModel::RpcError::fromRpc(rpc_error);
        } catch (const std::exception& exception) { error = {true, 0, QString::fromUtf8(exception.what()), {}};
        } catch (...) { error = {true, 0, DigiDollarSendWidget::tr("Unknown RPC error"), {}}; }
        bound(std::move(result), std::move(error));
        return;
    }
    if (!m_walletModel) {
        bound({}, {true, 0, DigiDollarSendWidget::tr("Wallet is not available"), {}});
        return;
    }
    if (needs_unlock) {
        PaymasterQt::ExecuteSigningRpcAsyncDetailed(*m_walletModel, std::move(command), std::move(params), [guard, current] { return current() && guard->m_walletModel; }, std::move(bound));
    } else {
        // These two adapters only read advertised offers/capabilities. Status
        // and finance calls can reconcile persistence and keep the default.
        WalletAsync::TaskOptions options;
        if (command == "getpaymasteroffers" || command == "getpaymasterclientinfo")
            options = {WalletAsync::TaskKind::READ, true};
        m_walletModel->executeRpcAsyncDetailed(std::move(command), std::move(params), std::move(bound), options);
    }
}

void PaymasterSendWidget::executePaymasterTransfer(
    const QString& address, CAmount amount_cents, bool allow_unlock, bool retry_transport,
    const QString& provider_commitment)
{
    // The first call prepares and authenticates an offer only. Signing is never
    // inferred from clicking Send: handlePaymasterResult requires the exact
    // authorization commitment and presents its approval separately.
    if (!m_walletModel) {
        reportPaymasterOperationNotStarted(DigiDollarSendWidget::tr("wallet is no longer available"));
        return;
    }
    if (m_send.view().busy) {
        reportPaymasterOperationNotStarted(
            DigiDollarSendWidget::tr("another Paymaster operation is still active"));
        return;
    }
    if (m_send.view().requestId.isEmpty()) {
        reportPaymasterOperationNotStarted(
            DigiDollarSendWidget::tr("no durable request is selected"));
        return;
    }
    // Reserve the operation before a wallet-unlock dialog can re-enter the
    // event loop. No Paymaster button or poll may start a second operation.
    QString invoice_uri, voucher;
    if (m_send.view().merchantVoucherRequired && !m_send.view().sendTemplate.isArray()) {
        if (m_privacy || !m_send.view().restoredSendParams.isArray()) return;
        const QPointer<PaymasterSendWidget> lifetime{this};
        const auto token = m_send.replyToken();
        setPaymasterBusy(true);
        bool accepted{false};
        invoice_uri = QInputDialog::getText(this, DigiDollarSendWidget::tr("Resume merchant payment"),
            DigiDollarSendWidget::tr("Enter the original DigiDollar invoice link. You will also need its private voucher."),
            QLineEdit::Normal, {}, &accepted).trimmed();
        if (!lifetime || !m_send.accepts(token)) return;
        if (accepted && !m_privacy) voucher = requestInvoiceVoucher(invoice_uri, address, amount_cents);
        if (!lifetime || !m_send.accepts(token)) return;
        setPaymasterBusy(false);
        if (voucher.isEmpty() || m_privacy || !m_walletModel) return;
    }
    // A canceled voucher prompt must not restore a live approval. Check the
    // original commitment and current capability after any modal interaction.
    if (!provider_commitment.isEmpty() && !m_send.resumeProviderSignature(provider_commitment)) return;
    const UniValue send_params = buildPaymasterSendParams(address, amount_cents, invoice_uri, voucher);
    m_invoiceVoucher.clear();
    if (!send_params.isArray() || send_params.size() != 7) {
        m_send.clearReview();
        reportPaymasterOperationNotStarted(DigiDollarSendWidget::tr(
            "The complete original order is unavailable. Keep this transfer and use its status, safe cancellation or recovery actions; current payment settings cannot reconstruct it."));
        return;
    }
    setPaymasterBusy(true);
    m_paymasterSessionFrame->show();
    m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Contacting Paymaster Network…"));
    QPointer<PaymasterSendWidget> guard{this};
    const auto token = m_send.startPreparation(send_params);
    updatePaymasterFocusMode();
    UniValue initial_params{UniValue::VARR};
    for (size_t i = 0; i < 6; ++i)
        initial_params.push_back(m_send.view().activeSendParams[i]);
    UniValue initial_options = m_send.view().activeSendParams[6];
    if (retry_transport) initial_options.pushKV("retry_transport", true);
    initial_params.push_back(std::move(initial_options));
    executePaymasterRpcAsyncDetailed("senddigidollar", std::move(initial_params),
                             [guard, address, amount_cents, token](UniValue result, WalletModel::RpcError error) {
                                 if (guard && guard->m_send.receivePreparation(token, !error.failed)) {
                                     if (PaymasterQt::StableCode(error) == QLatin1String("PAYMASTER_WALLET_UNLOCK_CANCELLED") && !guard->m_send.view().preparationCancelRequested) {
                                         guard->m_send.observationFailed();
                                         guard->m_paymasterStateValue->setText(DigiDollarSendWidget::tr("AWAITING_WALLET_UNLOCK"));
                                         guard->setPaymasterBusy(false);
                                         return;
                                     }
                                     if (!error.failed) {
                                         guard->updateHistoryWaitState();
                                     }
                                     guard->handlePaymasterResult(result, error, address,
                                                                  amount_cents);
                                 }
                             }, allow_unlock);
}

void PaymasterSendWidget::handlePaymasterResult(const UniValue& result, const QString& error,
                                                 const QString& address, CAmount amount_cents)
{
    handlePaymasterResult(result, WalletModel::RpcError{!error.isEmpty(), 0, error, {}}, address, amount_cents);
}

void PaymasterSendWidget::handlePaymasterResult(const UniValue& result, const WalletModel::RpcError& failure,
                                                 const QString& address, CAmount amount_cents)
{
    if (m_send.view().preparationCancelRequested) {
        // The prepare-only RPC has now returned. Remember any durable state,
        // but never review, unlock, sign or advance its late offer. A fresh Core
        // read must resolve even a failed/lost first reply before closing.
        if (!failure.failed) updatePaymasterSessionView(result);
        else m_send.observationFailed();
        setPaymasterBusy(false);
        finishPaymasterPreparationCancellation();
        return;
    }
    if (failure.failed) {
        handlePaymasterFailure(failure);
        return;
    }
    if (!applyPaymasterReplySnapshot(result)) return;
    applyPreparedPaymasterReply(result, address, amount_cents);
}

void PaymasterSendWidget::handlePaymasterFailure(const WalletModel::RpcError& failure)
{
    const QString& error = failure.message;
    // Retain a stable diagnostic when safe unsigned closure replaces the
    // technical panel. Do not log RPC payloads or arbitrary remote text.
    const QRegularExpression code_pattern{QStringLiteral("^PAYMASTER_[A-Z0-9_]{1,96}(?=$|[^A-Z0-9_])")};
    const auto code_match = code_pattern.match(error);
    if (code_match.hasMatch()) {
        LogPrintf("Paymaster client preparation/continuation failed: %s\n",
                  code_match.captured().toStdString());
    }
    const auto decision = m_send.failedReply(failure);
    if (PaymasterQt::StableCode(failure) == QLatin1String("PAYMASTER_AUTO_DIRECT_REQUIRES_EXPLICIT_DGB") &&
        PaymasterQt::Disposition(failure) == QLatin1String("retry_before_execution") &&
        !m_send.view().sessionPersisted) {
        // AUTO checks funding but never authorizes an ordinary direct send.
        // Confirm absence through Core before returning to the editable form;
        // leave the funding-mode selection and payment approval to the user.
        setPaymasterBusy(false);
        const QString instruction = DigiDollarSendWidget::tr(
            "Suitable DGB fee inputs are available. Choose Own DGB explicitly, then review and approve the direct payment. Automatic has not signed or sent this payment.");
        if (m_send.view().requestId.isEmpty()) {
            setPaymasterNotice(instruction, DigiDollarStatus::Kind::INFO);
        } else {
            closeUnusablePaymasterOffer(instruction, /*allow_cancel=*/false);
        }
        return;
    }
    if (decision.discard_uncreated_request) {
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr(
            "No Paymaster transfer was created. Any unsigned input reservation was released. You can prepare the payment again."));
        m_paymasterIdentityValue->setText(DigiDollarSendWidget::tr("No provider selected"));
        m_paymasterCostValue->setText(DigiDollarSendWidget::tr("No service fee reserved or authorized"));
        m_paymasterExpiryValue->setText(DigiDollarSendWidget::tr("—"));
        invalidatePaymasterOfferPreview();
    } else {
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Paymaster error: %1").arg(error));
    }
    stopPaymasterPolling();
    updatePaymasterFocusMode();
    if (!m_send.view().requestId.isEmpty()) {
        m_paymasterStateValue->setText(error); // Technical details only.
        setPaymasterBusy(false);
        const bool expired = error.contains(QStringLiteral("EXPIRED")) ||
                             error.contains(QStringLiteral("quote expired"), Qt::CaseInsensitive);
        const bool database_error = error.contains(QStringLiteral("PAYMASTER_SESSION_DATABASE_READ")) ||
                                    error.contains(QStringLiteral("PAYMASTER_SESSION_READ_FAILED")) ||
                                    error.contains(QStringLiteral("PAYMASTER_UNSUPPORTED_PERSISTED_VERSION"));
        QString reason = DigiDollarSendWidget::tr("The payment attempt could not be completed.");
        if (database_error)
            reason = DigiDollarSendWidget::tr("Wallet data could not be read reliably. Existing reservations and authorizations remain protected. Preserve the wallet backup and debug log; check the current status before continuing.");
        else if (error.startsWith(QStringLiteral("PAYMASTER_DD_INPUT_SELECTION_FAILED: ")))
            reason = DigiDollarSendWidget::tr("The payment and Paymaster fee cannot be funded with the current $DD inputs. %1")
                         .arg(error.mid(QStringLiteral("PAYMASTER_DD_INPUT_SELECTION_FAILED: ").size()));
        else if (error.contains(QStringLiteral("PAYMASTER_ANNOUNCEMENT_EXPIRING")))
            reason = DigiDollarSendWidget::tr("The published offer is too close to expiry to prepare a payment. Wait for a refreshed offer and try again.");
        else if (expired) reason = DigiDollarSendWidget::tr("The provider offer expired before the payment could continue.");
        else if (error.contains(QStringLiteral("PAYMASTER_NO_ELIGIBLE_OFFER")))
            reason = DigiDollarSendWidget::tr("No usable provider offer remains for this attempt.");
        else if (error.contains(QStringLiteral("PAYMASTER_PROXY_OR_ENDPOINT_UNREACHABLE")))
            reason = DigiDollarSendWidget::tr("The provider endpoint or your configured proxy could not be reached.");
        else if (error.contains(QStringLiteral("PAYMASTER_DIRECT_CONNECTION_FAILED")))
            reason = DigiDollarSendWidget::tr("The provider did not complete the offer exchange. It may be busy, an admission limit may have been reached, or the connection may have been interrupted.");
        else if (error.contains(QStringLiteral("PAYMASTER_INPUT_ALREADY_RESERVED")))
            reason = DigiDollarSendWidget::tr("The required funds are locked or reserved by another request. Check existing transfers before retrying.");
        // A database-read failure is not evidence of an unusable offer.
        // Reconcile read-only and retain the specific diagnosis inline.
        closeUnusablePaymasterOffer(reason, decision.allow_unsigned_cancel);
        return;
    }
    if (m_send.view().sessionPersisted && error.contains(QStringLiteral("PAYMASTER_NO_ELIGIBLE_OFFER"))) {
        if (!showPaymasterWarning(DigiDollarSendWidget::tr("Offer request ended"),
            DigiDollarSendWidget::tr("This request has no eligible remaining provider. An expired or rejected attempt cannot be reused. The saved request will now be checked; if it closed without payment authorization, you can start a new transfer.\n\nTechnical details: %1").arg(error))) return;
    } else {
        const QPointer<PaymasterSendWidget> lifetime{this};
        const auto token = m_send.replyToken();
        m_form.showBackendError(static_cast<int>(WalletModel::TransactionCreationFailed), error);
        if (!lifetime || !m_send.accepts(token)) return;
    }
    setPaymasterBusy(false);
    if (m_walletModel && !m_send.view().requestId.isEmpty()) {
        // A failed/lost first reply may follow a successful durable write.
        // Resolve this UUID before presenting a new transfer or cancellation.
        refreshPaymasterSessionState();
    }
    return;
}

bool PaymasterSendWidget::applyPaymasterReplySnapshot(const UniValue& result)
{
    const QPointer<PaymasterSendWidget> lifetime{this};
    const auto token = m_send.replyToken();
    QString decode_error;
    if (!updatePaymasterSessionView(result, &decode_error)) {
        stopPaymasterPolling();
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Paymaster status blocked: malformed Core response"));
        if (!showPaymasterWarning(
            DigiDollarSendWidget::tr("Paymaster status unavailable"),
            DigiDollarSendWidget::tr("Core returned an incomplete or inconsistent Paymaster session (%1). No automatic signing, retry or recovery will continue.")
                .arg(decode_error))) return false;
        setPaymasterBusy(false);
        return false;
    }
    const bool completed = handleAuthoritativePaymasterCompletion(result);
    if (!lifetime || !m_send.accepts(token)) return false;
    if (completed) {
        setPaymasterBusy(false);
        if (m_send.view().sessionState == QStringLiteral("FAILED")) {
            closeUnusablePaymasterOffer(DigiDollarSendWidget::tr("The provider offer could not be completed."));
        }
        return false;
    }
    const auto& resume = m_send.view().restoredSendParams;
    if (result.find_value("processed").isTrue() && resume.isArray() &&
        resume[6].find_value("signing_order").isStr() &&
        resume[6].find_value("signing_order").get_str() == "provider_first") {
        m_send.stopSendContinuation();
        setPaymasterBusy(false);
        refreshPaymasterSessionState();
        return false;
    }
    if (m_send.view().sessionState == QStringLiteral("MEMPOOL")) {
        // Submission is complete, but payment confirmation is still pending.
        // Continue read-only polling without requesting another signature.
        m_send.stopSendContinuation();
        setPaymasterBusy(false);
        schedulePaymasterPoll(/*state_changed=*/true);
        return false;
    }
    return true;
}

void PaymasterSendWidget::applyPreparedPaymasterReply(
    const UniValue& result, const QString& address, CAmount amount_cents)
{
    using PreparedEffect = PaymasterQt::SendController::PreparedEffect;
    const auto next = m_send.preparedReply(result);
    const QString& returned_commitment = next.commitment;
    if (next.effect == PreparedEffect::MALFORMED_COMMITMENT) {
        stopPaymasterPolling();
        m_send.clearReview();
        if (!showPaymasterWarning(
            DigiDollarSendWidget::tr("Paymaster authorization blocked"),
            DigiDollarSendWidget::tr("Core returned a malformed Paymaster authorization commitment. No signature or automatic retry will continue."))) return;
        setPaymasterBusy(false);
        return;
    }
    if (next.effect == PreparedEffect::CHANGED_COMMITMENT) {
        stopPaymasterPolling();
        m_send.clearReview();
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Paymaster authorization blocked: commitment changed or missing"));
        if (!showPaymasterWarning(
            DigiDollarSendWidget::tr("Paymaster authorization blocked"),
            DigiDollarSendWidget::tr("The wallet did not return the exact authorization commitment that was "
               "approved. No signature or automatic retry will continue. Review the "
               "current provider offer again."))) return;
        setPaymasterBusy(false);
        return;
    }
    if (next.effect == PreparedEffect::INVALID_AUTHORIZATION_FLAG) {
        stopPaymasterPolling();
        if (!showPaymasterWarning(
            DigiDollarSendWidget::tr("Paymaster authorization blocked"),
            DigiDollarSendWidget::tr("Core returned an invalid authorization-required flag. No signature or automatic retry will continue."))) return;
        setPaymasterBusy(false);
        return;
    }
    if (next.effect == PreparedEffect::MISSING_COMMITMENT) {
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Paymaster authorization blocked: missing exact commitment"));
        if (!showPaymasterWarning(
            DigiDollarSendWidget::tr("Paymaster authorization blocked"),
            DigiDollarSendWidget::tr("The prepared Paymaster transaction did not include its exact client "
               "authorization commitment. No Qt authorization will continue."))) return;
        setPaymasterBusy(false);
        return;
    }
    if (next.effect == PreparedEffect::REVIEW) {
        stopPaymasterPolling();
        const QPointer<PaymasterSendWidget> lifetime{this};
        const uint64_t wallet_generation = m_send.view().walletGeneration;
        const OfferReviewResult review = confirmPaymasterSelectionBeforeSigning(result, address);
        if (!lifetime || wallet_generation != m_send.view().walletGeneration || !m_walletModel) return;
        if (review != OfferReviewResult::ACCEPTED || m_privacy) {
            setPaymasterBusy(false);
            if (review == OfferReviewResult::EXPIRED) {
                closeUnusablePaymasterOffer(DigiDollarSendWidget::tr("The provider offer expired before payment approval."));
            } else if (review == OfferReviewResult::CANCELED && !m_privacy) {
                // Cancel is an explicit decision to leave this unsigned order.
                // Core must still prove cancellation safe before editing resumes.
                cancelUnsignedPaymasterSession(/*confirm=*/false);
            }
            return;
        }
        if (!m_send.acceptReview(returned_commitment, wallet_generation)) {
            setPaymasterBusy(false);
            return;
        }
        setPaymasterBusy(false);
        executePaymasterTransfer(address, amount_cents, /*allow_unlock=*/true);
        return;
    }
    if (next.effect == PreparedEffect::UNLOCK || next.effect == PreparedEffect::WAIT) {
        stopPaymasterPolling();
        setPaymasterBusy(false);
        if (next.effect == PreparedEffect::UNLOCK)
            executePaymasterTransfer(address, amount_cents, /*allow_unlock=*/true);
        return;
    }
    if (next.effect == PreparedEffect::RECONCILE_ARTIFACT) {
        // The send RPC may omit artifact metadata. Confirm the durable signed
        // artifact through the read-only envelope before continuing this live
        // request; a state label alone must not authorize another send.
        const auto continuation = m_send.savedContinuation();
        setPaymasterBusy(false);
        refreshPaymasterSessionForAction(QStringLiteral("refresh"),
            [guard = QPointer<PaymasterSendWidget>(this), continuation] {
                if (!guard) return;
                guard->m_send.restoreContinuation(continuation);
                guard->schedulePaymasterPoll(/*state_changed=*/false);
            });
        return;
    }
    setPaymasterBusy(false);
    schedulePaymasterPoll(/*state_changed=*/false);
    updatePaymasterFocusMode();
}

bool PaymasterSendWidget::updatePaymasterSessionView(
    const UniValue& result, QString* decode_error)
{
    PaymasterSessionSnapshot snapshot;
    QString error;
    if (!PaymasterQt::SendController::decodeSnapshot(result, snapshot, error)) {
        m_send.observationFailed();
        updatePaymasterFocusMode();
        if (decode_error) *decode_error = error;
        return false;
    }
    const QString previous_state = m_send.view().sessionState;
    if (!m_send.applySnapshot(snapshot, decode_error)) {
        updatePaymasterFocusMode();
        return false;
    }
    if (m_send.view().sessionPersisted) m_unverifiedRequestIds.removeAll(m_send.view().requestId);
    if (snapshot.authoritative && snapshot.allowed_actions_known) m_paymasterRecheckRequired = false;
    if (m_paymasterNoticeClearOnObservation && snapshot.authoritative &&
        !snapshot.confirmation_state.isEmpty() && snapshot.confirmation_state != QStringLiteral("unknown")) {
        setPaymasterNotice({});
    }
    if (snapshot.allowed_actions.contains(QStringLiteral("resume")) &&
        !m_send.view().sendTemplate.isArray() && !m_send.view().restoredSendParams.isArray()) {
        setPaymasterNotice(DigiDollarSendWidget::tr(
            "The original payment settings are unavailable. Check this transfer's status and use only the cancellation or recovery actions currently offered; current payment settings cannot restore this order."));
    }
    m_paymasterSessionFrame->show();

    QString status = snapshot.pending_phase.isEmpty()
        ? snapshot.state
        : DigiDollarSendWidget::tr("%1 — %2").arg(snapshot.state, snapshot.pending_phase);
    if (!snapshot.broadcast_state.isEmpty() ||
        !snapshot.confirmation_state.isEmpty()) {
        status += DigiDollarSendWidget::tr(" · broadcast: %1 · confirmation: %2")
            .arg(snapshot.broadcast_state.isEmpty()
                     ? DigiDollarSendWidget::tr("unknown") : snapshot.broadcast_state,
                 snapshot.confirmation_state.isEmpty()
                     ? DigiDollarSendWidget::tr("unknown") : snapshot.confirmation_state);
    }
    const UniValue& transport_state = result.find_value("transport").find_value("state");
    m_paymasterTransportState = transport_state.isStr() ? QString::fromStdString(transport_state.get_str()) : QString{};
    if (transport_state.isStr() && !IsTerminalPaymasterState(snapshot.state)) {
        const std::string& state = transport_state.get_str();
        if (state == "waiting_capacity") {
            status = DigiDollarSendWidget::tr("Waiting for a free payment connection");
        } else if (state == "connecting" || state == "handshaking") {
            status = DigiDollarSendWidget::tr("Connecting to the selected provider");
        }
    }
    m_paymasterStateValue->setText(status);
    m_paymasterIdentityValue->setText(snapshot.provider_id.isEmpty()
        ? DigiDollarSendWidget::tr("Provider not selected yet")
        : DigiDollarSendWidget::tr("Selected provider · %1…").arg(snapshot.provider_id.left(12)));
    m_paymasterIdentityValue->setToolTip(
        snapshot.provider_id.isEmpty() ? QString{} :
        DigiDollarSendWidget::tr("Provider: %1\nPolicy: %2")
            .arg(snapshot.provider_id, snapshot.policy_hash));
    if (snapshot.has_costs) {
        QString costs = DigiDollarSendWidget::tr("Recipient %1 + service fee %2 = %3 maximum wallet outflow (limit %4)")
            .arg(formatCents(snapshot.payment_cents),
                 DigiDollarSendWidget::tr("%1 (≈ %2%)").arg(formatCents(snapshot.service_fee_cents), PaymasterEffectivePercent(snapshot.service_fee_cents, snapshot.payment_cents)),
                 formatCents(snapshot.total_cents),
                 orderFeeCap() ? formatCents(*orderFeeCap()) : DigiDollarSendWidget::tr("unavailable"));
        const UniValue& session = result.find_value("session");
        qint64 network_fee{0};
        if (ReadInt64(session.isObject() ? session : result, "network_fee_satoshis", network_fee) &&
            network_fee > 0 && MoneyRange(network_fee)) {
            costs += QLatin1Char('\n') + DigiDollarSendWidget::tr("DGB miner fee paid by the provider: %1")
                .arg(DigiByteUnits::formatWithUnit(DigiByteUnits::Unit::DGB, network_fee));
        }
        m_paymasterCostValue->setText(costs);
    } else {
        m_paymasterCostValue->setText(DigiDollarSendWidget::tr("Exact service fee not available in this status snapshot"));
    }
    if (snapshot.has_expiry) {
        m_paymasterExpiryValue->setText(
            QDateTime::fromSecsSinceEpoch(snapshot.expires_at)
                .toLocalTime().toString(Qt::ISODate));
    } else {
        m_paymasterExpiryValue->setText(DigiDollarSendWidget::tr("—"));
    }
    if (IsTerminalPaymasterState(m_send.view().sessionState)) {
        stopPaymasterPolling();
    } else if (previous_state != m_send.view().sessionState) {
        m_send.resetPollDelay();
    }
    updatePaymasterFocusMode();
    applyPaymasterPrivacy();
    if (m_walletModel && previous_state != m_send.view().sessionState &&
        m_send.view().sessionState == QStringLiteral("MEMPOOL") &&
        m_send.view().broadcastState == QStringLiteral("accepted_mempool") &&
        IsCanonicalNonNullPaymasterHash(m_send.view().transactionId)) {
        // The payment is visible as pending before it confirms. Repeated
        // observations must not restart the same history read every poll.
        Q_EMIT m_walletModel->digiDollarChanged();
    }
    return true;
}

bool PaymasterSendWidget::handleAuthoritativePaymasterCompletion(
    const UniValue& result)
{
    using CompletionKind = PaymasterQt::SendController::CompletionKind;
    const auto completion = m_send.completion(result);
    if (completion.kind == CompletionKind::NONE) return false;
    if (completion.kind == CompletionKind::PRUNED_CLOSED) {
        stopPaymasterPolling();
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Request closed; detailed payment history is no longer retained"));
        m_send.markNoticeShown();
        applyPaymasterPrivacy();
        return true;
    }
    stopPaymasterPolling();
    m_send.stopRecovery();
    const QPointer<PaymasterSendWidget> guard{this};
    const auto token = m_send.replyToken();
    const uint64_t observation_revision = m_sessionObservationRevision;
    const auto current = [guard, token] { return guard && guard->m_send.accepts(token); };
    if (completion.kind == CompletionKind::ATTENTION || completion.kind == CompletionKind::UNSIGNED_CLOSED) {
        if (completion.kind == CompletionKind::UNSIGNED_CLOSED) {
            m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Unsigned request closed; no payment was sent"));
            m_send.markNoticeShown();
            applyPaymasterPrivacy();
            return true;
        }
        if (!m_send.view().terminalNoticeShown) {
            m_paymasterStateValue->setText(
                DigiDollarSendWidget::tr("Paymaster transfer requires attention; no successful transfer was reported"));
            applyPaymasterPrivacy();
            m_send.markNoticeShown();
        }
        schedulePaymasterPoll(/*state_changed=*/false);
        return true;
    }
    if (completion.kind == CompletionKind::ALREADY_SHOWN) return true;

    if (completion.kind == CompletionKind::PAYMENT || completion.kind == CompletionKind::PAYMENT_UNVERIFIED) {
        if (completion.kind == CompletionKind::PAYMENT_UNVERIFIED) {
            m_paymasterStateValue->setText(
                DigiDollarSendWidget::tr("Recipient payment confirmation is unavailable"));
            m_form.showWarning(
                DigiDollarSendWidget::tr("Paymaster payment status unavailable"),
                DigiDollarSendWidget::tr("The stored session state alone does not prove payment. A current validated recipient amount, transaction and local confirmation are required; retained details may be unavailable."));
            if (current()) m_send.markNoticeShown();
            return true;
        }
        setPaymasterNotice(QString{});
        if (m_walletModel) Q_EMIT m_walletModel->digiDollarChanged();
        if (!current() || observation_revision != m_sessionObservationRevision) return true;
        m_form.showSuccess(m_send.view().transactionId, completion.recipient_cents / 100.0, /*confirmed=*/true);
        if (!current()) return true;
        m_send.markNoticeShown();
        if (observation_revision != m_sessionObservationRevision) return true;
        m_form.onClearClicked();
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Original payment confirmed"));
        m_form.updateBalance();
        return true;
    }

    if (completion.kind == CompletionKind::RECOVERY_UNVERIFIED) {
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Recovery confirmation is unavailable"));
        m_form.showWarning(
            DigiDollarSendWidget::tr("Paymaster recovery status unavailable"),
            DigiDollarSendWidget::tr("This session is closed, but its recovery transaction is not currently confirmed by the local wallet observation."));
        if (current()) m_send.markNoticeShown();
        return true;
    }
    if (completion.kind == CompletionKind::RECOVERY_MISMATCH) {
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Recovery status blocked: inconsistent confirmation"));
        m_form.showWarning(
            DigiDollarSendWidget::tr("Paymaster recovery status unavailable"),
            DigiDollarSendWidget::tr("Core reported a safely canceled session without one matching confirmed recovery transaction id."));
        if (current()) m_send.markNoticeShown();
        return true;
    }

    setPaymasterNotice(QString{});
    m_paymasterStateValue->setText(
        DigiDollarSendWidget::tr("Recovery confirmed; reserved inputs are safely resolved"));
    m_form.updateBalance();
    applyPaymasterPrivacy();
    m_form.showDialog(
        QMessageBox::Information,
        DigiDollarSendWidget::tr("Paymaster recovery confirmed"),
        m_privacy
            ? DigiDollarSendWidget::tr("The Paymaster recovery is confirmed. Details are hidden while privacy mode is enabled.")
            : DigiDollarSendWidget::tr("The Paymaster recovery transaction is confirmed.\n\nRecovery transaction ID: %1")
                  .arg(m_send.view().recoveryTransactionId));
    if (current()) m_send.markNoticeShown();
    return true;
}

PaymasterConfirmationSelection PaymasterSendWidget::paymasterConfirmationSelection(
    const UniValue& result, const QString& address) const
{
    Q_UNUSED(address)
    const auto string_value = [&result](const char* key) {
        const UniValue& value = result.find_value(key);
        return value.isStr() ? QString::fromStdString(value.get_str()) : QString{};
    };
    PaymasterConfirmationSelection selection;
    selection.provider_id = string_value("provider_id");
    selection.offer_id = string_value("offer_id");
    selection.policy_hash = string_value("policy_hash");
    selection.funding_model = string_value("funding_model");
    selection.recipient = string_value("to_address");
    selection.authorization_commitment = string_value("authorization_commitment");
    ReadInt64(result, "payment_cents", selection.payment_cents);
    ReadInt64(result, "service_fee_cents", selection.service_fee_cents);
    ReadInt64(result, "user_total_cents", selection.user_total_cents);
    ReadInt64(result, "expires_at", selection.expires_at);
    return selection;
}

PaymasterSendWidget::OfferReviewResult PaymasterSendWidget::confirmPaymasterSelectionBeforeSigning(
    const UniValue& result, const QString& address)
{
    if (!m_walletModel || !m_walletModel->isWalletViewSelected()) return OfferReviewResult::BLOCKED;
    if (m_privacy) {
        m_form.showWarning(
            DigiDollarSendWidget::tr("Paymaster authorization paused"),
            DigiDollarSendWidget::tr("Disable privacy mode to review the exact recipient, provider, amount and authorization commitment before signing."));
        return OfferReviewResult::BLOCKED;
    }
    // Display values are taken from Core's bound selection, not recomputed from
    // the currently visible widgets. Any provider, model, recipient, amount, or
    // fee change therefore produces a new commitment and another confirmation.
    const PaymasterConfirmationSelection selection =
        paymasterConfirmationSelection(result, address);
    if (!selection.IsComplete() || selection.recipient != address) {
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Paymaster authorization blocked: incomplete exact offer details"));
        m_form.showWarning(
            DigiDollarSendWidget::tr("Paymaster authorization blocked"),
            DigiDollarSendWidget::tr("The exact provider, offer, policy, funding model, recipient, amount, "
                                     "service fee, total outflow, unexpired validity or validated authorization commitment was "
                                     "not returned consistently by the wallet. "
                                     "No Qt authorization will continue until those details are available."));
        return OfferReviewResult::BLOCKED;
    }
    if (selection.expires_at <= QDateTime::currentSecsSinceEpoch()) return OfferReviewResult::EXPIRED;
    if (!m_send.view().confirmationGuard.RequiresConfirmation(selection)) return OfferReviewResult::ACCEPTED;

    QStringList changed_fields;
    for (const QString& field : m_send.view().confirmationGuard.ChangedFields(selection)) {
        if (field == QStringLiteral("provider"))
            changed_fields.push_back(DigiDollarSendWidget::tr("provider"));
        else if (field == QStringLiteral("offer"))
            changed_fields.push_back(DigiDollarSendWidget::tr("offer"));
        else if (field == QStringLiteral("policy"))
            changed_fields.push_back(DigiDollarSendWidget::tr("provider policy"));
        else if (field == QStringLiteral("funding_model"))
            changed_fields.push_back(DigiDollarSendWidget::tr("funding model"));
        else if (field == QStringLiteral("recipient"))
            changed_fields.push_back(DigiDollarSendWidget::tr("recipient"));
        else if (field == QStringLiteral("amount"))
            changed_fields.push_back(DigiDollarSendWidget::tr("amount"));
        else if (field == QStringLiteral("service_fee"))
            changed_fields.push_back(DigiDollarSendWidget::tr("service fee"));
        else if (field == QStringLiteral("total"))
            changed_fields.push_back(DigiDollarSendWidget::tr("total wallet outflow"));
        else if (field == QStringLiteral("expiry"))
            changed_fields.push_back(DigiDollarSendWidget::tr("offer expiry"));
        else if (field == QStringLiteral("authorization_commitment")) {
            changed_fields.push_back(DigiDollarSendWidget::tr("transaction or capacity commitment"));
        }
    }
    qint64 network_fee{0};
    const QString provider_fee = ReadInt64(result, "network_fee_satoshis", network_fee) &&
        network_fee > 0 && MoneyRange(network_fee)
        ? DigiDollarSendWidget::tr("DGB miner fee paid by the provider: %1")
              .arg(DigiByteUnits::formatWithUnit(DigiByteUnits::Unit::DGB, network_fee)) + QLatin1Char('\n')
        : QString{};
    const QString prompt = DigiDollarSendWidget::tr("Wallet: %1\n").arg(m_walletModel->getDisplayName()) +
                           DigiDollarSendWidget::tr(
                               "Review the exact Paymaster offer before your wallet signs:\n\n"
                               "Provider: %1\nPayment model: %2\nRecipient: %3\n\n"
                               "Total $DD outflow: %6\nRecipient receives: %4\nProvider receives: %5\n%8\n"
                               "Valid until: %7\n\nContinue to wallet unlock and signature?\n"
                               "Cancel closes this unsigned request and returns to payment settings after Core confirms that cancellation is safe.")
                               .arg(selection.provider_id, friendlyFundingModel(selection.funding_model), selection.recipient)
                               .arg(formatCents(selection.payment_cents))
                               .arg(DigiDollarSendWidget::tr("%1 (≈ %2%)").arg(formatCents(selection.service_fee_cents), PaymasterEffectivePercent(selection.service_fee_cents, selection.payment_cents)))
                               .arg(formatCents(selection.user_total_cents))
                               .arg(QDateTime::fromSecsSinceEpoch(selection.expires_at)
                                        .toLocalTime()
                                        .toString(Qt::ISODate))
                               .arg(provider_fee);
    const QString details = DigiDollarSendWidget::tr("Technical authorization commitment: %1\nNew or changed fields: %2")
        .arg(selection.authorization_commitment, changed_fields.join(DigiDollarSendWidget::tr(", ")));
    const uint64_t wallet_generation = m_send.view().walletGeneration;
    QElapsedTimer elapsed;
    const QPointer<PaymasterSendWidget> lifetime{this};
    elapsed.start();
    const qint64 initial_seconds = selection.expires_at - QDateTime::currentSecsSinceEpoch();
    const auto remaining = [&] {
        // A wall-clock rollback must not extend this reviewed offer.
        return std::max<qint64>(0, std::min(selection.expires_at - QDateTime::currentSecsSinceEpoch(),
                                          initial_seconds - elapsed.elapsed() / 1000));
    };
    const auto countdown = [&] {
        return DigiDollarSendWidget::tr("Time until offer expires: %1 seconds").arg(remaining());
    };
    QMessageBox::StandardButton answer{QMessageBox::Cancel};
    if (m_form.m_dialogHandlerForTesting) {
        answer = m_form.showDialog(QMessageBox::Question,
            DigiDollarSendWidget::tr("Confirm exact Paymaster authorization"), prompt + QStringLiteral("\n\n") + countdown() + QStringLiteral("\n\n") + details,
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    } else {
        QMessageBox dialog(QMessageBox::Question,
            DigiDollarSendWidget::tr("Confirm exact Paymaster authorization"), prompt,
            QMessageBox::Yes | QMessageBox::Cancel, &m_form);
        dialog.setObjectName("paymasterOfferReviewDialog");
        dialog.setTextFormat(Qt::PlainText);
        dialog.setDefaultButton(QMessageBox::Cancel);
        dialog.setDetailedText(details);
        dialog.button(QMessageBox::Yes)->setText(DigiDollarSendWidget::tr("Approve payment"));
        dialog.setInformativeText(countdown());
        QTimer timer(&dialog);
        timer.setInterval(200);
        connect(&timer, &QTimer::timeout, &dialog, [&] {
            if (!lifetime || wallet_generation != m_send.view().walletGeneration || !m_walletModel || m_privacy) {
                dialog.reject();
                return;
            }
            dialog.setInformativeText(countdown());
            if (remaining() == 0) {
                dialog.button(QMessageBox::Yes)->setEnabled(false);
                dialog.reject();
            }
        });
        timer.start();
        answer = static_cast<QMessageBox::StandardButton>(dialog.exec());
    }
    if (!lifetime || wallet_generation != m_send.view().walletGeneration || !m_walletModel || m_privacy) return OfferReviewResult::BLOCKED;
    if (remaining() == 0) return OfferReviewResult::EXPIRED;
    if (answer != QMessageBox::Yes) {
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Canceling the unsigned request before returning to payment settings…"));
        return OfferReviewResult::CANCELED;
    }
    return m_send.confirmSelection(selection, wallet_generation, QDateTime::currentSecsSinceEpoch()) ? OfferReviewResult::ACCEPTED : OfferReviewResult::BLOCKED;
}

bool PaymasterSendWidget::canContinueActivePaymasterSend() const
{
    return m_send.canContinue(m_walletModel != nullptr);
}

void PaymasterSendWidget::pollPaymasterSession()
{
    using Effect = PaymasterQt::SendController::Effect;
    const auto operation = m_send.beginPoll({m_walletModel != nullptr,
        m_walletModel && m_walletModel->digiDollarHistoryRefreshInProgress()});
    switch (operation.effect) {
    case Effect::NONE:
        return;
    case Effect::RETRY:
        continuePaymasterRetry();
        return;
    case Effect::TIMED_OUT:
        observePaymasterOutcome();
        return;
    case Effect::WAIT_HISTORY:
        updateHistoryWaitState();
        schedulePaymasterPoll(/*state_changed=*/false);
        return;
    case Effect::CLOSE_UNSIGNED:
        closeUnusablePaymasterOffer(DigiDollarSendWidget::tr("Payment preparation did not complete within two minutes."), /*allow_cancel=*/true);
        return;
    case Effect::RECOVER:
        setPaymasterBusy(true);
        executePaymasterRpcAsyncDetailed("resolvepaymastersession", operation.params,
            [guard = QPointer<PaymasterSendWidget>(this)](UniValue result, PaymasterQt::RpcError error) {
                if (guard) guard->handleAlternativePaymasterRecoveryResult(result, error);
            });
        return;
    case Effect::CONTINUE: {
        // Execute the exact request selected by the controller. A timer never
        // supplies another authorization, UUID, fee limit or transport retry.
        const UniValue params = operation.params;
        const QString address = QString::fromStdString(params[0].get_str());
        const CAmount amount_cents = params[1].getInt<int64_t>();
        setPaymasterBusy(true);
        const auto token = operation.token;
        executePaymasterRpcAsyncDetailed("senddigidollar", params,
            [guard = QPointer<PaymasterSendWidget>(this), address, amount_cents, token](UniValue result, WalletModel::RpcError error) {
                if (!guard || !guard->m_send.receiveContinuation(token)) return;
                guard->handlePaymasterResult(result, error, address, amount_cents);
            });
        return;
    }
    case Effect::OBSERVE:
        refreshPaymasterSessionForAction(QStringLiteral("refresh"),
            [guard = QPointer<PaymasterSendWidget>(this)] {
                if (guard) guard->schedulePaymasterPoll(/*state_changed=*/false);
            });
        return;
    }
}

void PaymasterSendWidget::refreshPaymasterSessionState()
{
    // Polling observes durable state only. It does not authorize retries,
    // provider changes, cancellation, or recovery; those actions remain gated
    // by the artifact/state fields returned by resolvepaymastersession.
    if (!m_walletModel || m_send.view().busy || m_send.view().requestId.isEmpty()) {
        reportPaymasterOperationNotStarted(
            !m_walletModel ? DigiDollarSendWidget::tr("wallet is no longer available") :
            m_send.view().busy ? DigiDollarSendWidget::tr("another Paymaster operation is still active") :
                              DigiDollarSendWidget::tr("no durable session is selected"));
        return;
    }
    if (canContinueActivePaymasterSend() || m_send.view().activeRetryRequest == m_send.view().requestId) {
        pollPaymasterSession();
        return;
    }
    refreshPaymasterSessionForAction(
        QStringLiteral("refresh"),
        [guard = QPointer<PaymasterSendWidget>(this)] {
            if (guard) guard->schedulePaymasterPoll(/*state_changed=*/true);
        });
}

void PaymasterSendWidget::observePaymasterOutcome()
{
    // Stop transport/signing continuations, then observe the same durable session.
    // A timeout never grants authority to release inputs or create another spend.
    stopPaymasterPolling();
    m_send.observeOnly();
    setPaymasterNotice(DigiDollarSendWidget::tr(
        "The outcome is still unclear. Status checks continue automatically; no new payment is sent. "
        "Your reserved funds remain protected. You can review a return to this wallet when Core offers it; "
        "any recovery fee and signature require your approval."));
    schedulePaymasterPoll(/*state_changed=*/false);
}

void PaymasterSendWidget::stopPaymasterPolling()
{
    m_send.stop();
    m_paymasterPollTimer->stop();
    m_paymasterPollTimer->setProperty("paymasterPollScheduled", false);
}

void PaymasterSendWidget::schedulePaymasterPoll(bool state_changed)
{
    const int delay = m_send.nextPoll(state_changed);
    m_paymasterPollTimer->setProperty("paymasterPollScheduled", delay != 0);
    if (delay == 0) {
        m_paymasterPollTimer->stop();
        return;
    }
    m_paymasterPollTimer->start(delay);
    updatePaymasterFocusMode();
}

void PaymasterSendWidget::queuePaymasterSessionObservation(bool include_active)
{
    if (!m_walletModel || !m_walletModel->isWalletViewSelected() || m_send.view().requestId.isEmpty() || !m_send.view().sessionPersisted ||
        (!include_active && !IsTerminalPaymasterState(m_send.view().sessionState) && !m_closeSessionAfterObservation)) return;
    // The table's confirmation signal also covers same-height reorgs and is
    // emitted even when this wallet's ownership balance does not change.
    // Revoke cached closure immediately; the following read owns no signing,
    // provider retry or recovery continuation.
    ++m_sessionObservationRevision;
    m_sessionObservationPending = true;
    m_send.observationFailed();
    stopPaymasterPolling();
    m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Checking current payment or recovery confirmation…"));
    updatePaymasterFocusMode();
    schedulePaymasterSessionObservation();
}

void PaymasterSendWidget::schedulePaymasterSessionObservation()
{
    if (!m_sessionObservationPending || m_sessionObservationScheduled || !m_walletModel ||
        m_send.view().busy || m_walletModel->digiDollarHistoryRefreshInProgress() ||
        !m_walletModel->digiDollarHistoryRefreshError().isEmpty()) return;
    m_sessionObservationScheduled = true;
    const auto token = m_send.replyToken();
    const QPointer<PaymasterSendWidget> guard{this};
    QTimer::singleShot(0, this, [this, token, guard] {
        if (token.wallet != m_send.view().walletGeneration) return;
        m_sessionObservationScheduled = false;
        if (token.request_id != m_send.view().requestId) {
            schedulePaymasterSessionObservation();
            return;
        }
        if (!m_sessionObservationPending || !m_walletModel || m_send.view().busy ||
            m_walletModel->digiDollarHistoryRefreshInProgress() ||
            !m_walletModel->digiDollarHistoryRefreshError().isEmpty()) return;
        m_sessionObservationPending = false;
        observePaymasterSession(QStringLiteral("refresh"),
            [guard](bool closed) {
                if (!guard) return;
                const bool close_requested = guard->m_closeSessionAfterObservation;
                guard->m_closeSessionAfterObservation = false;
                if (closed && close_requested) guard->clearCompletedPaymasterSession();
                else if (!closed) guard->schedulePaymasterPoll(/*state_changed=*/true);
            });
    });
}

void PaymasterSendWidget::observePaymasterSession(
    const QString& required_action, std::function<void(bool)> continuation)
{
    if (!m_walletModel) {
        reportPaymasterOperationNotStarted(DigiDollarSendWidget::tr("wallet is no longer available"));
        return;
    }
    if (m_send.view().busy) {
        reportPaymasterOperationNotStarted(
            DigiDollarSendWidget::tr("another Paymaster operation is still active"));
        return;
    }
    if (m_send.view().requestId.isEmpty() ||
        (!m_send.view().sessionPersisted && required_action != QStringLiteral("refresh"))) {
        reportPaymasterOperationNotStarted(
            DigiDollarSendWidget::tr("no durable session is selected"));
        return;
    }
    UniValue lookup{UniValue::VOBJ};
    lookup.pushKV("request_id", m_send.view().requestId.toStdString());
    UniValue params{UniValue::VARR};
    params.push_back(std::move(lookup));
    params.push_back("refresh");
    // Explicit session actions supersede the in-memory live continuation.
    m_send.clearContinuations();
    setPaymasterBusy(true);
    const uint64_t observation_revision = m_sessionObservationRevision;
    const auto token = m_send.replyToken();
    QPointer<PaymasterSendWidget> guard{this};
    executePaymasterRpcAsyncDetailed("resolvepaymastersession", std::move(params),
        [guard, token, required_action, observation_revision,
         continuation = std::move(continuation)](
            UniValue result, WalletModel::RpcError error) mutable {
            if (!guard || !guard->m_send.accepts(token)) return;
            if (observation_revision != guard->m_sessionObservationRevision) {
                // A chain notification overtook this read, including while a
                // modal result notice was open. Keep the explicit close intent
                // but obtain a new observation before honoring it.
                guard->m_send.observationFailed();
                guard->m_sessionObservationPending = true;
                guard->setPaymasterBusy(false);
                return;
            }
            if (error.failed) {
                guard->m_closeSessionAfterObservation = false;
                if (required_action == QStringLiteral("refresh")) {
                    if (guard->m_send.observeAbsence(error)) {
                        guard->clearClosedPaymasterSession();
                        guard->invalidatePaymasterOfferPreview();
                        guard->setPaymasterNotice(DigiDollarSendWidget::tr("No Paymaster transfer was created."), DigiDollarStatus::Kind::INFO);
                        return;
                    }
                    if (guard->m_send.missingUnverified()) {
                        guard->stopPaymasterPolling();
                        guard->setPaymasterNotice(DigiDollarSendWidget::tr(
                                                      "This wallet cannot verify the request. Leaving this view does not cancel a payment or release funds."),
                                                  DigiDollarStatus::Kind::ACTION, /*clear_on_observation=*/true);
                        guard->setPaymasterBusy(false);
                        return;
                    }
                    guard->setPaymasterNotice(DigiDollarSendWidget::tr(
                        "Status is temporarily unavailable. Checks continue automatically; the existing payment and its reserved funds remain protected."),
                        DigiDollarStatus::Kind::ACTION, /*clear_on_observation=*/true);
                    guard->setPaymasterBusy(false);
                    guard->schedulePaymasterPoll(/*state_changed=*/false);
                    return;
                }
                if (!guard->showPaymasterWarning(DigiDollarSendWidget::tr("Paymaster status unavailable"), error.message)) return;
                if (!guard || !guard->m_send.accepts(token)) return;
                guard->setPaymasterBusy(false);
                return;
            }
            QString decode_error;
            if (!guard->updatePaymasterSessionView(result, &decode_error)) {
                guard->m_closeSessionAfterObservation = false;
                guard->stopPaymasterPolling();
                if (!guard->showPaymasterWarning(
                    DigiDollarSendWidget::tr("Paymaster status unavailable"),
                    DigiDollarSendWidget::tr("Core returned an incomplete or inconsistent Paymaster session (%1). No action was performed.")
                        .arg(decode_error))) return;
                if (!guard || !guard->m_send.accepts(token)) return;
                guard->setPaymasterBusy(false);
                return;
            }
            const bool terminal_handled =
                guard->handleAuthoritativePaymasterCompletion(result);
            if (!guard || !guard->m_send.accepts(token)) return;
            if (observation_revision != guard->m_sessionObservationRevision) {
                guard->m_send.observationFailed();
                guard->m_sessionObservationPending = true;
                guard->setPaymasterBusy(false);
                return;
            }
            const bool attention_state =
                guard->m_send.view().sessionState == QStringLiteral("FAILED") ||
                guard->m_send.view().sessionState == QStringLiteral("CONFLICTED");
            guard->setPaymasterBusy(false);
            if (continuation) continuation(terminal_handled && (!attention_state || guard->m_send.view().unsignedClosed ||
                guard->m_send.allows(QStringLiteral("dismiss"))));
        });
}

void PaymasterSendWidget::refreshPaymasterSessionForAction(
    const QString& required_action, std::function<void()> continuation)
{
    observePaymasterSession(required_action,
        [guard = QPointer<PaymasterSendWidget>(this), required_action,
         continuation = std::move(continuation)](bool closed) {
            if (!guard) return;
            if (closed) {
                if (guard->m_send.view().unsignedClosed && required_action == QStringLiteral("abandon_unsigned"))
                    guard->clearUnsignedPaymasterSession();
                return;
            }
            if (!guard->m_send.allows(required_action)) {
                if (!guard->showPaymasterWarning(
                    DigiDollarSendWidget::tr("Paymaster action no longer available"),
                    DigiDollarSendWidget::tr("Core no longer allows this action for the refreshed session. No wallet mutation was performed."))) return;
                return;
            }
            if (continuation) continuation();
        });
}

void PaymasterSendWidget::requestPaymasterFeeReplacement(const std::string& action, UniValue options,
    std::function<void(UniValue)> completed)
{
    const auto& view = m_send.view();
    if (!m_walletModel || view.busy || view.requestId.isEmpty() || m_privacy) return;
    UniValue lookup{UniValue::VOBJ};
    lookup.pushKV("request_id", view.requestId.toStdString());
    UniValue params{UniValue::VARR};
    params.push_back(std::move(lookup));
    params.push_back(action);
    params.push_back(std::move(options));
    const auto token = m_send.replyToken();
    setPaymasterBusy(true);
    executePaymasterRpcAsync("resolvepaymastersession", std::move(params),
        [guard = QPointer<PaymasterSendWidget>(this), token, completed = std::move(completed)](
            UniValue result, QString error) {
            if (!guard || !guard->m_send.accepts(token)) return;
            guard->setPaymasterBusy(false);
            if (!guard || !guard->m_send.accepts(token)) return;
            if (!error.isEmpty()) {
                guard->showPaymasterWarning(DigiDollarSendWidget::tr("Miner fee replacement"), error);
            } else if (!guard->m_privacy && completed) {
                completed(std::move(result));
            }
            // Each replacement RPC pauses polling. At the end of the sequence
            // (including cancellation or a lost reply), observe Core again.
            // A pending successor owns the next observation until it returns.
            if (guard && guard->m_send.accepts(token) && !guard->m_send.view().busy) {
                guard->queuePaymasterSessionObservation(/*include_active=*/true);
            }
        }, action == "replacement_approve" || action == "replacement_finalize");
}

void PaymasterSendWidget::reviewPaymasterFeeReplacement()
{
    if (!m_send.allows(QStringLiteral("replacement_status"))) return;
    requestPaymasterFeeReplacement("replacement_status", UniValue{UniValue::VOBJ},
        [guard = QPointer<PaymasterSendWidget>(this)](UniValue status) {
            if (!guard) return;
            const auto& txid = status.find_value("txid");
            if (txid.isStr() && IsHex(txid.get_str()) && txid.get_str().size() == 64) {
                guard->publishPaymasterFeeReplacement(txid.get_str());
                return;
            }
            qint64 previous{0}, maximum{0}, approved{0};
            if (!ReadInt64(status, "previous_network_fee_satoshis", previous) ||
                !ReadInt64(status, "maximum_replacement_fee_satoshis", maximum) ||
                previous <= 0 || maximum <= previous) return;
            if (!ReadInt64(status, "approved_network_fee_satoshis", approved)) approved = 0;
            const auto token = guard->m_send.replyToken();
            bool accepted{false};
            const QString fee = QInputDialog::getText(guard,
                DigiDollarSendWidget::tr("Increase miner fee"),
                DigiDollarSendWidget::tr("Enter the total miner fee in satoshis. The current fee is %1 and the approved maximum is %2.")
                    .arg(previous).arg(maximum), QLineEdit::Normal,
                approved > 0 ? QString::number(approved) : QString{}, &accepted);
            if (!guard || !guard->m_send.accepts(token) || !accepted) return;
            bool valid{false};
            const auto requested = fee.toLongLong(&valid);
            if (!valid || requested <= previous || requested > maximum || (approved > 0 && approved != requested)) {
                guard->showPaymasterWarning(DigiDollarSendWidget::tr("Miner fee replacement"),
                    DigiDollarSendWidget::tr("Enter a fee within the approved range. If a replacement is already authorized, use its saved fee."));
                return;
            }
            UniValue options{UniValue::VOBJ};
            options.pushKV("replacement_network_fee_satoshis", static_cast<int64_t>(requested));
            guard->requestPaymasterFeeReplacement("replacement_preview", std::move(options),
                [guard](UniValue preview) { if (guard) guard->approvePaymasterFeeReplacement(preview); });
        });
}

void PaymasterSendWidget::approvePaymasterFeeReplacement(const UniValue& preview)
{
    qint64 fee{0}, additional{0};
    const auto& commitment = preview.find_value("commitment");
    const auto& renewal = preview.find_value("renewal_of");
    if (!renewal.isNull() && (!renewal.isStr() || !IsHex(renewal.get_str()) || renewal.get_str().size() != 64)) return;
    if (!commitment.isStr() || !IsHex(commitment.get_str()) || commitment.get_str().size() != 64 ||
        !ReadInt64(preview, "network_fee_satoshis", fee) || !ReadInt64(preview, "additional_network_fee_satoshis", additional) ||
        additional <= 0 || fee <= additional || !MoneyRange(fee)) return;
    const auto token = m_send.replyToken();
    QPointer<PaymasterSendWidget> guard{this};
    const auto answer = m_form.showDialog(QMessageBox::Question,
        renewal.isNull() ? DigiDollarSendWidget::tr("Approve higher miner fee")
                         : DigiDollarSendWidget::tr("Renew expired miner fee approval"),
        DigiDollarSendWidget::tr("The payment keeps its recipients, DigiDollar amounts, and service fee.\n\n"
                                "The new miner fee is %1. The provider pays an additional %2.\n\nApprove this replacement?")
            .arg(DigiByteUnits::formatWithUnit(DigiByteUnits::Unit::DGB, fee),
                 DigiByteUnits::formatWithUnit(DigiByteUnits::Unit::DGB, additional)),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (!guard || !m_send.accepts(token) || answer != QMessageBox::Yes) return;
    UniValue options{UniValue::VOBJ};
    options.pushKV("replacement_network_fee_satoshis", static_cast<int64_t>(fee));
    options.pushKV("replacement_commitment", commitment.get_str());
    if (!renewal.isNull()) options.pushKV("renewal_of", renewal.get_str());
    requestPaymasterFeeReplacement("replacement_approve", std::move(options),
        [guard](UniValue approval) { if (guard) guard->importPaymasterFeeReplacementResponse(approval); });
}

void PaymasterSendWidget::importPaymasterFeeReplacementResponse(const UniValue& approval)
{
    const auto& proof = approval.find_value("approval");
    if (!proof.isStr() || proof.get_str().empty() || !IsHex(proof.get_str())) return;
    QPointer<PaymasterSendWidget> guard{this};
    const auto token = m_send.replyToken();
    QPointer<QInputDialog> share{new QInputDialog(this)};
    share->setOption(QInputDialog::UsePlainTextEditForTextInput);
    share->setWindowTitle(DigiDollarSendWidget::tr("Share replacement approval"));
    share->setLabelText(DigiDollarSendWidget::tr("Copy this private approval to the provider wallet. Continue when you have its signed reply."));
    share->setTextValue(QString::fromStdString(proof.get_str()));
    if (auto* text = share->findChild<QPlainTextEdit*>()) text->setReadOnly(true);
    const bool shared = share->exec() == QDialog::Accepted;
    if (share) share->deleteLater();
    if (!guard || !m_send.accepts(token) || !shared || m_privacy) return;
    bool accepted{false};
    const QString response = QInputDialog::getMultiLineText(this,
        DigiDollarSendWidget::tr("Import provider reply"),
        DigiDollarSendWidget::tr("Paste the provider's signed response."), {}, &accepted);
    if (!guard || !m_send.accepts(token) || !accepted || response.trimmed().isEmpty()) return;
    UniValue options{UniValue::VOBJ};
    options.pushKV("replacement_provider_response", response.trimmed().toStdString());
    requestPaymasterFeeReplacement("replacement_finalize", std::move(options), [guard](UniValue final) {
        const auto& txid = final.find_value("txid");
        if (guard && txid.isStr()) guard->publishPaymasterFeeReplacement(txid.get_str());
    });
}

void PaymasterSendWidget::publishPaymasterFeeReplacement(const std::string& txid)
{
    if (txid.size() != 64 || !IsHex(txid)) return;
    QPointer<PaymasterSendWidget> guard{this};
    const auto token = m_send.replyToken();
    const auto answer = m_form.showDialog(QMessageBox::Question,
        DigiDollarSendWidget::tr("Publish replacement payment"),
        DigiDollarSendWidget::tr("Publish the saved payment with the higher miner fee?"),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (!guard || !m_send.accepts(token) || answer != QMessageBox::Yes) return;
    UniValue options{UniValue::VOBJ};
    options.pushKV("replacement_txid", txid);
    requestPaymasterFeeReplacement("replacement_publish", std::move(options), {});
}

void PaymasterSendWidget::retryPaymasterSession()
{
    if (!m_walletModel) {
        reportPaymasterOperationNotStarted(DigiDollarSendWidget::tr("wallet is no longer available"));
        return;
    }
    if (m_send.view().busy) {
        reportPaymasterOperationNotStarted(
            DigiDollarSendWidget::tr("another Paymaster operation is still active"));
        return;
    }
    if (m_send.view().requestId.isEmpty()) {
        reportPaymasterOperationNotStarted(
            DigiDollarSendWidget::tr("no durable request is selected"));
        return;
    }
    refreshPaymasterSessionForAction(
        QStringLiteral("retry_same"),
        [guard = QPointer<PaymasterSendWidget>(this)] {
            if (!guard) return;
            if (guard->m_send.view().artifact != QStringLiteral("user_psbt") &&
                guard->m_send.view().artifact !=
                    QStringLiteral("final_transaction")) {
                guard->reportPaymasterOperationNotStarted(
                    DigiDollarSendWidget::tr("the refreshed session has no retryable signed artifact"));
                return;
            }
            if (!guard->m_send.beginRetry()) return;
            guard->continuePaymasterRetry();
        });
}

bool PaymasterSendWidget::showPaymasterWarning(const QString& title, const QString& message)
{
    const QPointer<PaymasterSendWidget> guard{this};
    const auto token = m_send.replyToken();
    m_form.showWarning(title, message);
    return guard && guard->m_send.accepts(token);
}

void PaymasterSendWidget::continuePaymasterRetry()
{
    if (!m_walletModel || m_send.view().busy || m_privacy ||
        m_send.view().activeRetryRequest.isEmpty() ||
        m_send.view().activeRetryRequest != m_send.view().requestId) return;
    const auto effect = m_send.advance({m_walletModel != nullptr, false});
    if (effect == PaymasterQt::SendController::Effect::TIMED_OUT) {
        observePaymasterOutcome();
        return;
    }
    if (effect != PaymasterQt::SendController::Effect::RETRY) return;
    UniValue lookup{UniValue::VOBJ};
    lookup.pushKV("request_id", m_send.view().requestId.toStdString());
    UniValue params{UniValue::VARR};
    params.push_back(std::move(lookup));
    params.push_back("retry_same");
    setPaymasterBusy(true);
    executePaymasterRpcAsync("resolvepaymastersession", std::move(params),
        [guard = QPointer<PaymasterSendWidget>(this)](UniValue result, QString error) {
            if (!guard) return;
            if (!error.isEmpty()) {
                guard->stopPaymasterPolling();
                if (!guard->showPaymasterWarning(DigiDollarSendWidget::tr("Exact retry paused"),
                    DigiDollarSendWidget::tr("The existing transfer could not be reconciled yet. It may already have completed; this message does not mean the payment failed. Check its status before creating another payment.\n\nTechnical details: %1").arg(error))) return;
                guard->setPaymasterBusy(false);
                return;
            }
            QString decode_error;
            if (!guard->updatePaymasterSessionView(result, &decode_error)) {
                guard->stopPaymasterPolling();
                if (!guard->showPaymasterWarning(DigiDollarSendWidget::tr("Paymaster status unavailable"),
                    DigiDollarSendWidget::tr("Core returned an invalid retry snapshot (%1).").arg(decode_error))) return;
                guard->setPaymasterBusy(false);
                return;
            }
            const auto completion_token = guard->m_send.replyToken();
            const bool completed = guard->handleAuthoritativePaymasterCompletion(result);
            if (!guard || !guard->m_send.accepts(completion_token)) return;
            if (guard->m_send.view().artifact != QStringLiteral("user_psbt")) {
                guard->m_send.stopRetry();
            }
            guard->setPaymasterBusy(false);
            if (!completed) guard->schedulePaymasterPoll(/*state_changed=*/false);
        });
}

void PaymasterSendWidget::fallbackPaymasterSession()
{
    if (!m_walletModel || m_send.view().busy || m_send.view().requestId.isEmpty()) {
        reportPaymasterOperationNotStarted(
            !m_walletModel ? DigiDollarSendWidget::tr("wallet is no longer available") :
            m_send.view().busy ? DigiDollarSendWidget::tr("another Paymaster operation is still active") :
                              DigiDollarSendWidget::tr("no durable session is selected"));
        return;
    }
    refreshPaymasterSessionForAction(
        QStringLiteral("fallback"),
        [guard = QPointer<PaymasterSendWidget>(this)] {
            if (!guard) return;
            if (guard->m_send.view().artifact != QStringLiteral("none")) {
                guard->reportPaymasterOperationNotStarted(
                    DigiDollarSendWidget::tr("the refreshed session is no longer unsigned"));
                return;
            }
            UniValue lookup{UniValue::VOBJ};
            lookup.pushKV("request_id",
                          guard->m_send.view().requestId.toStdString());
            UniValue params{UniValue::VARR};
            params.push_back(std::move(lookup));
            params.push_back("fallback");
            params.push_back(UniValue{UniValue::VOBJ});
            guard->setPaymasterBusy(true);
            guard->executePaymasterRpcAsync(
                "resolvepaymastersession", std::move(params),
                [guard](UniValue result, QString error) {
                    if (!guard) return;
                    if (!error.isEmpty()) {
                        guard->m_paymasterStateValue->setText(
                            DigiDollarSendWidget::tr("Paymaster fallback unavailable: %1")
                                .arg(error));
                        guard->applyPaymasterPrivacy();
                        guard->setPaymasterBusy(false);
                        return;
                    }
                    guard->m_send.fallbackCompleted();
                    QString decode_error;
                    if (!guard->updatePaymasterSessionView(
                            result, &decode_error)) {
                        guard->stopPaymasterPolling();
                        if (!guard->showPaymasterWarning(
                            DigiDollarSendWidget::tr("Paymaster status unavailable"),
                            DigiDollarSendWidget::tr("Core returned an invalid fallback snapshot (%1).")
                                .arg(decode_error))) return;
                        guard->setPaymasterBusy(false);
                        return;
                    }
                    guard->m_paymasterStateValue->setText(DigiDollarSendWidget::tr(
                        "Previous unsigned attempt closed. Core determines which actions remain available."));
                    guard->setPaymasterBusy(false);
                    if (guard->m_send.view().artifact == QStringLiteral("none") &&
                        guard->m_send.view().allowedActions.contains(QStringLiteral("resume"))) {
                        guard->executePaymasterTransfer(guard->m_send.view().address,
                                                       guard->m_send.view().amountCents, false);
                    }
                });
        });
}

void PaymasterSendWidget::recoverPaymasterSessionToSelf()
{
    if (!m_walletModel || m_send.view().busy || m_send.view().requestId.isEmpty()) {
        reportPaymasterOperationNotStarted(
            !m_walletModel ? DigiDollarSendWidget::tr("wallet is no longer available") :
            m_send.view().busy ? DigiDollarSendWidget::tr("another Paymaster operation is still active") :
                              DigiDollarSendWidget::tr("no durable session is selected"));
        return;
    }
    refreshPaymasterSessionForAction(
        QStringLiteral("cancel_to_self"),
        [guard = QPointer<PaymasterSendWidget>(this)] {
            if (!guard) return;
            // The refresh operation has completed, but this confirmation is
            // still part of the same user operation. Keep controls and the
            // poll timer paused across the modal dialog.
            guard->setPaymasterBusy(true);
            if (guard->m_send.view().sessionPrivacy.isEmpty()) {
                if (!guard->showPaymasterWarning(
                    DigiDollarSendWidget::tr("Paymaster recovery unavailable"),
                    DigiDollarSendWidget::tr("The authoritative original-session privacy profile is unavailable. Recovery will not continue because Qt must never guess or downgrade it."))) return;
                guard->setPaymasterBusy(false);
                return;
            }
            const uint64_t wallet_generation = guard->m_send.view().walletGeneration;
            const auto answer = guard->m_form.showDialog(
                QMessageBox::Warning,
                DigiDollarSendWidget::tr("Cancel Paymaster payment"),
                guard->m_send.view().recoverySigned
                    ? DigiDollarSendWidget::tr("Continue the saved cancellation transaction. Check which transaction confirms before sending this payment again.")
                    : DigiDollarSendWidget::tr("To cancel this signed payment, the wallet prepares a return using a different eligible Paymaster. "
                          "You will review the exact return amount and fees before approving it. The original payment can still confirm first. "
                          "Wait for the cancellation to confirm before choosing a Paymaster for a new payment."),
                QMessageBox::Yes | QMessageBox::Cancel,
                QMessageBox::Cancel);
            if (!guard || wallet_generation != guard->m_send.view().walletGeneration || !guard->m_walletModel) return;
            if (answer != QMessageBox::Yes || guard->m_privacy) {
                guard->setPaymasterBusy(false);
                return;
            }

            guard->stopPaymasterPolling();
            // The order's own fee ceiling bounds recovery; the compose field
            // is editable and hidden for an active session. Legacy sessions
            // without a saved order keep the field; the exact recovery review
            // still shows the maximum and actual fee before any signature.
            if (!guard->m_send.beginRecovery(guard->orderFeeCap().value_or(guard->m_feeCapSpin->value()))) {
                guard->setPaymasterBusy(false);
                return;
            }
            guard->setPaymasterBusy(false);
            guard->executeAlternativePaymasterRecovery(
                /*allow_unlock=*/true, /*retry_transport=*/
                guard->m_send.view().artifact == QStringLiteral("alternative_recovery"));
        });
}

void PaymasterSendWidget::abandonUnsignedPaymasterSession()
{
    cancelUnsignedPaymasterSession(/*confirm=*/true);
}

bool PaymasterSendWidget::canCancelPaymasterPreparation() const
{
    return m_walletModel && !m_privacy && m_send.canCancelPreparation();
}

void PaymasterSendWidget::requestPaymasterPreparationCancellation()
{
    if (!canCancelPaymasterPreparation()) return;
    if (!m_send.requestCancellation()) return;
    stopPaymasterPolling();
    updatePaymasterFocusMode();
    // Do not race a still-running first RPC: a premature NOT_FOUND read could
    // release compose focus before that RPC creates its durable reservation.
    if (!m_send.view().busy) finishPaymasterPreparationCancellation();
}

void PaymasterSendWidget::finishPaymasterPreparationCancellation()
{
    if (!m_send.view().preparationCancelRequested || m_send.view().busy) return;
    m_send.finishCancellation();
    closeUnusablePaymasterOffer(DigiDollarSendWidget::tr("You requested cancellation of payment preparation."));
}

void PaymasterSendWidget::cancelUnsignedPaymasterSession(bool confirm)
{
    if (!m_walletModel || m_send.view().busy || m_send.view().requestId.isEmpty() ||
        !m_send.view().sessionPersisted) {
        reportPaymasterOperationNotStarted(
            !m_walletModel  ? DigiDollarSendWidget::tr("wallet is no longer available") :
            m_send.view().busy ? DigiDollarSendWidget::tr("another Paymaster operation is still active") :
                              DigiDollarSendWidget::tr("no durable session is selected"));
        return;
    }
    refreshPaymasterSessionForAction(
        QStringLiteral("abandon_unsigned"),
        [guard = QPointer<PaymasterSendWidget>(this), confirm] {
            if (!guard) return;
            guard->setPaymasterBusy(true);
            const uint64_t wallet_generation = guard->m_send.view().walletGeneration;
            const auto answer = confirm ? guard->m_form.showDialog(
                                              QMessageBox::Question,
                                              DigiDollarSendWidget::tr("Cancel Paymaster transfer"),
                                              DigiDollarSendWidget::tr("Core will recheck that no payment authorization left this wallet. "
                                                                       "If safe, it will release the reserved $DD without a fee.\n\nContinue?"),
                                              QMessageBox::Yes | QMessageBox::Cancel,
                                              QMessageBox::Cancel) :
                                          QMessageBox::Yes;
            if (!guard || wallet_generation != guard->m_send.view().walletGeneration || !guard->m_walletModel) return;
            if (answer != QMessageBox::Yes || guard->m_privacy) {
                guard->setPaymasterBusy(false);
                return;
            }

            guard->stopPaymasterPolling();
            UniValue lookup{UniValue::VOBJ};
            lookup.pushKV("request_id",
                          guard->m_send.view().requestId.toStdString());
            UniValue params{UniValue::VARR};
            params.push_back(std::move(lookup));
            params.push_back("abandon_unsigned");
            params.push_back(UniValue{UniValue::VOBJ});
            guard->setPaymasterBusy(true);
            guard->m_paymasterStateValue->setText(DigiDollarSendWidget::tr(
                "Verifying that the transfer can be canceled safely…"));
            guard->executePaymasterRpcAsync(
                "resolvepaymastersession", std::move(params),
                [guard](UniValue result, QString error) {
                    if (!guard) return;
                    if (!error.isEmpty()) {
                        guard->m_paymasterStateValue->setText(
                            DigiDollarSendWidget::tr("Cancellation outcome unavailable. Check current status before starting another transfer."));
                        if (!guard->showPaymasterWarning(
                            DigiDollarSendWidget::tr("Paymaster cancellation status unavailable"), error)) return;
                        guard->setPaymasterBusy(false);
                        return;
                    }
                    QString decode_error;
                    if (!guard->updatePaymasterSessionView(result, &decode_error) ||
                        !guard->m_send.view().unsignedClosed) {
                        guard->m_paymasterStateValue->setText(
                            DigiDollarSendWidget::tr("Cancellation returned an unexpected wallet state"));
                        if (!guard->showPaymasterWarning(
                            DigiDollarSendWidget::tr("Paymaster transfer was not cleared"),
                            DigiDollarSendWidget::tr("Core did not confirm a terminal unsigned FAILED state (%1).")
                                .arg(decode_error))) return;
                        guard->setPaymasterBusy(false);
                        return;
                    }
                    guard->clearUnsignedPaymasterSession();
                });
        });
}

void PaymasterSendWidget::setPaymasterNotice(const QString& text, DigiDollarStatus::Kind kind,
                                            bool clear_on_observation)
{
    m_paymasterNoticeClearOnObservation = clear_on_observation && !text.isEmpty();
    DigiDollarStatus::SetBanner(m_paymasterNotice, kind);
    const bool warning = kind == DigiDollarStatus::Kind::ACTION || kind == DigiDollarStatus::Kind::ERR;
    m_paymasterNotice->setText(warning && !text.isEmpty() ? QStringLiteral("! ") + text : text);
    m_paymasterNotice->setAccessibleDescription(text);
    m_paymasterNotice->setVisible(!m_privacy && !text.isEmpty());
}

void PaymasterSendWidget::closeUnusablePaymasterOffer(const QString& reason, bool allow_cancel)
{
    if (!m_walletModel || m_send.view().busy || m_send.view().requestId.isEmpty()) return;
    // This is a continuation of the user's live attempt, never a new payment.
    // A fresh Core capability is required even when the local countdown expired.
    stopPaymasterPolling();
    m_send.clearReview();
    setPaymasterNotice(DigiDollarSendWidget::tr("%1 Checking whether the unsigned request can be closed safely…").arg(reason));
    UniValue lookup{UniValue::VOBJ};
    lookup.pushKV("request_id", m_send.view().requestId.toStdString());
    UniValue params{UniValue::VARR};
    params.push_back(std::move(lookup));
    params.push_back("refresh");
    setPaymasterBusy(true);
    executePaymasterRpcAsyncDetailed("resolvepaymastersession", std::move(params),
                                     [guard = QPointer<PaymasterSendWidget>(this), reason, allow_cancel](UniValue result, WalletModel::RpcError failure) {
                                         if (!guard) return;
                                         // The first prepare-only call may fail before creating a session.
                                         // Only a verified absence closes this request. A missing record
                                         // after restore can be left for later review without closing it.
                                         if (guard->m_send.observeAbsence(failure)) {
                                             guard->clearClosedPaymasterSession();
                                             guard->invalidatePaymasterOfferPreview();
                                             guard->m_paymasterStateValue->setText(DigiDollarSendWidget::tr("No Paymaster transfer was created"));
                                             guard->setPaymasterNotice(DigiDollarSendWidget::tr(
                                                                           "%1 No Paymaster transfer was created. Recipient and amount were kept; review the payment or choose another funding method.")
                                                                           .arg(reason));
                                             return;
                                         }
                                         QString decode_error;
                                         if (failure.failed || !guard->updatePaymasterSessionView(result, &decode_error)) {
                                             guard->setPaymasterNotice(DigiDollarSendWidget::tr(
                                                                           "%1 The saved status could not be verified. Use Check current status before starting another payment.")
                                                                           .arg(reason),
                                                                       DigiDollarStatus::Kind::ACTION, /*clear_on_observation=*/true);
                                             guard->setPaymasterBusy(false);
                                             return;
                                         }
                                         const auto closure = guard->m_send.unsignedClosure(allow_cancel, guard->m_privacy);
                                         using ClosureEffect = PaymasterQt::SendController::ClosureEffect;
                                         if (closure.effect == ClosureEffect::CLOSED) {
                                             guard->clearUnsignedPaymasterSession(reason);
                                             return;
                                         }
                                         if (closure.effect == ClosureEffect::COMPLETE) {
                                             guard->setPaymasterNotice(QString{});
                                             const auto completion_token = guard->m_send.replyToken();
                                             guard->handleAuthoritativePaymasterCompletion(result);
                                             if (!guard || !guard->m_send.accepts(completion_token)) return;
                                             guard->setPaymasterBusy(false);
                                             return;
                                         }
                                         if (closure.effect == ClosureEffect::ABANDON) {
                                             guard->executePaymasterRpcAsync("resolvepaymastersession", closure.params,
                                                                             [guard, reason](UniValue, QString) {
                                                                                 if (!guard) return;
                                                                                 guard->setPaymasterBusy(false);
                                                                                 // Also handles a lost/malformed cancellation reply. Read
                                                                                 // back the durable outcome; never repeat the mutation.
                                                                                 guard->closeUnusablePaymasterOffer(reason, /*allow_cancel=*/false);
                                                                             });
                                             return;
                                         }
                                         const auto completion_token = guard->m_send.replyToken();
                                         guard->handleAuthoritativePaymasterCompletion(result);
                                         if (!guard || !guard->m_send.accepts(completion_token)) return;
                                         // A verified, previously approved provider-first order already
                                         // has an explicit next action. Otherwise ask for a fresh read
                                         // before resuming preparation. Never replay a failed mutation.
                                         guard->m_paymasterRecheckRequired = guard->m_send.view().publicationCommitment.isEmpty();
                                         guard->setPaymasterNotice(guard->m_paymasterRecheckRequired ? DigiDollarSendWidget::tr("%1 Core has not confirmed safe unsigned closure. An authorization or transaction may already exist. Keep this transfer and check its status before continuing.").arg(reason) : reason, DigiDollarStatus::Kind::ACTION, /*clear_on_observation=*/true);
                                         guard->setPaymasterBusy(false);
                                     });
}

void PaymasterSendWidget::clearUnsignedPaymasterSession(const QString& previous_attempt_reason)
{
    if (!m_send.view().unsignedClosed) return;
    const auto& state = m_send.view();
    const auto& original = state.restoredSendParams;
    m_providerFirstReplacement.reset();
    if (Params().GetChainType() == ChainType::REGTEST && !state.merchantVoucherRequired && !hasInvoiceLink() &&
        original.isArray() && original[6].find_value("signing_order").isStr() &&
        original[6].find_value("signing_order").get_str() == "provider_first" &&
        !original[6].find_value("subtract_paymaster_fee_from_amount").isTrue() &&
        IsCanonicalNonNullPaymasterHash(state.sessionId) && IsCanonicalNonNullPaymasterHash(state.providerId) &&
        !state.address.isEmpty() && state.amountCents > 0) {
        m_providerFirstReplacement = ProviderFirstReplacementDraft{
            state.sessionId, state.providerId, state.address, state.amountCents, state.sessionPrivacy};
    }
    clearClosedPaymasterSession();
    if (m_providerFirstReplacement) {
        const auto& draft = *m_providerFirstReplacement;
        m_privacyCombo->setCurrentIndex(m_privacyCombo->findData(draft.privacy));
        m_feeModeCombo->setCurrentIndex(m_feeModeCombo->findData(QStringLiteral("paymaster")));
        m_providerFirstCheck->setChecked(true);
        m_subtractPaymasterFeeCheck->setChecked(false);
        m_form.m_addressEdit->setText(draft.recipient);
        m_form.m_amountEdit->setText(QString::number(draft.amount / 100.0, 'f', 2));
    }
    invalidatePaymasterOfferPreview();
    const QString cancellation = DigiDollarSendWidget::tr(
        "No payment was sent and your wallet funds are available again. The provider may keep its offer reservation until expiry. "
        "If the provider already shared a transaction signature, its inputs can remain reserved after expiry. "
        "Check the recipient and amount before choosing another offer.");
    setPaymasterNotice(previous_attempt_reason.isEmpty() ? cancellation :
        DigiDollarSendWidget::tr("Previous payment attempt: %1\n%2").arg(previous_attempt_reason, cancellation),
        DigiDollarStatus::Kind::INFO);
    m_paymasterStateValue->setText(
        DigiDollarSendWidget::tr("Transfer canceled. Reserved $DD is available again."));
    m_paymasterCostValue->setText(DigiDollarSendWidget::tr("No service fee was charged"));
}

void PaymasterSendWidget::clearClosedPaymasterSession()
{
    const auto request_id = m_send.view().requestId;
    if (!m_send.clearAfterClosure()) return;
    m_unverifiedRequestIds.removeAll(request_id);
    m_paymasterRecheckRequired = false;
    stopPaymasterPolling();
    m_paymasterStateValue->setText(DigiDollarSendWidget::tr("No active session"));
    m_paymasterIdentityValue->setText(DigiDollarSendWidget::tr("—"));
    m_paymasterCostValue->setText(
        DigiDollarSendWidget::tr("No service fee was authorized"));
    m_paymasterExpiryValue->setText(DigiDollarSendWidget::tr("—"));
    m_form.updateBalance();
    refreshClientSafetyStatus();
    updatePaymasterFocusMode();
    m_form.updateSendButton();
    applyPaymasterPrivacy();
    setPaymasterBusy(false);
    if (m_sessionChooserActive) discoverPersistedPaymasterSessions();
}

void PaymasterSendWidget::executeAlternativePaymasterRecovery(bool allow_unlock, bool retry_transport)
{
    if (!m_walletModel || m_send.view().busy || !m_send.view().recoveryActive ||
        m_send.view().requestId.isEmpty()) {
        reportPaymasterOperationNotStarted(
            !m_walletModel ? DigiDollarSendWidget::tr("wallet is no longer available") :
            m_send.view().busy ? DigiDollarSendWidget::tr("another Paymaster operation is still active") :
            !m_send.view().recoveryActive ? DigiDollarSendWidget::tr("no recovery operation was approved") :
                                         DigiDollarSendWidget::tr("no durable session is selected"));
        return;
    }
    setPaymasterBusy(true);
    m_paymasterStateValue->setText(
        m_send.view().recoveryAuthorizationCommitment.isEmpty()
            ? DigiDollarSendWidget::tr("Preparing authenticated alternative recovery…")
            : DigiDollarSendWidget::tr("Submitting the exact confirmed recovery authorization…"));
    executePaymasterRpcAsyncDetailed(
        "resolvepaymastersession", m_send.startRecoveryCall(retry_transport),
        [guard = QPointer<PaymasterSendWidget>(this)](UniValue result, PaymasterQt::RpcError error) {
            if (!guard) return;
            if (PaymasterQt::StableCode(error) == QLatin1String("PAYMASTER_WALLET_UNLOCK_CANCELLED")) {
                guard->m_paymasterStateValue->setText(DigiDollarSendWidget::tr("RECOVERY_AWAITING_WALLET_UNLOCK"));
                guard->m_send.stopRecovery();
                guard->setPaymasterBusy(false);
                return;
            }
            guard->handleAlternativePaymasterRecoveryResult(result, error);
        }, allow_unlock);
}

PaymasterRecoveryConfirmationSelection
PaymasterSendWidget::paymasterRecoveryConfirmationSelection(
    const UniValue& recovery) const
{
    const auto string_value = [&recovery](const char* key) {
        const UniValue& value = recovery.find_value(key);
        return value.isStr() ? QString::fromStdString(value.get_str()) : QString{};
    };
    const auto number_value = [&recovery](const char* key) {
        qint64 value{-1};
        return ReadInt64(recovery, key, value) ? value : qint64{-1};
    };

    PaymasterRecoveryConfirmationSelection selection;
    selection.recovery_provider_id = string_value("recovery_provider_id");
    selection.privacy_profile = string_value("privacy_profile");
    selection.offer_id = string_value("offer_id");
    selection.policy_hash = string_value("policy_hash");
    selection.original_commit_key = string_value("original_commit_key");
    selection.original_template_commitment =
        string_value("original_template_commitment");
    selection.authorization_commitment = string_value("authorization_commitment");
    selection.maximum_service_fee_cents =
        number_value("maximum_service_fee_cents");
    selection.service_fee_cents = number_value("service_fee_cents");
    selection.network_fee_satoshis = number_value("network_fee_satoshis");
    selection.expires_at = number_value("expires_at");

    const UniValue& wallet_returns = recovery.find_value("wallet_returns");
    if (wallet_returns.isArray() && wallet_returns.size() <= 64) {
        int output_index{0};
        qint64 total_return_cents{0};
        for (const UniValue& wallet_return : wallet_returns.getValues()) {
            if (!wallet_return.isObject()) {
                selection.wallet_returns.push_back(QString{});
                continue;
            }
            const UniValue& script = wallet_return.find_value("script_pub_key");
            const UniValue& address = wallet_return.find_value("address");
            qint64 amount_cents{-1};
            const std::string script_hex =
                script.isStr() ? script.get_str() : std::string{};
            const QString return_address = address.isStr()
                ? QString::fromStdString(address.get_str()) : QString{};
            if (script_hex.empty() || script_hex.size() > 20000 ||
                script_hex.size() % 2 != 0 || !IsHex(script_hex) ||
                return_address.size() > 160 ||
                !ReadInt64(wallet_return, "amount_cents", amount_cents) ||
                amount_cents <= 0 ||
                amount_cents > DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS ||
                total_return_cents >
                    std::numeric_limits<qint64>::max() - amount_cents) {
                selection.wallet_returns.push_back(QString{});
                continue;
            }
            total_return_cents += amount_cents;
            selection.wallet_returns.push_back(
                DigiDollarSendWidget::tr("Output %1: %2 cents to %3 (script %4)")
                    .arg(++output_index)
                    .arg(amount_cents)
                    .arg(!return_address.isEmpty()
                             ? return_address
                             : DigiDollarSendWidget::tr("fresh wallet-owned script"))
                    .arg(QString::fromStdString(script_hex)));
        }
    } else if (!wallet_returns.isNull()) {
        selection.wallet_returns.push_back(QString{});
    }
    return selection;
}

bool PaymasterSendWidget::confirmPaymasterRecoveryBeforeSigning(
    const PaymasterRecoveryConfirmationSelection& selection)
{
    const uint64_t wallet_generation = m_send.view().walletGeneration;
    if (m_privacy) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery authorization paused by privacy mode"),
            DigiDollarSendWidget::tr("Disable privacy mode to review the exact recovery provider, wallet returns, fees and authorization commitment before signing."));
        return false;
    }
    if (!selection.IsComplete()) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery authorization blocked: incomplete exact manifest"),
            DigiDollarSendWidget::tr("Core did not return every exact RecoveryAuthorization field required for "
               "review. No recovery transaction signature or automatic retry will continue."));
        return false;
    }
    if (selection.privacy_profile != m_send.view().sessionPrivacy) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery authorization blocked: privacy changed"),
            DigiDollarSendWidget::tr("The recovery privacy profile (%1) does not exactly match the original "
               "session profile (%2). Qt never permits a recovery privacy downgrade or override.")
                .arg(selection.privacy_profile, m_send.view().sessionPrivacy));
        return false;
    }
    if (!m_send.view().recoveryConfirmationGuard.RequiresConfirmation(selection)) {
        return true;
    }

    QStringList changed_fields;
    for (const QString& field :
         m_send.view().recoveryConfirmationGuard.ChangedFields(selection)) {
        if (field == QStringLiteral("recovery_provider")) changed_fields.push_back(DigiDollarSendWidget::tr("recovery provider"));
        else if (field == QStringLiteral("privacy")) changed_fields.push_back(DigiDollarSendWidget::tr("privacy"));
        else if (field == QStringLiteral("offer")) changed_fields.push_back(DigiDollarSendWidget::tr("offer"));
        else if (field == QStringLiteral("policy")) changed_fields.push_back(DigiDollarSendWidget::tr("policy"));
        else if (field == QStringLiteral("original_commit")) changed_fields.push_back(DigiDollarSendWidget::tr("original commit"));
        else if (field == QStringLiteral("original_template_commitment")) changed_fields.push_back(DigiDollarSendWidget::tr("original template"));
        else if (field == QStringLiteral("wallet_returns")) changed_fields.push_back(DigiDollarSendWidget::tr("wallet returns"));
        else if (field == QStringLiteral("maximum_service_fee")) changed_fields.push_back(DigiDollarSendWidget::tr("maximum service fee"));
        else if (field == QStringLiteral("service_fee")) changed_fields.push_back(DigiDollarSendWidget::tr("service fee"));
        else if (field == QStringLiteral("network_fee")) changed_fields.push_back(DigiDollarSendWidget::tr("network fee"));
        else if (field == QStringLiteral("expiry")) changed_fields.push_back(DigiDollarSendWidget::tr("expiry"));
        else if (field == QStringLiteral("authorization_commitment")) changed_fields.push_back(DigiDollarSendWidget::tr("authorization commitment"));
    }

    const QString prompt = DigiDollarSendWidget::tr(
        "Review the exact alternative-provider cancel-to-self authorization before any recovery transaction signature:\n\n"
        "Recovery provider: %1\nPrivacy: %2\nOffer: %3\nPolicy: %4\n"
        "Original commit: %5\nOriginal template: %6\n\nWallet-owned returns:\n%7\n\n"
        "Maximum service fee: %8 cents\nService fee: %9 cents\nNetwork fee: %10 satoshis\n"
        "Expires: %11\nAuthorization commitment: %12\n\nChanged fields: %13\n\n"
        "Continue to wallet unlock and the exact recovery signature?")
        .arg(selection.recovery_provider_id, selection.privacy_profile,
             selection.offer_id, selection.policy_hash,
             selection.original_commit_key,
             selection.original_template_commitment,
             selection.wallet_returns.join(QLatin1Char('\n')))
        .arg(selection.maximum_service_fee_cents)
        .arg(selection.service_fee_cents)
        .arg(selection.network_fee_satoshis)
        .arg(QDateTime::fromSecsSinceEpoch(selection.expires_at)
                 .toLocalTime().toString(Qt::ISODate))
        .arg(selection.authorization_commitment)
        .arg(changed_fields.join(DigiDollarSendWidget::tr(", ")));
    const QPointer<PaymasterSendWidget> lifetime{this};
    const auto token = m_send.replyToken();
    const auto answer = m_form.showDialog(
            QMessageBox::Question,
            DigiDollarSendWidget::tr("Confirm exact Paymaster recovery authorization"), prompt,
            QMessageBox::Yes | QMessageBox::Cancel,
            QMessageBox::Cancel);
    if (!lifetime || !m_send.accepts(token)) return false;
    if (answer != QMessageBox::Yes) {
        m_send.stopRecovery();
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Recovery authorization paused by user"));
        return false;
    }
    return m_send.confirmRecovery(selection, wallet_generation, QDateTime::currentSecsSinceEpoch());
}

void PaymasterSendWidget::blockAlternativePaymasterRecovery(
    const QString& reason, const QString& detail)
{
    m_send.observationFailed();
    stopPaymasterPolling();
    m_send.stopRecovery();
    m_paymasterStateValue->setText(reason);
    if (!showPaymasterWarning(DigiDollarSendWidget::tr("Paymaster recovery blocked"), detail)) return;
    setPaymasterBusy(false);
}

void PaymasterSendWidget::handleAlternativePaymasterRecoveryResult(
    const UniValue& result, const PaymasterQt::RpcError& error)
{
    if (error.failed) {
        // A local failure can follow a durable signature, final commit or
        // successful broadcast. Revoke live approvals/continuations and only
        // observe this request; the failed reply cannot authorize a replay.
        m_send.observationFailed();
        stopPaymasterPolling();
        const QString code = PaymasterQt::StableCode(error);
        static const QRegularExpression recovery_code{QStringLiteral("^PAYMASTER_[A-Z0-9_]{1,96}$")};
        if (recovery_code.match(code).hasMatch()) {
            LogPrintf("Paymaster client recovery failed: %s\n", code.toStdString());
        }
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Recovery status unavailable: %1")
            .arg(code.isEmpty() ? error.message : code));
        const bool no_recovery_provider = code == QLatin1String("PAYMASTER_NO_ELIGIBLE_RECOVERY_PROVIDER");
        setPaymasterNotice(no_recovery_provider
            ? DigiDollarSendWidget::tr("Cancellation needs a different eligible Paymaster to fund the return. The wallet found none and did not sign a cancellation in this attempt. Your original payment remains open. Check its status and try cancellation again when a different Paymaster is available.")
            : DigiDollarSendWidget::tr("The recovery outcome is still unclear. It may already be signed or submitted. Status checks continue automatically for this transfer; no additional recovery signature or submission is requested. Reserved funds remain protected."),
            DigiDollarStatus::Kind::ACTION, /*clear_on_observation=*/!no_recovery_provider);
        setPaymasterBusy(false);
        schedulePaymasterPoll(/*state_changed=*/false);
        return;
    }

    QString decode_error;
    if (!updatePaymasterSessionView(result, &decode_error)) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery status blocked: malformed Core response"),
            DigiDollarSendWidget::tr("Core returned an incomplete or inconsistent authoritative recovery snapshot (%1). No signature or automatic retry will continue.")
                .arg(decode_error));
        return;
    }
    const QPointer<PaymasterSendWidget> lifetime{this};
    const auto token = m_send.replyToken();
    const bool completed = handleAuthoritativePaymasterCompletion(result);
    if (!lifetime || !m_send.accepts(token)) return;
    if (completed) {
        setPaymasterBusy(false);
        return;
    }

    const UniValue& recovery = result.find_value("recovery");
    const auto selection = paymasterRecoveryConfirmationSelection(recovery);
    const auto next = m_send.recoveryReply(result, selection, QDateTime::currentSecsSinceEpoch());
    using RecoveryEffect = PaymasterQt::SendController::RecoveryEffect;
    if (next.effect == RecoveryEffect::MISSING_MANIFEST) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery authorization blocked: missing recovery manifest"),
            DigiDollarSendWidget::tr("Core did not return the validated alternative recovery object. No "
               "signature or automatic retry will continue."));
        return;
    }

    if (next.effect == RecoveryEffect::CHANGED_COMMITMENT) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery authorization blocked: commitment changed or missing"),
            DigiDollarSendWidget::tr("Core did not return the exact RecoveryAuthorization commitment that was "
               "confirmed. No signature or automatic retry will continue."));
        return;
    }
    if (next.effect == RecoveryEffect::INVALID_EXPIRY) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery authorization blocked: inconsistent expiry"),
            DigiDollarSendWidget::tr("Core returned inconsistent recovery expiry fields. Qt will not guess which authorization is current."));
        return;
    }
    if (next.effect == RecoveryEffect::EXPIRED) {
        setPaymasterBusy(false);
        setPaymasterNotice(DigiDollarSendWidget::tr(
            "The unsigned recovery authorization expired. Status checks continue; a new recovery requires a fresh review."));
        applyPaymasterPrivacy();
        schedulePaymasterPoll(/*state_changed=*/true);
        return;
    }

    if (next.effect == RecoveryEffect::INVALID_ACCEPTANCE) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery authorization blocked: invalid acceptance state"),
            DigiDollarSendWidget::tr("Core returned a malformed recovery authorization acceptance flag."));
        return;
    }
    if (next.effect == RecoveryEffect::REVIEW) {
        const uint64_t wallet_generation = m_send.view().walletGeneration;
        const bool accepted = confirmPaymasterRecoveryBeforeSigning(selection);
        if (!lifetime || wallet_generation != m_send.view().walletGeneration || !m_walletModel) return;
        if (!accepted || m_privacy) {
            stopPaymasterPolling();
            setPaymasterBusy(false);
            return;
        }
        setPaymasterBusy(false);
        executeAlternativePaymasterRecovery(/*allow_unlock=*/true);
        return;
    }
    if (next.effect == RecoveryEffect::REJECTED) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery authorization was not accepted"),
            DigiDollarSendWidget::tr("The wallet did not atomically accept the exact confirmed recovery "
               "commitment. Qt will not automatically repeat a signing attempt."));
        return;
    }

    if (next.effect == RecoveryEffect::UNKNOWN_PHASE) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery status blocked: unknown phase"),
            DigiDollarSendWidget::tr("Core returned an unknown alternative-recovery phase."));
        return;
    }

    if (next.effect == RecoveryEffect::INVALID_BROADCAST) {
        blockAlternativePaymasterRecovery(
            DigiDollarSendWidget::tr("Recovery status blocked: malformed broadcast state"),
            DigiDollarSendWidget::tr("Core returned invalid recovery broadcast metadata."));
        return;
    }
    const QString& phase = next.phase;
    if (!next.broadcast_error.isEmpty()) {
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Recovery %1; broadcast pending: %2")
                .arg(phase, next.broadcast_error));
    } else if (next.broadcast) {
        m_paymasterStateValue->setText(
            DigiDollarSendWidget::tr("Recovery broadcast; confirmation pending"));
    } else {
        m_paymasterStateValue->setText(
            phase.isEmpty()
                ? DigiDollarSendWidget::tr("Alternative recovery preparation pending")
                : DigiDollarSendWidget::tr("Alternative recovery: %1").arg(phase));
    }
    setPaymasterBusy(false);
    applyPaymasterPrivacy();
    schedulePaymasterPoll(/*state_changed=*/false);
}

void PaymasterSendWidget::cancelPaymasterQuote()
{
    stopPaymasterPolling();
    m_send.stopRecovery();
    m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Automatic checks stopped; durable reservations remain protected"));
    updatePaymasterFocusMode();
}

qint64 PaymasterSendWidget::effectiveServiceFeeCap() const
{
    qint64 cap = m_feeCapSpin->value();
    if (!m_clientSafetyStatusKnown || !m_clientSafetyConfigured) return cap;
    cap = std::min({cap, m_clientSafetyMaximumPerTransaction, m_clientSafetyAvailableTodayCents});
    const auto input = m_form.paymentInput();
    if (m_clientSafetyMaximumBps >= 0 && input.amount_valid && input.amount_cents > 0 &&
        input.amount_cents <= DigiDollar::Paymaster::MAX_DD_OUTPUT_CENTS) {
        // Presentation only. For fee deduction, fee <= (gross - fee) * rate.
        // The validated amount/rate bounds keep this integer product in range.
        const qint64 denominator = 10000 + (subtractFee() ? m_clientSafetyMaximumBps : 0);
        cap = std::min(cap, input.amount_cents * m_clientSafetyMaximumBps / denominator);
    }
    return cap;
}

void PaymasterSendWidget::updateFeeDisplay()
{
    updateOfferSearchBalance();
    if (!m_advertisedOffers.empty()) updateOfferEligibility();
    const auto input = m_form.paymentInput();
    const QString mode = feeMode();
    const double amount = input.amount_text.toDouble();
    const qint64 effective_fee_cap = effectiveServiceFeeCap();
    const bool subtract_fee = paymasterModeSelected() &&
        m_subtractPaymasterFeeCheck && m_subtractPaymasterFeeCheck->isChecked();
    if (m_feeCapPercent) {
        if (m_privacy) {
            m_feeCapPercent->setText(DigiDollarSendWidget::tr("Hidden by privacy mode"));
        } else if (!input.amount_valid) {
            m_feeCapPercent->setText(DigiDollarSendWidget::tr("Enter a recipient amount to see the equivalent percentage."));
        } else if (subtract_fee) {
            m_feeCapPercent->setText(DigiDollarSendWidget::tr("With fee deduction, the effective percentage is shown with the exact recipient amount in the offer."));
        } else {
            m_feeCapPercent->setText(DigiDollarSendWidget::tr("Fee limit ≈ %1% of the recipient amount. This is your ceiling, not the provider's price.")
                .arg(PaymasterEffectivePercent(effective_fee_cap, input.amount_cents)));
        }
    }
    const bool exact_preview = hasMatchingPaymasterOffer();
    const QString recipient_amount = m_form.formatDDAmount(amount);
    const QString maximum_fee = formatCents(effective_fee_cap);
    const QString maximum_outflow = subtract_fee
        ? m_form.formatDDAmount(amount)
        : m_form.formatDDAmount(amount + effective_fee_cap / 100.0);
    const QString remaining_balance = m_form.formatDDAmount(std::max(0.0, input.available_balance - amount));
    const QString fallback_recipient = exact_preview
        ? formatCents(m_paymasterPreviewRecipientCents)
        : DigiDollarSendWidget::tr("Calculated from the exact offer before signing");
    const QString fallback_fee = exact_preview
        ? formatCents(m_paymasterPreviewServiceFeeCents)
        : DigiDollarSendWidget::tr("Exact offer required; never more than %1").arg(maximum_fee);
    QString dgb_status;
    if (m_walletModel) {
        const auto available = m_walletModel->getSpendableDGBBalance();
        if (available) {
            dgb_status = DigiDollarSendWidget::tr("Available DGB: %1 DGB").arg(PaymasterFormatDGB(*available));
            if (*available < COIN / 10) {
                dgb_status += DigiDollarSendWidget::tr(" — currently below the estimated network fee");
            }
        } else {
            dgb_status = DigiDollarSendWidget::tr("Available DGB balance is unknown.");
        }
    }

    if (!paymasterOnlySelected() && m_walletModel && !m_walletModel->getSpendableDGBBalance()) {
        m_feeValue->setText(DigiDollarSendWidget::tr("Unavailable"));
        m_feeLabel->setText(DigiDollarSendWidget::tr("Fee funding:"));
        m_feeModeExplanation->setText(feeFundingProblem());
        m_feeSummary->setText(dgb_status);
    } else if (mode == QStringLiteral("dgb")) {
        m_feeValue->setText(QStringLiteral("~0.1 DGB"));
        m_feeLabel->setText(DigiDollarSendWidget::tr("Transaction fee:"));
        m_feeModeExplanation->setText(DigiDollarSendWidget::tr(
            "Selected: Own DGB. No Paymaster and no additional $DD service fee will be used."));
        m_feeSummary->setText(DigiDollarSendWidget::tr(
            "<table cellspacing=\"3\">"
            "<tr><td><b>Recipient receives</b></td><td>%1</td></tr>"
            "<tr><td><b>Network fee</b></td><td>Own DGB (estimated ~0.1 DGB)</td></tr>"
            "<tr><td><b>Additional $DD fee</b></td><td>None</td></tr>"
            "<tr><td><b>Maximum wallet outflow</b></td><td>%1</td></tr>"
            "</table>").arg(recipient_amount));
    } else if (mode == QStringLiteral("auto") && hasOwnDgbForFees()) {
        m_feeValue->setText(DigiDollarSendWidget::tr("~0.1 DGB, or at most %1").arg(maximum_fee));
        m_feeLabel->setText(DigiDollarSendWidget::tr("Fee funding:"));
        m_feeModeExplanation->setText(DigiDollarSendWidget::tr(
            "Selected: Automatic. Core checks this wallet's DGB without authorizing a direct payment. "
            "Suitable own DGB requires selecting Own DGB explicitly. A Paymaster offer is prepared "
            "only if suitable DGB fee inputs are insufficient."));
        if (subtract_fee) {
            m_feeSummary->setText(DigiDollarSendWidget::tr(
                "<table cellspacing=\"3\">"
                "<tr><td><b>Exact total $DD outflow</b></td><td>%1</td></tr>"
                "<tr><td><b>With own DGB</b></td><td>Select Own DGB explicitly; recipient receives %1</td></tr>"
                "<tr><td><b>With Paymaster fallback</b></td><td>Recipient receives %2</td></tr>"
                "<tr><td><b>Paymaster service fee</b></td><td>%3</td></tr>"
                "<tr><td><b>Spendable $DD remaining</b></td><td>%4</td></tr>"
                "</table>%5")
                .arg(recipient_amount, fallback_recipient, fallback_fee,
                     remaining_balance,
                     sendsAllSpendableDD()
                         ? DigiDollarSendWidget::tr("<br><b>Wallet emptying:</b> every confirmed, ordinary spendable $DD input will be bound to this exact request.")
                         : QString{}));
        } else {
            m_feeSummary->setText(DigiDollarSendWidget::tr(
                "<table cellspacing=\"3\">"
                "<tr><td><b>Recipient receives</b></td><td>%1</td></tr>"
                "<tr><td><b>Network fee</b></td><td>Check funding; select Own DGB explicitly when suitable</td></tr>"
                "<tr><td><b>Additional $DD fee</b></td><td>None with own DGB; otherwise up to %2</td></tr>"
                "<tr><td><b>Maximum wallet outflow</b></td><td>%3</td></tr>"
                "</table>").arg(recipient_amount, maximum_fee, maximum_outflow));
        }
    } else {
        m_feeValue->setText(exact_preview ? formatCents(m_paymasterPreviewServiceFeeCents)
                                        : DigiDollarSendWidget::tr("Exact provider quote; at most %1").arg(maximum_fee));
        m_feeLabel->setText(DigiDollarSendWidget::tr("Service fee:"));
        m_feeModeExplanation->setText(mode == QStringLiteral("auto")
            ? DigiDollarSendWidget::tr("Selected: Automatic. No spendable DGB is currently available, so a Paymaster is needed. The selected offer is a preview; you approve the exact provider and fee before signing.")
            : DigiDollarSendWidget::tr(
            "Selected: Paymaster. A provider must supply the DGB network fee. A sponsored offer costs no "
            "$DD service fee; a user-paid offer may charge up to the limit shown below. "
            "The exact provider and fee are shown again before signing."));
        if (!exact_preview && (m_offerCheckState == OfferCheckState::UNAVAILABLE || m_offerCheckState == OfferCheckState::FOUND)) {
            m_feeSummary->setText(DigiDollarSendWidget::tr(
                "<table cellspacing=\"3\">"
                "<tr><td><b>Entered amount</b></td><td>%1</td></tr>"
                "<tr><td><b>Paymaster offer</b></td><td>No selectable offer chosen</td></tr>"
                "<tr><td><b>Service fee and total</b></td><td>Choose an available offer to see payment costs</td></tr>"
                "</table>").arg(recipient_amount));
        } else if (subtract_fee) {
            m_feeSummary->setText(DigiDollarSendWidget::tr(
                "<table cellspacing=\"3\">"
                "<tr><td><b>Total $DD outflow</b></td><td>%1</td></tr>"
                "<tr><td><b>Recipient receives</b></td><td>%2</td></tr>"
                "<tr><td><b>Provider receives</b></td><td>%3</td></tr>"
                "<tr><td><b>Network fee</b></td><td>Paid in DGB by the selected provider</td></tr>"
                "<tr><td><b>Spendable $DD remaining</b></td><td>%4</td></tr>"
                "</table>%5")
                .arg(recipient_amount, fallback_recipient, fallback_fee,
                     remaining_balance,
                     sendsAllSpendableDD()
                         ? DigiDollarSendWidget::tr("<br><b>Wallet emptying:</b> every confirmed, ordinary spendable $DD input will be bound to this exact request.")
                         : QString{}));
        } else if (exact_preview) {
            m_feeSummary->setText(DigiDollarSendWidget::tr(
                "<table cellspacing=\"3\">"
                "<tr><td><b>Recipient receives</b></td><td>%1</td></tr>"
                "<tr><td><b>Network fee</b></td><td>Paid in DGB by the selected provider</td></tr>"
                "<tr><td><b>Service fee</b></td><td>%2</td></tr>"
                "<tr><td><b>Total from your wallet</b></td><td>%3</td></tr>"
                "</table>").arg(formatCents(m_paymasterPreviewRecipientCents),
                               formatCents(m_paymasterPreviewServiceFeeCents),
                               formatCents(m_paymasterPreviewTotalCents)));
        } else {
            m_feeSummary->setText(DigiDollarSendWidget::tr(
                "<table cellspacing=\"3\">"
                "<tr><td><b>Recipient receives</b></td><td>%1</td></tr>"
                "<tr><td><b>Network fee</b></td><td>Paid in DGB by the selected provider</td></tr>"
                "<tr><td><b>Additional $DD fee</b></td><td>0.00 $DD to %2</td></tr>"
                "<tr><td><b>Maximum wallet outflow</b></td><td>%3</td></tr>"
                "</table>").arg(recipient_amount, maximum_fee, maximum_outflow));
        }
        m_feeSummary->setToolTip(QString());
    }

    if (!input.amount_valid) {
        m_feeSummary->setText(DigiDollarSendWidget::tr(
            "Enter a recipient and a valid $DD amount to compare payment costs."));
        m_feeSummary->setToolTip(QString{});
    }
    DigiDollarStatus::SetBanner(m_feeSummary, DigiDollarStatus::Kind::INFO);
    updateOfferCheckControls();
    m_feeSummary->setToolTip(m_privacy || !input.amount_valid ? QString{} : dgb_status);
    QString amountText = input.amount_text;
    if (!amountText.isEmpty()) {
        double amount = amountText.toDouble();
        m_totalValue->setText(exact_preview
            ? formatCents(m_paymasterPreviewRecipientCents)
            : m_form.formatDDAmount(amount));
    } else {
        m_totalValue->setText(m_form.formatDDAmount(0));
    }

    if (m_privacy) {
        m_feeValue->setText(m_form.maskValue(m_feeValue->text()));
        m_totalValue->setText(m_form.maskValue(m_totalValue->text()));
        m_feeSummary->setText(m_form.maskValue(m_feeSummary->text()));
    }
    // Offer, fee-mode and privacy changes must update the amount hint too.
    m_form.updateAmountValidation();
}

QString PaymasterSendWidget::formatCents(qint64 cents) const
{
    // Keep the two decimal places exact without converting integer cents to a
    // floating-point amount. The UI uses one unit; RPC values remain cents.
    // Match the fixed decimal notation used by the recipient/outflow labels.
    return DigiDollarSendWidget::tr("%1 $DD").arg(PaymasterFormatDD(cents));
}

QString PaymasterSendWidget::friendlyFundingModel(const QString& model) const
{
    if (model == QStringLiteral("user_paid")) return DigiDollarSendWidget::tr("Service fee in $DD");
    if (model == QStringLiteral("sponsored")) return DigiDollarSendWidget::tr("Sponsored by provider");
    return model.isEmpty() ? DigiDollarSendWidget::tr("Not specified") : model;
}

bool PaymasterSendWidget::showConfirmationDialog(const QString& address, double amount)
{
    const auto input = m_form.paymentInput();
    if (m_privacy) {
        m_form.showWarning(
            DigiDollarSendWidget::tr("Transfer review paused"),
            DigiDollarSendWidget::tr("Disable privacy mode to review the exact recipient and amount before preparing or signing this transfer."));
        return false;
    }
    const QString mode = feeMode();
    const bool paymaster_only = mode == QStringLiteral("paymaster");
    const bool automatic = mode == QStringLiteral("auto");
    const bool subtract_fee = paymasterModeSelected() &&
        m_subtractPaymasterFeeCheck && m_subtractPaymasterFeeCheck->isChecked();
    const QString title = paymaster_only
        ? DigiDollarSendWidget::tr("Request a Paymaster offer")
        : automatic ? DigiDollarSendWidget::tr("Review automatic fee funding")
                    : DigiDollarSendWidget::tr("Confirm send DigiDollar");
    QString question_string;

    question_string.append(paymaster_only
        ? DigiDollarSendWidget::tr("Do you want Core to prepare this Paymaster transfer?")
        : automatic ? DigiDollarSendWidget::tr("Do you want Core to check the fee-funding method?")
                    : DigiDollarSendWidget::tr("Do you want to send this DigiDollar transaction?"));
    question_string.append("<br /><span style='font-size:10pt;'>");
    question_string.append(paymaster_only
        ? DigiDollarSendWidget::tr("This step requests and verifies an offer. It does not sign or broadcast a transaction.")
        : DigiDollarSendWidget::tr("Please review the transfer before continuing."));
    question_string.append("</span>");

    question_string.append("<hr /><b>");
    question_string.append(paymaster_only ? DigiDollarSendWidget::tr("Planned transfer") : DigiDollarSendWidget::tr("Transfer"));
    question_string.append("</b><br />");
    if (subtract_fee) {
        question_string.append(DigiDollarSendWidget::tr("Exact maximum $DD outflow: %1").arg(m_form.formatDDAmount(amount)));
        question_string.append("<br />");
        if (automatic) {
            question_string.append(DigiDollarSendWidget::tr(
                "Recipient receives the full %1 when this wallet can pay in DGB. "
                "Only a Paymaster fallback deducts its exact service fee.")
                .arg(m_form.formatDDAmount(amount)));
        } else {
            question_string.append(DigiDollarSendWidget::tr(
                "The exact recipient amount is calculated from the authenticated offer. "
                "Recipient amount plus provider fee must equal %1 exactly.")
                .arg(m_form.formatDDAmount(amount)));
        }
        if (sendsAllSpendableDD()) {
            question_string.append("<br /><b>");
            question_string.append(DigiDollarSendWidget::tr(
                "Wallet emptying is enabled: every confirmed, ordinary spendable $DD input "
                "must still equal this total when Core reserves it."));
            question_string.append("</b>");
        }
    } else {
        question_string.append(DigiDollarSendWidget::tr("Recipient receives: %1").arg(m_form.formatDDAmount(amount)));
    }
    question_string.append("<br /><span style='font-family:monospace;'>");
    question_string.append(address.toHtmlEscaped());
    question_string.append("</span>");

    if (!input.selected_inputs.empty()) {
        const int selected_count = static_cast<int>(input.selected_inputs.size());
        const CAmount selected_amount = m_form.selectedDigiDollarAmount();
        question_string.append("<hr /><b>");
        question_string.append(DigiDollarSendWidget::tr("Selected $DD inputs"));
        question_string.append("</b>: ");
        question_string.append(DigiDollarSendWidget::tr("%1 input(s), %2 selected")
            .arg(selected_count)
            .arg(m_form.formatDDAmount(selected_amount / 100.0)));
    }

    question_string.append("<hr /><b>");
    question_string.append(DigiDollarSendWidget::tr("Selected fee method"));
    question_string.append("</b><br />");
    if (automatic) {
        const qint64 effective_fee_cap = effectiveServiceFeeCap();
        question_string.append(DigiDollarSendWidget::tr("Automatic checks this wallet's DGB first. If suitable DGB is available, select Own DGB to explicitly authorize a direct payment."));
        question_string.append("<br />");
        question_string.append(DigiDollarSendWidget::tr(
            "Only if suitable DGB fee inputs are insufficient will Core request a Paymaster offer."));
        question_string.append("<br />");
        question_string.append(DigiDollarSendWidget::tr("Paymaster fee ceiling: %1").arg(formatCents(effective_fee_cap)));
        if (subtract_fee) {
            question_string.append("<br />");
            question_string.append(DigiDollarSendWidget::tr(
                "On Paymaster fallback, that exact fee is deducted from the total above; "
                "it is never added beyond the authorized outflow."));
        }
        question_string.append("<br />");
        question_string.append(DigiDollarSendWidget::tr(
            "This is a safety ceiling, not an expected fee. If Paymaster fallback is needed, "
            "a separate confirmation shows the exact provider, payment model, service fee and total before signing."));
    } else if (paymaster_only) {
        const qint64 effective_fee_cap = effectiveServiceFeeCap();
        question_string.append(DigiDollarSendWidget::tr("Paymaster required: a provider must supply the DGB network fee."));
        question_string.append("<br />");
        question_string.append(DigiDollarSendWidget::tr("Maximum permitted service fee for this request: %1")
                                   .arg(formatCents(effective_fee_cap)));
        if (subtract_fee) {
            question_string.append("<br />");
            question_string.append(DigiDollarSendWidget::tr(
                "The exact fee will be deducted from the entered total. Offers that cannot "
                "produce an exact cent-level split are rejected before inputs are reserved."));
        }
        question_string.append("<br /><span style='color:#aa0000; font-weight:bold;'>");
        question_string.append(DigiDollarSendWidget::tr("No service fee is authorized by this step."));
        question_string.append("</span><br />");
        question_string.append(DigiDollarSendWidget::tr(
            "Core now authenticates and selects an eligible offer within that ceiling. "
            "Before any payment signature, a separate confirmation shows the exact provider, "
            "payment model, service fee and maximum wallet outflow."));
    } else {
        question_string.append(DigiDollarSendWidget::tr("Own DGB: this wallet pays the estimated ~0.1 DGB network fee."));
        question_string.append("<br />");
        question_string.append(DigiDollarSendWidget::tr("No Paymaster and no additional $DD service fee will be used."));
    }

    question_string.append("<hr />");
    question_string.append(paymaster_only
        ? DigiDollarSendWidget::tr("Next action: request and verify an exact Paymaster offer.")
        : automatic ? DigiDollarSendWidget::tr("Next action: check DGB funding, otherwise prepare an exact Paymaster offer.")
                    : DigiDollarSendWidget::tr("Unlock the wallet if necessary and sign the transfer. If wallet broadcasting is enabled, the wallet submits it for relay. Otherwise it saves the signed transfer locally for possible later submission."));

    const QString confirm_button_text = paymaster_only
        ? DigiDollarSendWidget::tr("Find offer")
        : automatic ? DigiDollarSendWidget::tr("Check funding") : DigiDollarSendWidget::tr("Send");
    auto confirmationDialog = new DDSendConfirmationDialog(
        title,
        question_string,
        QString{},
        DD_SEND_CONFIRM_DELAY,
        confirm_button_text,
        this
    );
    confirmationDialog->setObjectName(paymaster_only
        ? QStringLiteral("paymasterOfferRequestConfirmation")
        : QStringLiteral("digiDollarSendConfirmation"));
    confirmationDialog->setAttribute(Qt::WA_DeleteOnClose);

    int result = confirmationDialog->exec();

    if (result == QMessageBox::Yes) {
        if (paymaster_only || automatic) {
            // Automatic mode may fall back to a Paymaster. Do not put a
            // Paymaster-capable recipient or amount into the standard log.
            LogPrint(BCLog::DIGIDOLLAR, "DigiDollar: User approved Paymaster-capable transfer preparation after the required review\n");
        } else {
            LogPrint(BCLog::DIGIDOLLAR, "DigiDollar: User confirmed transfer of %f DD to %s after 3-second review\n",
                      amount, address.toStdString());
        }
        return true;
    } else {
        LogPrint(BCLog::DIGIDOLLAR, "DigiDollar: User cancelled the send preparation\n");
        return false;
    }
}

void PaymasterSendWidget::setPaymasterSessionForTesting(
    const QString& state, const QString& artifact, bool persisted,
    const QString& address, double amount, const QString& attempt_state,
    const QString& pending_phase, const QStringList& allowed_actions,
    bool allowed_actions_known)
{
    PaymasterQt::PaymasterSessionSnapshot snapshot;
    snapshot.request_id = QStringLiteral("00000000-0000-4000-8000-000000000001");
    snapshot.session_id = QString(64, QLatin1Char('1'));
    snapshot.state = state;
    if (const auto session_state = DigiDollar::Paymaster::ParseSessionStateName(state.toStdString())) {
        snapshot.recovery_suggested_at = DigiDollar::Paymaster::ClientRecoverySuggestedAt(*session_state, 0).value_or(-1);
    }
    snapshot.offer_ready_for_review = state == QStringLiteral("AWAITING_USER_SIGNATURE") && attempt_state == QStringLiteral("QUOTED");
    snapshot.artifact = artifact;
    snapshot.attempt_state = attempt_state;
    snapshot.pending_phase = pending_phase;
    snapshot.allowed_actions = allowed_actions;
    snapshot.allowed_actions_known = allowed_actions_known;
    snapshot.recipient = address;
    snapshot.requested_amount_cents = static_cast<CAmount>(std::llround(amount * 100));
    m_send.setSnapshotForTesting(snapshot, persisted);
    updatePaymasterFocusMode();
}

void PaymasterSendWidget::setPaymasterRpcExecutorForTesting(
    PaymasterRpcExecutorForTesting executor)
{
    m_paymasterRpcExecutorForTesting = std::move(executor);
}

void PaymasterSendWidget::setPaymasterAsyncRpcExecutorForTesting(
    PaymasterAsyncRpcExecutorForTesting executor)
{
    m_paymasterAsyncRpcExecutorForTesting = std::move(executor);
}

void PaymasterSendWidget::applyPaymasterPrivacy()
{
    if (!m_paymasterSessionFrame || !m_offersTable) return;
    if (m_privacy) clearOfferCards();
    else if ((!m_offerPreview.empty() || !m_offerCardsFrame->property("excludedOffers").toByteArray().isEmpty()) &&
             m_offerCardsFrame->property("renderedOfferCards").isNull()) renderOfferCards();
    updateOfferCheckControls();
    m_paymasterNotice->setVisible(!m_privacy && !m_paymasterNotice->text().isEmpty());

    const QString hidden = DigiDollarSendWidget::tr("Hidden while privacy mode is enabled");
    const auto mask_label = [this, &hidden](QLabel* label) {
        if (!label) return;
        constexpr auto MASKED = "paymasterPrivacyMasked";
        constexpr auto RAW_TEXT = "paymasterPrivacyRawText";
        constexpr auto RAW_TOOLTIP = "paymasterPrivacyRawTooltip";
        constexpr auto RAW_ACCESSIBLE = "paymasterPrivacyRawAccessible";
        constexpr auto RAW_INTERACTION = "paymasterPrivacyRawInteraction";
        const bool masked = label->property(MASKED).toBool();
        if (m_privacy) {
            // A status callback may update a label while it is already masked.
            // Preserve that new value without exposing it for one event loop.
            if (!masked || label->text() != hidden) {
                label->setProperty(RAW_TEXT, label->text());
                label->setProperty(RAW_TOOLTIP, label->toolTip());
                label->setProperty(RAW_ACCESSIBLE,
                                   label->accessibleDescription());
                label->setProperty(
                    RAW_INTERACTION,
                    static_cast<int>(label->textInteractionFlags()));
            }
            label->setText(hidden);
            label->setToolTip(QString{});
            label->setAccessibleDescription(QString{});
            label->setTextInteractionFlags(Qt::NoTextInteraction);
            label->setProperty(MASKED, true);
        } else if (masked) {
            label->setText(label->property(RAW_TEXT).toString());
            label->setToolTip(label->property(RAW_TOOLTIP).toString());
            label->setAccessibleDescription(
                label->property(RAW_ACCESSIBLE).toString());
            label->setTextInteractionFlags(Qt::TextInteractionFlags(
                label->property(RAW_INTERACTION).toInt()));
            label->setProperty(MASKED, false);
        }
    };

    for (QLabel* label : {m_paymasterTransferValue,
                          m_paymasterIdentityValue,
                          m_paymasterCostValue,
                          m_paymasterExpiryValue,
                          m_paymasterStateValue,
                          m_paymasterNextStepValue,
                          m_offersStatus,
                          m_offersUpdated,
                          m_clientSafetyStatus,
                          m_clientSafetyDetails,
                          m_sessionDiscoveryError}) {
        mask_label(label);
    }

    updateOfferCheckIcon();
    m_form.setPaymasterFormPrivacy(m_privacy);

    constexpr int RAW_TEXT_ROLE = Qt::UserRole + 70;
    constexpr int RAW_TOOLTIP_ROLE = Qt::UserRole + 71;
    constexpr int RAW_ACCESSIBLE_TEXT_ROLE = Qt::UserRole + 72;
    constexpr int RAW_ACCESSIBLE_DESCRIPTION_ROLE = Qt::UserRole + 73;
    constexpr int MASKED_ROLE = Qt::UserRole + 74;
    for (int row = 0; row < m_offersTable->rowCount(); ++row) {
        for (int column = 0; column < m_offersTable->columnCount(); ++column) {
            QTableWidgetItem* item = m_offersTable->item(row, column);
            if (!item) continue;
            const bool masked = item->data(MASKED_ROLE).toBool();
            if (m_privacy) {
                if (!masked || item->text() != hidden) {
                    item->setData(RAW_TEXT_ROLE, item->text());
                    item->setData(RAW_TOOLTIP_ROLE, item->toolTip());
                    item->setData(RAW_ACCESSIBLE_TEXT_ROLE,
                                  item->data(Qt::AccessibleTextRole));
                    item->setData(RAW_ACCESSIBLE_DESCRIPTION_ROLE,
                                  item->data(Qt::AccessibleDescriptionRole));
                }
                item->setText(hidden);
                item->setToolTip(QString{});
                item->setData(Qt::AccessibleTextRole, hidden);
                item->setData(Qt::AccessibleDescriptionRole, QString{});
                item->setData(MASKED_ROLE, true);
            } else if (masked) {
                item->setText(item->data(RAW_TEXT_ROLE).toString());
                item->setToolTip(item->data(RAW_TOOLTIP_ROLE).toString());
                item->setData(Qt::AccessibleTextRole,
                              item->data(RAW_ACCESSIBLE_TEXT_ROLE));
                item->setData(Qt::AccessibleDescriptionRole,
                              item->data(RAW_ACCESSIBLE_DESCRIPTION_ROLE));
                item->setData(MASKED_ROLE, false);
            }
        }
    }
    m_offersTable->setEnabled(!m_privacy);

    constexpr int RAW_COMBO_TEXT_ROLE = Qt::UserRole + 70;
    constexpr int COMBO_MASKED_ROLE = Qt::UserRole + 71;
    for (int index = 0; index < m_persistedPaymasterSessions->count(); ++index) {
        const bool masked = m_persistedPaymasterSessions
            ->itemData(index, COMBO_MASKED_ROLE).toBool();
        if (m_privacy) {
            const QString numbered_hidden =
                DigiDollarSendWidget::tr("Hidden persisted transfer %1").arg(index + 1);
            if (!masked || m_persistedPaymasterSessions->itemText(index) !=
                               numbered_hidden) {
                m_persistedPaymasterSessions->setItemData(
                    index, m_persistedPaymasterSessions->itemText(index),
                    RAW_COMBO_TEXT_ROLE);
            }
            m_persistedPaymasterSessions->setItemText(index,
                                                       numbered_hidden);
            m_persistedPaymasterSessions->setItemData(index, true,
                                                       COMBO_MASKED_ROLE);
        } else if (masked) {
            m_persistedPaymasterSessions->setItemText(
                index, m_persistedPaymasterSessions
                           ->itemData(index, RAW_COMBO_TEXT_ROLE).toString());
            m_persistedPaymasterSessions->setItemData(index, false,
                                                       COMBO_MASKED_ROLE);
        }
    }
    m_persistedPaymasterSessions->setEnabled(!m_privacy);
    m_leaveObservationButton->setEnabled(!m_privacy && m_walletModel && m_send.canLeaveObservation());
    m_loadPersistedPaymasterSessionButton->setEnabled(
        !m_privacy && !m_send.view().busy && !m_sessionDiscoveryPending && m_walletModel);

    if (m_privacy) {
        m_paymasterTechnicalButton->setChecked(false);
        m_paymasterTechnicalDetails->hide();
    }
    m_paymasterTechnicalButton->setEnabled(!m_privacy && !m_send.view().busy);
}

void PaymasterSendWidget::walletViewSelectionChanged(bool selected)
{
    if (!selected) {
        stopPaymasterPolling();
        m_send.walletDeselected();
        ++m_sessionObservationRevision;
        m_sessionObservationPending = false;
        m_sessionObservationScheduled = false;
        m_closeSessionAfterObservation = false;
        m_sessionDiscoveryPending = false;
        m_historyStatusTimer->stop();
        invalidatePaymasterOfferPreview(/*preserve_choice=*/true);
        setPaymasterBusy(false);
        return;
    }

    // Never resume the old continuation or a pending dialog. Read from the
    // original wallet even when it was switched away before prepare returned.
    refreshClientSafetyStatus();
    if (!m_send.view().requestId.isEmpty()) {
        refreshPaymasterSessionState();
    } else if (!m_sessionDiscoveryReady) {
        discoverPersistedPaymasterSessions();
    }
    updateHistoryWaitState();
}

void PaymasterSendWidget::setWalletModel(WalletModel* model)
{
    const bool wallet_changed = m_walletModel != model;
    if (wallet_changed) {
        m_replacementInputs = UniValue{UniValue::VARR};
        m_replacedProvider.clear();
        m_providerFirstReplacement.reset();
        m_providerFirstCheck->setChecked(false);
        m_send.walletChanged();
        disconnect(m_historyConnection);
        for (const auto& connection : m_sessionObservationConnections) disconnect(connection);
        m_sessionObservationConnections.clear();
        ++m_sessionObservationRevision;
        m_sessionObservationPending = false;
        m_sessionObservationScheduled = false;
        m_closeSessionAfterObservation = false;
        m_historyDeferredRefresh = false;
        m_historyWaitStarted.invalidate();
        m_historyStatusTimer->stop();
        // Invalidate every wallet-bound callback before touching visible
        // state. This is the Paymaster-local operation token across close and
        // wallet switch boundaries.
        m_paymasterRecheckRequired = false;
        setPaymasterNotice(QString{});
        m_sessionDiscoveryReady = false;
        m_sessionDiscoveryPending = false;
        m_sessionChooserActive = false;
        m_unverifiedRequestIds.clear();
        m_sessionDiscoveryProgress->hide();
        m_sessionDiscoveryError->clear();
        m_sessionDiscoveryError->hide();
        m_paymasterTransportState.clear();
        m_offerCheckState = OfferCheckState::NOT_CHECKED;
        m_offerExpiryTimer->stop();
        m_offerPreviewClock.invalidate();
        m_offersTable->setRowCount(0);
        m_offersStatus->setText(DigiDollarSendWidget::tr("Offers not checked for this wallet. Check offers or wait for the automatic check."));
        m_offersStatus->setAccessibleDescription(m_offersStatus->text());
        DigiDollarStatus::SetText(m_offersStatus, DigiDollarStatus::Kind::INFO);
        stopPaymasterPolling();
        m_paymasterPreviewRecipientCents = -1;
        m_paymasterPreviewServiceFeeCents = -1;
        m_paymasterPreviewTotalCents = -1;
        m_composeInputIntent = ComposeInputIntent::AMOUNT;
        if (m_subtractPaymasterFeeCheck) m_subtractPaymasterFeeCheck->setChecked(false);
        m_clientSafetyStatusKnown = false;
        m_clientSafetyConfigured = false;
        m_clientSafetyActiveReservations = 0;
        m_clientSafetyMaximumBps = -1;
        m_clientSafetyReservedCents = 0;
        m_clientSafetySpentTodayCents = 0;
        m_clientSafetyAvailableTodayCents = 0;
        m_clientSafetyError.clear();
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr("No active session"));
        m_paymasterIdentityValue->setText(DigiDollarSendWidget::tr("—"));
        m_paymasterCostValue->setText(DigiDollarSendWidget::tr("—"));
        m_paymasterExpiryValue->setText(DigiDollarSendWidget::tr("—"));
        m_paymasterSessionFrame->hide();
        m_persistedPaymasterSessions->clear();
        m_persistedPaymasterSessionsFrame->hide();
        invalidatePaymasterOfferPreview();
    }
    m_walletModel = model;
    if (wallet_changed && model) {
        m_sessionObservationConnections.push_back(connect(model, &WalletModel::walletViewSelectionChanged,
                                                         this, &PaymasterSendWidget::walletViewSelectionChanged));
        m_historyConnection = connect(model, &WalletModel::digiDollarHistoryRefreshStateChanged,
                                     this, &PaymasterSendWidget::updateHistoryWaitState);
        // WalletModel drives this existing table after a processed-tip change,
        // including same-height reorgs without a balance change. Observe model
        // events rather than relying on a terminal session's stopped polltimer.
        if (auto* transactions = model->getTransactionTableModel()) {
            const auto changed = [this] { queuePaymasterSessionObservation(); };
            m_sessionObservationConnections.push_back(connect(transactions, &QAbstractItemModel::dataChanged, this, changed));
            m_sessionObservationConnections.push_back(connect(transactions, &QAbstractItemModel::rowsInserted, this, changed));
            m_sessionObservationConnections.push_back(connect(transactions, &QAbstractItemModel::rowsRemoved, this, changed));
            m_sessionObservationConnections.push_back(connect(transactions, &QAbstractItemModel::modelReset, this, changed));
        }
    }

    if (m_walletModel) {
        // Connect wallet model signals
        m_form.updateBalance();
        refreshClientSafetyStatus();
        if (wallet_changed) discoverPersistedPaymasterSessions();
        // REMOVED: applyTheme() - Let CSS handle all theming
    } else {
        updateClientSafetyDisplay();
    }
    // Reset controls through the same path used by completed asynchronous
    // work. Assigning m_send.view().busy directly left buttons disabled after a
    // wallet switch, while enabling them without a wallet was equally wrong.
    // Keep controls and polling paused while response parsing or a modal
    // authorization/error dialog is active. The unlock lease was already
    // released by executePaymasterTransfer()'s callback.
    if (wallet_changed) {
        setPaymasterBusy(false);
    } else {
        updatePaymasterFocusMode();
    }
    applyPaymasterPrivacy();
    updateHistoryWaitState();
}

void PaymasterSendWidget::send(const QString& address, CAmount amount_cents)
{
    if (!m_walletModel || !m_walletModel->isWalletViewSelected() || m_send.view().busy) return;
    if (m_send.view().requestId.isEmpty()) {
        const QString problem = relayProfileProblem();
        if (!problem.isEmpty()) {
            m_form.showWarning(DigiDollarSendWidget::tr("Paymaster privacy"), problem);
            return;
        }
    }
    if (m_send.view().requestId.isEmpty() && historyBlocksPreparation()) {
        updateHistoryWaitState();
        return;
    }
    if (!m_sessionDiscoveryReady) {
        if (!m_sessionDiscoveryPending) discoverPersistedPaymasterSessions();
        return;
    }
    const double amount = amount_cents / 100.0;
    if (!m_clientSafetyStatusKnown || !m_clientSafetyConfigured) {
        m_form.showWarning(DigiDollarSendWidget::tr("Paymaster service-fee limits required"),
                    DigiDollarSendWidget::tr("Configure positive wallet-local Paymaster service-fee limits before "
                       "using Automatic or Paymaster fee funding."));
        return;
    }

    {
        const CAmount active_amount_cents = m_send.view().amountCents;
        const bool new_request = m_send.view().requestId.isEmpty();
        if (new_request) {
            m_paymasterRecheckRequired = false;
            setPaymasterNotice(QString{});
        }

        // This is a compose-view guard, not an authorization decision. Existing
        // sessions keep their Core-provided continuation/recovery actions, and
        // Automatic with no own DGB needs the same current offer as Paymaster.
        if (new_request && (!hasFeeFundingCandidate() ||
                            (preparesPaymasterPayment() && m_form.paymentInput().amount_cents != amount_cents))) {
            m_form.updateSendButton();
            return;
        }

        if (!new_request &&
            (address != m_send.view().address || amount_cents != active_amount_cents)) {
            m_form.showWarning(
                DigiDollarSendWidget::tr("Paymaster transfer already in progress"),
                DigiDollarSendWidget::tr("The active Paymaster request is bound to %1 for %2.\n\n"
                   "Changing its recipient or amount cannot reuse the same authorization. "
                   "Finish or safely cancel the active request before starting a different transfer.")
                    .arg(m_send.view().address, m_form.formatDDAmount(m_send.view().amount)));
            return;
        }

        // In explicit Paymaster mode, Send payment authorizes preparation
        // only. The exact provider/fee approval
        // remains mandatory. Automatic with own DGB first reviews a funding
        // check; suitable own DGB then requires explicit Own DGB selection.
        // Privacy mode still requires exposing the payment fields for review.
        const QPointer<PaymasterSendWidget> lifetime{this};
        const uint64_t wallet_generation = m_send.view().walletGeneration;
        if (new_request && hasInvoiceLink()) {
            const QString uri = m_invoiceLink;
            const QString voucher = requestInvoiceVoucher(uri, address, amount_cents);
            if (!lifetime || wallet_generation != m_send.view().walletGeneration ||
                uri != m_invoiceLink || !canOpenInvoice() || voucher.isEmpty()) return;
            m_invoiceVoucher = voucher;
        }
        if (new_request && (!preparesPaymasterPayment() || m_privacy) && !showConfirmationDialog(address, amount)) {
            return;
        }

        if (!lifetime || wallet_generation != m_send.view().walletGeneration || !m_walletModel) return;
        if (new_request && !hasFeeFundingCandidate()) {
            m_form.updateSendButton();
            return;
        }
        if (new_request) {
            if (!m_send.beginTransfer(QUuid::createUuid().toString(QUuid::WithoutBraces).toLower(),
                                     m_privacyCombo->currentData().toString())) return;
            m_paymasterStateValue->setText(DigiDollarSendWidget::tr("Preparing a new Paymaster request…"));
            m_paymasterIdentityValue->setText(DigiDollarSendWidget::tr("No provider selected yet"));
            m_paymasterCostValue->setText(DigiDollarSendWidget::tr("No service fee authorized yet"));
            m_paymasterExpiryValue->setText(DigiDollarSendWidget::tr("—"));
        }
        m_send.bindInput(address, amount_cents);
        executePaymasterTransfer(address, amount_cents,
                                 /*allow_unlock=*/false);
    }
}

void PaymasterSendWidget::resetEntry()
{
    if (m_send.view().requestId.isEmpty()) {
        m_replacementInputs = UniValue{UniValue::VARR};
        m_replacedProvider.clear();
        m_providerFirstReplacement.reset();
        m_providerFirstCheck->setChecked(false);
    }
    m_paymasterRecheckRequired = false;
    setPaymasterNotice(QString{});
    m_composeInputIntent = ComposeInputIntent::AMOUNT;
    m_paymasterPreviewRecipientCents = -1;
    m_paymasterPreviewServiceFeeCents = -1;
    m_paymasterPreviewTotalCents = -1;
    if (m_subtractPaymasterFeeCheck) m_subtractPaymasterFeeCheck->setChecked(false);
    const bool preserve_durable_session =
        m_send.view().sessionPersisted && !m_send.view().requestId.isEmpty();
    if (!m_paymasterPollTimer->isActive() && !preserve_durable_session) {
        if (!m_send.clearAfterClosure()) return;
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr("No active session"));
        m_paymasterIdentityValue->setText(DigiDollarSendWidget::tr("—"));
        m_paymasterCostValue->setText(DigiDollarSendWidget::tr("—"));
        m_paymasterExpiryValue->setText(DigiDollarSendWidget::tr("—"));
        m_paymasterSessionFrame->hide();
    } else if (preserve_durable_session) {
        m_paymasterStateValue->setText(DigiDollarSendWidget::tr(
            "The saved Paymaster transfer remains protected. Use the cancellation action shown for its current state."));
    }
    updatePaymasterFocusMode();
}

bool PaymasterSendWidget::subtractFee() const
{
    return !hasInvoiceLink() && m_subtractPaymasterFeeCheck && m_subtractPaymasterFeeCheck->isChecked();
}

bool PaymasterSendWidget::DescribeBackendError(
    const QString& reasonFailed, QString& errorTitle, QString& errorMessage)
{
    if (reasonFailed.contains(QStringLiteral("PAYMASTER_HIGH_PRIVACY_RELAY_UNAVAILABLE"))) {
        errorTitle = DigiDollarSendWidget::tr("Paymaster privacy");
        errorMessage = ProviderFirstPrivacyWarning();
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_CLIENT_PERCENTAGE_FEE_LIMIT_EXCEEDED"))) {
        errorTitle = DigiDollarSendWidget::tr("Paymaster percentage limit exceeded");
        errorMessage = DigiDollarSendWidget::tr("The actual service fee exceeds your saved percentage of the amount received. Choose a cheaper offer or review your service-fee limits. No new signature was created.");
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_CLIENT_SAFETY"))) {
        errorTitle = DigiDollarSendWidget::tr("Paymaster service-fee limits required");
        errorMessage = DigiDollarSendWidget::tr(
            "This wallet does not yet have valid Paymaster service-fee limits.\n\n"
            "Return to Network fee and select Set service-fee limits. No provider "
            "can be used until positive wallet-local limits are saved.\n\n"
            "Technical details: %1").arg(reasonFailed);
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_NO_EXACT_GROSS_OFFER"))) {
        errorTitle = DigiDollarSendWidget::tr("No exact Paymaster split available");
        errorMessage = DigiDollarSendWidget::tr(
            "No current offer can split this total exactly into a recipient amount and "
            "the provider's rounded service fee. No $DD was reserved or signed.\n\n"
            "Try a sponsored offer, another provider, or change the total by one cent.\n\n"
            "Technical details: %1").arg(reasonFailed);
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_SWEEP_BALANCE_CHANGED"))) {
        errorTitle = DigiDollarSendWidget::tr("Spendable $DD balance changed");
        errorMessage = DigiDollarSendWidget::tr(
            "The confirmed, ordinary spendable $DD inputs changed after Wallet emptying "
            "was previewed. Core stopped before authorizing a different total.\n\n"
            "Refresh the balance and start Wallet emptying again. Reserved, pending and "
            "Paymaster-pool $DD remain untouched.\n\nTechnical details: %1")
            .arg(reasonFailed);
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_SELECTED_OFFER_UNAVAILABLE"))) {
        errorTitle = DigiDollarSendWidget::tr("Selected Paymaster offer unavailable");
        errorMessage = DigiDollarSendWidget::tr("The selected offer changed or is no longer available. Refresh the offers and choose a Paymaster again. No other provider was selected for this request.");
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_NO_ELIGIBLE_OFFER"))) {
        errorTitle = DigiDollarSendWidget::tr("No suitable Paymaster available");
        errorMessage = DigiDollarSendWidget::tr(
            "No currently advertised provider matches this amount, fee limit and "
            "privacy selection.\n\nTry again later, raise only the limit you are "
            "comfortable paying, or select Own DGB.\n\nTechnical details: %1")
            .arg(reasonFailed);
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_PROXY_OR_ENDPOINT_UNREACHABLE"))) {
        errorTitle = DigiDollarSendWidget::tr("Paymaster provider unreachable");
        errorMessage = DigiDollarSendWidget::tr(
            "The provider endpoint or your configured proxy could not be reached. "
            "The provider may have stopped; its announcement can remain listed until it expires.\n\n"
            "If you use Tor, check your local Tor connection. Otherwise try again later "
            "or use another provider. Check the current transfer's status for safe retry "
            "or cancellation options.\n\nTechnical details: %1").arg(reasonFailed);
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_DIRECT_CONNECTION_FAILED"))) {
        errorTitle = DigiDollarSendWidget::tr("Paymaster connection failed");
        errorMessage = DigiDollarSendWidget::tr(
            "The provider exchange did not complete. The provider may be busy, "
            "an admission limit may have been reached, or the connection may have been interrupted.\n\n"
            "Try again later or use another provider. Check the current transfer's status "
            "for safe retry or cancellation options.\n\nTechnical details: %1").arg(reasonFailed);
    } else if (reasonFailed.startsWith(QStringLiteral("PAYMASTER_DD_INPUT_SELECTION_FAILED: "))) {
        errorTitle = DigiDollarSendWidget::tr("Cannot fund the Paymaster payment");
        errorMessage = DigiDollarSendWidget::tr(
            "The payment and Paymaster fee cannot be funded with the current $DD inputs.\n\n%1")
            .arg(reasonFailed.mid(QStringLiteral("PAYMASTER_DD_INPUT_SELECTION_FAILED: ").size()));
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_INSUFFICIENT_USER_DD"))) {
        errorTitle = DigiDollarSendWidget::tr("Not enough $DD for the selected offer");
        errorMessage = DigiDollarSendWidget::tr(
            "The recipient amount is available, but this wallet cannot also cover the "
            "exact user-paid Paymaster service fee. No transaction was signed.\n\n"
            "Choose a lower-fee or sponsored offer, send a smaller amount, or select "
            "Own DGB.\n\nTechnical details: %1").arg(reasonFailed);
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_SAFETY_LIMIT_EXHAUSTED"))) {
        errorTitle = DigiDollarSendWidget::tr("Paymaster daily limit reached");
        errorMessage = DigiDollarSendWidget::tr(
            "This wallet's service-fee budget is already reserved or spent for the "
            "current rolling day. Existing sessions remain protected.\n\n"
            "Technical details: %1").arg(reasonFailed);
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_NODE_NOT_READY")) ||
               reasonFailed.contains(QStringLiteral("PAYMASTER_TXINDEX_NOT_READY"))) {
        errorTitle = DigiDollarSendWidget::tr("Paymaster is not ready");
        errorMessage = DigiDollarSendWidget::tr(
            "The node is not currently ready for Paymaster transfers. Check node "
            "synchronization, txindex and Paymaster prerequisites, or select Own DGB.\n\n"
            "Technical details: %1").arg(reasonFailed);
    } else if (reasonFailed.contains(QStringLiteral("PAYMASTER_SESSION_DATABASE_READ"))) {
        errorTitle = DigiDollarSendWidget::tr("Paymaster wallet data unavailable");
        errorMessage = DigiDollarSendWidget::tr(
            "Core could not safely read this wallet's persisted Paymaster session. "
            "Core stopped rather than continue without authoritative persisted session "
            "state. It did not create a replacement authorization; existing reservations "
            "or prior authorizations may remain protected.\n\n"
            "Do not delete the wallet or repeatedly start a new transfer. Preserve the "
            "wallet backup and debug log, restart Core once, and check the protected "
            "session again. If the error remains, use a verified wallet backup or seek "
            "technical support before changing the wallet files.\n\n"
            "Technical details: %1").arg(reasonFailed);
    } else {
        return false;
    }
    return true;
}
