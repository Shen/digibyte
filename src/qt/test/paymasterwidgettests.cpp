// Copyright (c) 2025 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <core_io.h>
#include <qt/test/paymasterwidgettests.h>
#include <qt/test/digidollartestutil.h>
#include <qt/test/util.h>

#include <coins.h>
#include <consensus/digidollar.h>
#include <digidollar/scripts.h>
#include <interfaces/chain.h>
#include <interfaces/node.h>
#include <key_io.h>
#include <node/interface_ui.h>
#include <paymaster/directory.h>
#include <paymaster/provider.h>
#include <paymaster/setup.h>
#include <primitives/transaction.h>
#include <qt/clientmodel.h>
#include <qt/digidollarsendwidget.h>
#include <qt/digidollarcoincontroldialog.h>
#include <qt/digidollarstatus.h>
#include <qt/digidollartab.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/rpcconsole.h>
#include <qt/paymasterconfirmation.h>
#include <qt/paymasteramount.h>
#include <qt/paymastersendwidget.h>
#include <qt/paymastersendcontroller.h>
#include <qt/paymasterwidget.h>
#include <qt/paymasterprovider_internal.h>
#include <qt/paymasteroperation.h>
#include <paymaster/manager.h>
#include <qt/platformstyle.h>
#include <qt/walletmodel.h>
#include <qt/transactiontablemodel.h>
#include <qt/paymasterwallet.h>
#include <script/standard.h>
#include <rpc/server.h>
#include <support/allocators/secure.h>
#include <test/util/setup_common.h>
#include <timedata.h>
#include <util/strencodings.h>
#include <validation.h>
#include <wallet/ddcoincontrol.h>
#include <wallet/digidollarwallet.h>
#include <wallet/paymasterapplication_internal.h>
#include <wallet/paymasterclient.h>
#include <wallet/paymasterstore.h>
#include <wallet/paymasterclientview.h>
#include <wallet/rpc/paymaster_internal.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/spend.h>
#include <wallet/test/paymaster_chain.h>
#include <wallet/test/util.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <univalue.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <future>
#include <memory>
#include <map>
#include <optional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>

#include <QApplication>
#include <QAccessible>
#include <QColor>
#include <QCheckBox>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QCoreApplication>
#include <QFile>
#include <QFocusEvent>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QPlainTextEdit>
#include <QHeaderView>
#include <QImage>
#include <QLabel>
#include <QInputDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QPalette>
#include <QPushButton>
#include <QRegularExpression>
#include <QProgressBar>
#include <QScrollArea>
#include <QScrollBar>
#include <QVBoxLayout>
#include <QComboBox>
#include <QRadioButton>
#include <QTableWidget>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QSignalSpy>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>
#include <QStackedWidget>
#include <QListWidget>
#include <QWizard>
#include <QTimer>
#include <QThread>
#include <QTreeWidget>
#include <QTemporaryDir>
#include <QtTest/QtTestWidgets>
#include <QtWidgets/qtestsupport_widgets.h>

namespace {
UniValue ProviderApplicationError(const char* code, const char* disposition = "reconcile", int rpc_code = RPC_WALLET_ERROR)
{
    UniValue error = JSONRPCError(rpc_code, code);
    UniValue data{UniValue::VOBJ};
    data.pushKV("paymaster_code", code);
    data.pushKV("disposition", disposition);
    error.pushKV("data", std::move(data));
    return error;
}

UniValue MissingPaymasterSessionError()
{
    UniValue error = JSONRPCError(-4, "PAYMASTER_SESSION_NOT_FOUND: Paymaster session not found");
    UniValue data{UniValue::VOBJ};
    data.pushKV("paymaster_code", "PAYMASTER_SESSION_NOT_FOUND");
    data.pushKV("disposition", "reconcile");
    data.pushKV("session_absent", true);
    error.pushKV("data", std::move(data));
    return error;
}

void SelectPaymasterPage(QStackedWidget* pages, QWidget* page)
{
    auto* parent = qobject_cast<QStackedWidget*>(page->parentWidget());
    QVERIFY(parent);
    if (parent != pages) pages->setCurrentWidget(parent);
    parent->setCurrentWidget(page);
}

QWidget* CurrentPaymasterPage(QStackedWidget* pages)
{
    auto* settings = qobject_cast<QStackedWidget*>(pages->currentWidget());
    return settings ? settings->currentWidget() : pages->currentWidget();
}
} // namespace

using wallet::AddWallet;
using wallet::CreateMockableWalletDatabase;
using wallet::RemoveWallet;
using wallet::WALLET_FLAG_DESCRIPTORS;
using wallet::WALLET_FLAG_DISABLE_PRIVATE_KEYS;
using wallet::WalletContext;
using wallet::WalletRescanReserver;

using DigiDollarTest::DigiDollarMiniGUI;
using DigiDollarTest::SetupDescriptorsWallet;

namespace {

UniValue GuidedOperatorSnapshot();

UniValue PaymasterOverviewFinance()
{
    // Deliberately no events/daily_totals: include_events=false omits them.
    UniValue result;
    if (!result.read(R"({"period":"all","history_partially_reconstructable":false,
        "period_summaries":{"all":{"service_fee_income_cents":125,"dgb_operating_cost_satoshis":20000000,"successful_transfers":5}},
        "pool_capital":{"dgb_available_satoshis":500000000,"dgb_reserved_satoshis":100000000,"dgb_pending_satoshis":50000000,
        "carrier_base_cents":400,"carrier_earned_cents":25,"carrier_withdrawable_cents":20,"pending_maintenance_transactions":1}})"))
        throw std::runtime_error("Invalid overview finance fixture");
    result.pushKV("provider_id", std::string(64, 'a'));
    return result;
}

UniValue PaymasterLiquiditySlotStatus(int ready, int pending, int missing,
                                      int target)
{
    UniValue status{UniValue::VOBJ};
    status.pushKV("ready", ready);
    status.pushKV("pending", pending);
    status.pushKV("reserved", 0);
    status.pushKV("missing", missing);
    status.pushKV("target", target);
    status.pushKV("counted_toward_target",
                  std::min(target, ready + pending));
    return status;
}

UniValue PaymasterLiquidityStatus(const std::string& state, bool configured,
                                  bool approved, int missing,
                                  int pending = 0,
                                  bool targets_satisfy_provider_policy = true)
{
    UniValue policy{UniValue::VOBJ};
    policy.pushKV("automatic_replenishment", true);
    policy.pushKV("paid_maintenance_approved", approved);
    policy.pushKV("target_admission_dgb", 3);
    policy.pushKV("target_operational_dgb", 1);
    policy.pushKV("target_admission_carriers", 3);
    policy.pushKV("target_operational_carriers",
                  targets_satisfy_provider_policy ? 1 : 0);
    policy.pushKV("maximum_maintenance_fee_per_transaction_satoshis", 10000000);
    policy.pushKV("maximum_maintenance_fee_per_hour_satoshis", 50000000);
    policy.pushKV("maximum_maintenance_fee_per_day_satoshis", 200000000);

    UniValue result{UniValue::VOBJ};
    result.pushKV("policy_configured", configured);
    result.pushKV("targets_satisfy_provider_policy",
                  targets_satisfy_provider_policy);
    result.pushKV("maintenance_state", state);
    result.pushKV("policy", std::move(policy));
    result.pushKV("admission_dgb",
                  PaymasterLiquiditySlotStatus(3, 0, 0, 3));
    result.pushKV("operational_dgb",
                  PaymasterLiquiditySlotStatus(
                      (missing > 0 || pending > 0) ? 0 : 1,
                      pending, missing, 1));
    result.pushKV("admission_carriers",
                  PaymasterLiquiditySlotStatus(3, 0, 0, 3));
    result.pushKV("operational_carriers",
                  PaymasterLiquiditySlotStatus(
                      targets_satisfy_provider_policy ? 1 : 0, 0, 0,
                      targets_satisfy_provider_policy ? 1 : 0));
    result.pushKV("maintenance_fee_reserved_satoshis", 1000000);
    result.pushKV("maintenance_fee_planned_satoshis", pending > 0 ? 0 : 1000000);
    result.pushKV("maintenance_fee_broadcast_satoshis", pending > 0 ? 1000000 : 0);
    result.pushKV("maintenance_fee_spent_last_hour_satoshis", 2000000);
    result.pushKV("maintenance_fee_spent_last_day_satoshis", 3000000);
    result.pushKV("carrier_base_cents", 100);
    result.pushKV("carrier_withdrawable_excess_cents", 6);
    result.pushKV("readiness_errors", UniValue{UniValue::VARR});
    return result;
}

UniValue PaymasterLiquidityPoolStatus()
{
    UniValue available{UniValue::VOBJ};
    available.pushKV("state", "available");
    available.pushKV("purpose", "operational");
    available.pushKV("asset", "dd_carrier");
    available.pushKV("txid",
                     "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    available.pushKV("vout", 1);
    available.pushKV("dgb_satoshis", 0);
    available.pushKV("dd_cents", 106);
    available.pushKV("confirmation_height", 120);
    available.pushKV("updated_at", 1000);

    UniValue pending_carrier{UniValue::VOBJ};
    pending_carrier.pushKV("state", "pending_successor");
    pending_carrier.pushKV("purpose", "operational");
    pending_carrier.pushKV("asset", "dd_carrier");
    pending_carrier.pushKV(
        "txid",
        "1123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    pending_carrier.pushKV("vout", 2);
    pending_carrier.pushKV("dgb_satoshis", 0);
    pending_carrier.pushKV("dd_cents", 103);
    pending_carrier.pushKV("confirmation_height", 0);
    pending_carrier.pushKV("updated_at", 1001);

    UniValue pending_dgb{UniValue::VOBJ};
    pending_dgb.pushKV("state", "pending_successor");
    pending_dgb.pushKV("purpose", "operational");
    pending_dgb.pushKV("asset", "dgb");
    pending_dgb.pushKV(
        "txid",
        "2123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    pending_dgb.pushKV("vout", 3);
    pending_dgb.pushKV("dgb_satoshis", 10000000);
    pending_dgb.pushKV("dd_cents", 0);
    pending_dgb.pushKV("confirmation_height", 0);
    pending_dgb.pushKV("updated_at", 1002);

    UniValue pool{UniValue::VARR};
    pool.push_back(std::move(available));
    pool.push_back(std::move(pending_carrier));
    pool.push_back(std::move(pending_dgb));
    UniValue result{UniValue::VOBJ};
    result.pushKV("pool", std::move(pool));
    return result;
}

UniValue PaymasterClientSafetyStatus()
{
    UniValue policy{UniValue::VOBJ};
    policy.pushKV("maximum_service_fee_per_transaction_cents", 100);
    policy.pushKV("maximum_service_fee_per_day_cents", 1000);

    UniValue result{UniValue::VOBJ};
    result.pushKV("configured", true);
    result.pushKV("policy", std::move(policy));
    result.pushKV("active_reservations", 0);
    result.pushKV("reserved_service_fee_cents", 0);
    result.pushKV("spent_service_fee_last_day_cents", 0);
    result.pushKV("available_service_fee_today_cents", 1000);
    return result;
}

UniValue PaymasterOffer(const std::string& display_name,
                        const std::string& provider_id,
                        const std::string& funding_model,
                        int64_t service_fee_cents,
                        int64_t payment_cents,
                        bool established_reputation,
                        int64_t expires_at,
                        int fee_rate_bps = 50,
                        int64_t maximum_user_paid_service_fee_cents = 0)
{
    UniValue offer{UniValue::VOBJ};
    offer.pushKV("display_name", display_name);
    offer.pushKV("provider_id", provider_id);
    offer.pushKV("offer_id", "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd");
    offer.pushKV("policy_hash", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    offer.pushKV("funding_model", funding_model);
    offer.pushKV("fee_rate_bps",
                 funding_model == "user_paid" ? fee_rate_bps : 0);
    offer.pushKV("maximum_user_paid_service_fee_cents",
                 funding_model == "user_paid"
                     ? maximum_user_paid_service_fee_cents
                     : 0);
    offer.pushKV("service_fee_cents", service_fee_cents);
    offer.pushKV("payment_cents", payment_cents);
    offer.pushKV("user_total_cents", payment_cents + service_fee_cents);
    offer.pushKV("subtract_paymaster_fee_from_amount", false);
    offer.pushKV("reputation_sufficient_data", established_reputation);
    offer.pushKV("success_rate_basis_points", established_reputation ? 9875 : 0);
    offer.pushKV("expires_at", expires_at);
    return offer;
}

UniValue PaymasterPublicOffers(int64_t amount_cents = 325)
{
    UniValue offers{UniValue::VARR};
    offers.push_back(PaymasterOffer("Provider", std::string(64, 'b'), "user_paid", 2,
                                   amount_cents, false, QDateTime::currentSecsSinceEpoch() + 600));
    return offers;
}

UniValue EmptyPaymasterSessionList()
{
    UniValue result{UniValue::VOBJ};
    result.pushKV("active_only", true);
    result.pushKV("count", 0);
    result.pushKV("next_cursor", UniValue{});
    result.pushKV("sessions", UniValue{UniValue::VARR});
    return result;
}

UniValue PaymasterSessionView(const std::string& state,
                              const std::string& artifact,
                              const std::string& attempt_state,
                              bool include_recipient = true,
                              int64_t recovery_expires_at = 2000000000,
                              bool recovery_expired = false)
{
    const std::string provider(64, 'b');
    UniValue session{UniValue::VOBJ};
    session.pushKV("request_id", "00000000-0000-4000-8000-000000000001");
    session.pushKV("session_id", std::string(64, '1'));
    session.pushKV("canonical_request_hash", std::string(64, 'c'));
    session.pushKV("requested_fee_mode", "paymaster");
    session.pushKV("subtract_paymaster_fee_from_amount", false);
    session.pushKV("send_all_spendable_dd", false);
    session.pushKV("session_state", state);
    session.pushKV("payment_confirmed", state == "CONFIRMED");
    if (const auto parsed = DigiDollar::Paymaster::ParseSessionStateName(state)) {
        if (const auto deadline = DigiDollar::Paymaster::ClientRecoverySuggestedAt(*parsed, 0)) {
            session.pushKV("recovery_suggested_at", *deadline);
        }
    }
    // Mirrors Core's canonical outcome for these confirmed fixtures.
    session.pushKV("outcome", state == "CONFIRMED" ? "paid" :
                   state == "CANCELED_SAFE" ? "recovered" :
                   state == "FAILED" || state == "CONFLICTED" ? "attention" : "pending");
    session.pushKV("status", state == "CONFIRMED" ? "success" :
                   state == "CANCELED_SAFE" ? "canceled" :
                   state == "FAILED" ? "failed" :
                   state == "CONFLICTED" ? "conflicted" : "pending");
    session.pushKV("pending_phase", "NONE");
    session.pushKV("broadcast_state",
                   state == "MEMPOOL" ? "accepted_mempool" :
                   state == "CONFIRMED" || state == "CANCELED_SAFE"
                       ? "confirmed" : "not_attempted");
    session.pushKV("confirmation_state",
                   state == "CONFIRMED" ? "payment_confirmed" :
                   state == "CANCELED_SAFE" ? "recovery_confirmed" :
                   state == "CONFLICTED" ? "conflicted" : "unconfirmed");
    session.pushKV("final", state == "CONFIRMED" ||
                                state == "CANCELED_SAFE" ||
                                state == "FAILED" || state == "CONFLICTED");
    if (include_recipient || !attempt_state.empty()) {
        session.pushKV("provider_id", provider);
        session.pushKV("policy_hash", std::string(64, 'a'));
    }
    session.pushKV("privacy_profile", "standard");
    if (include_recipient) {
        session.pushKV("to_address",
                       "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
        session.pushKV("requested_amount_cents", 325);
        session.pushKV("payment_cents", 325);
        session.pushKV("service_fee_cents", 2);
        session.pushKV("user_total_cents", 327);
        UniValue order{UniValue::VOBJ};
        for (const char* name : {"request_id", "session_id", "canonical_request_hash", "to_address", "requested_amount_cents",
                                "subtract_paymaster_fee_from_amount", "send_all_spendable_dd"}) order.pushKV(name, session.find_value(name));
        order.pushKV("fee_mode", "paymaster");
        order.pushKV("privacy", "standard");
        order.pushKV("selection", "lowest_total_cost");
        order.pushKV("maximum_paymaster_fee_cents", 100);
        order.pushKV("maximum_provider_attempts", 3);
        UniValue input{UniValue::VOBJ}, inputs{UniValue::VARR};
        input.pushKV("txid", std::string(64, 'f'));
        input.pushKV("vout", 0);
        inputs.push_back(input);
        order.pushKV("selected_inputs", inputs);
        session.pushKV("resume_order_available", true);
        session.pushKV("resume_order", order);
    }
    session.pushKV("expires_at", int64_t{2000000000});
    if (state == "MEMPOOL" || state == "CONFIRMED") {
        session.pushKV("txid", std::string(64, 'e'));
    }

    UniValue result{UniValue::VOBJ};
    result.pushKV("action", "refresh");
    result.pushKV("session", std::move(session));
    if (attempt_state.empty()) {
        result.pushKV("attempt", UniValue{UniValue::VNULL});
    } else {
        UniValue attempt{UniValue::VOBJ};
        attempt.pushKV("attempt_state", attempt_state);
        attempt.pushKV("provider_id", provider);
        attempt.pushKV("privacy_profile", "standard");
        result.pushKV("attempt", std::move(attempt));
    }
    result.pushKV("artifact", artifact);
    if (artifact == "alternative_recovery") {
        UniValue recovery{UniValue::VOBJ};
        recovery.pushKV("phase", "response_validated");
        recovery.pushKV("expires_at", recovery_expires_at);
        recovery.pushKV("expired", recovery_expired);
        result.pushKV("recovery", std::move(recovery));
    } else {
        result.pushKV("recovery", UniValue{UniValue::VNULL});
    }
    result.pushKV("requires_attention",
                  state == "FAILED" || state == "CONFLICTED");
    // Core proves unsigned closure only when a failed session needs no
    // attention; fixtures that model that closure set the token themselves.
    result.pushKV("unsigned_closed", false);
    UniValue actions{UniValue::VARR};
    actions.push_back("refresh");
    if (artifact == "none" && state != "FAILED" &&
        state != "CONFLICTED") {
        actions.push_back("resume");
        actions.push_back("abandon_unsigned");
        if (!attempt_state.empty()) actions.push_back("fallback");
    }
    if ((artifact == "user_psbt" || artifact == "final_transaction") &&
        state != "CONFIRMED") {
        actions.push_back("retry_same");
        actions.push_back("cancel_to_self");
    }
    if (artifact == "alternative_recovery") {
        actions.push_back("recover");
        actions.push_back("cancel_to_self");
    }
    result.pushKV("allowed_actions", std::move(actions));
    if (state == "MEMPOOL" || state == "CONFIRMED") {
        result.pushKV("result_status", "final_committed");
        result.pushKV("result_sequence", 1);
    } else {
        result.pushKV("result_status", UniValue{UniValue::VNULL});
        result.pushKV("result_sequence", UniValue{UniValue::VNULL});
    }
    return result;
}

UniValue PaymasterConfirmationObservation(bool recovery, bool confirmed)
{
    auto result = PaymasterSessionView(confirmed ? recovery ? "CANCELED_SAFE" : "CONFIRMED" : "PENDING_PROVIDER",
        recovery ? "alternative_recovery" : "final_transaction", "MEMPOOL");
    if (recovery) {
        auto session = result.find_value("session");
        session.pushKV("recovery_txid", std::string(64, 'f'));
        UniValue observation{UniValue::VOBJ}, payment_view{UniValue::VOBJ};
        observation.pushKV("details_available", true);
        observation.pushKV("observation_available", true);
        observation.pushKV("confirmations", confirmed ? 1 : 0);
        observation.pushKV("txid", std::string(64, 'f'));
        payment_view.pushKV("recovery", observation);
        session.pushKV("payment_view", payment_view);
        result.pushKV("session", session);
        auto retained = result.find_value("recovery");
        retained.pushKV("phase", "final_committed");
        result.pushKV("recovery", retained);
    }
    return result;
}

UniValue PaymasterAuthorizationResult(bool authorization_required,
                                      const std::string& commitment,
                                      const std::string& state,
                                      const std::string& artifact)
{
    UniValue result{UniValue::VOBJ};
    result.pushKV("request_id", "00000000-0000-4000-8000-000000000001");
    result.pushKV("session_id", std::string(64, '1'));
    result.pushKV("session_state", state);
    result.pushKV("status", "pending");
    result.pushKV("payment_confirmed", false);
    result.pushKV("pending_phase", "NONE");
    result.pushKV("broadcast_state", "not_attempted");
    result.pushKV("confirmation_state", "unconfirmed");
    result.pushKV("provider_id", std::string(64, 'b'));
    result.pushKV("offer_id", std::string(64, 'd'));
    result.pushKV("policy_hash", std::string(64, 'a'));
    result.pushKV("funding_model", "user_paid");
    result.pushKV("to_address",
                  "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    result.pushKV("privacy_profile", "standard");
    result.pushKV("artifact", artifact);
    result.pushKV("payment_cents", 325);
    result.pushKV("service_fee_cents", 2);
    result.pushKV("user_total_cents", 327);
    result.pushKV("expires_at", int64_t{2000000000});
    result.pushKV("result_status", UniValue{UniValue::VNULL});
    result.pushKV("result_sequence", UniValue{UniValue::VNULL});
    result.pushKV("authorization_required", authorization_required);
    result.pushKV("authorization_commitment", commitment);
    return result;
}

UniValue FinanceTestSnapshot()
{
    const auto summary = [](qint64 income, qint64 cost,
                            qint64 transfers) {
        UniValue value{UniValue::VOBJ};
        value.pushKV("service_fee_income_cents", income);
        value.pushKV("dgb_operating_cost_satoshis", cost);
        value.pushKV("successful_transfers", transfers);
        return value;
    };
    const std::string provider_id(64, 'a');
    UniValue finance{UniValue::VOBJ};
    finance.pushKV("provider_id", provider_id);
    finance.pushKV("period", "30d");
    finance.pushKV("revision", 1);
    finance.pushKV("service_fee_income_cents", 125);
    finance.pushKV("dgb_operating_cost_satoshis", 100000);
    finance.pushKV("successful_transfers", 5);
    finance.pushKV("average_service_fee_cents", 25);
    finance.pushKV("user_paid_transfers", 3);
    finance.pushKV("public_sponsored_transfers", 1);
    finance.pushKV("restricted_sponsored_transfers", 1);
    const auto model_summary = [](qint64 transfers, qint64 income,
                                  qint64 cost) {
        UniValue value{UniValue::VOBJ};
        value.pushKV("successful_transfers", transfers);
        value.pushKV("service_fee_income_cents", income);
        value.pushKV("dgb_operating_cost_satoshis", cost);
        return value;
    };
    UniValue model_breakdown{UniValue::VOBJ};
    model_breakdown.pushKV("user_paid", model_summary(3, 125, 60000));
    model_breakdown.pushKV("public_sponsored", model_summary(1, 0, 20000));
    model_breakdown.pushKV("restricted_sponsored",
                           model_summary(1, 0, 20000));
    finance.pushKV("model_breakdown", std::move(model_breakdown));
    UniValue summaries{UniValue::VOBJ};
    summaries.pushKV("today", summary(25, 10000, 1));
    summaries.pushKV("7d", summary(75, 50000, 3));
    summaries.pushKV("30d", summary(125, 100000, 5));
    summaries.pushKV("all", summary(250, 200000, 10));
    finance.pushKV("period_summaries", std::move(summaries));
    finance.pushKV("history_partially_reconstructable", false);
    finance.pushKV("history_complete_from", 100);
    finance.pushKV("backup_required", true);
    finance.pushKV("last_successful_backup_at", 0);
    finance.pushKV("external_backup_acknowledged_at", 0);
    finance.pushKV("oracle_price_micro_usd", 500000);
    finance.pushKV("valuation_time", 200);
    finance.pushKV("estimated_result_usd", 1.2495);
    UniValue capital{UniValue::VOBJ};
    capital.pushKV("dgb_available_satoshis", 500000000);
    capital.pushKV("dgb_reserved_satoshis", 100000000);
    capital.pushKV("dgb_pending_satoshis", 50000000);
    capital.pushKV("carrier_base_cents", 400);
    capital.pushKV("carrier_earned_cents", 25);
    capital.pushKV("carrier_withdrawable_cents", 20);
    capital.pushKV("pending_maintenance_transactions", 1);
    finance.pushKV("pool_capital", std::move(capital));
    UniValue daily_totals{UniValue::VARR};
    UniValue day{UniValue::VOBJ};
    day.pushKV("day_start", 86400);
    day.pushKV("service_fee_income_cents", 25);
    day.pushKV("dgb_operating_cost_satoshis", 10000);
    day.pushKV("successful_transfers", 1);
    day.pushKV("maintenance_transactions", 2);
    daily_totals.push_back(std::move(day));
    finance.pushKV("daily_totals", std::move(daily_totals));
    UniValue events{UniValue::VARR};
    UniValue event{UniValue::VOBJ};
    event.pushKV("event_id", std::string(64, 'b'));
    event.pushKV("kind", "transfer");
    event.pushKV("state", "confirmed");
    event.pushKV("dd_income_cents", 25);
    event.pushKV("dgb_cost_satoshis", 10000);
    event.pushKV("created_at", 150);
    event.pushKV("confirmed_at", 160);
    event.pushKV("funding_model", "user_paid");
    event.pushKV("transaction_id", std::string(64, 'c'));
    events.push_back(std::move(event));
    finance.pushKV("events", std::move(events));

    return finance;
}

} // namespace

void PaymasterWidgetTests::paymasterBatchConsoleRedaction()
{
    for (const std::string command : {"sendmanydigidollar", "issuemerchantpaymastervoucher"}) {
        const std::string input = "help(" + command + "(SYNTHETIC_VOUCHER))";
        std::string result, filtered;
        QVERIFY(RPCConsole::RPCParseCommandLine(nullptr, result, input, false, &filtered));
        QVERIFY(filtered.find("SYNTHETIC_VOUCHER") == std::string::npos);
        QVERIFY(filtered.find(command) != std::string::npos);
    }
    std::string result, filtered;
    QVERIFY(RPCConsole::RPCParseCommandLine(nullptr, result, "getblockcount", false, &filtered));
    QVERIFY(filtered == "getblockcount");
}

void PaymasterWidgetTests::paymasterLiquidityPolicyDefaultsAndApprovalGuard()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());
    QStackedWidget* paymaster_tabs = tab.findChild<QStackedWidget*>(
        QStringLiteral("paymasterOperatorPages"));
    QWidget* liquidity_page = tab.findChild<QWidget*>(
        QStringLiteral("paymasterLiquidityPage"));
    QVERIFY(paymaster_tabs != nullptr);
    QVERIFY(liquidity_page != nullptr);
    tab.findChild<QStackedWidget*>("paymasterSettingsPages")->setEnabled(true);

    QVERIFY(tab.findChild<QStackedWidget*>("paymasterSettingsPages")->indexOf(liquidity_page) >= 0);
    liquidity_page->setEnabled(true);
    QVERIFY(liquidity_page->isEnabled());

    QCheckBox* automatic = tab.findChild<QCheckBox*>(
        QStringLiteral("paymasterAutomaticReplenishment"));
    QCheckBox* approved = tab.findChild<QCheckBox*>(
        QStringLiteral("paymasterPaidMaintenanceApproved"));
    QLineEdit* per_transaction = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterMaintenanceFeePerTransaction"));
    QLineEdit* per_hour = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterMaintenanceFeePerHour"));
    QLineEdit* per_day = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterMaintenanceFeePerDay"));
    QSpinBox* admission_dgb = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterAdmissionDgbSlots"));
    QSpinBox* operational_dgb = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterOperationalDgbSlots"));
    QSpinBox* admission_carriers = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterAdmissionCarrierSlots"));
    QSpinBox* operational_carriers = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterOperationalCarrierSlots"));
    QLineEdit* maintenance_fee_per_transaction = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterMaintenanceFeePerTransaction"));
    QLabel* status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityPolicyStatus"));
    QLabel* target_save_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityTargetSaveStatus"));
    QPushButton* save = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterSaveLiquidityPolicy"));
    QPushButton* restore = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterRestoreLiquidityDefaults"));
    QPushButton* advanced = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterAdvancedLiquidityToggle"));
    QPushButton* primary_save = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterSaveLiquidityPolicyPrimary"));

    QVERIFY(automatic != nullptr);
    QVERIFY(approved != nullptr);
    QVERIFY(per_transaction != nullptr);
    QVERIFY(per_hour != nullptr);
    QVERIFY(per_day != nullptr);
    QVERIFY(admission_dgb != nullptr);
    QVERIFY(operational_dgb != nullptr);
    QVERIFY(admission_carriers != nullptr);
    QVERIFY(operational_carriers != nullptr);
    QVERIFY(status != nullptr);
    QVERIFY(target_save_status != nullptr);
    QVERIFY(save != nullptr);
    QVERIFY(restore != nullptr);
    QVERIFY(advanced != nullptr);
    QVERIFY(primary_save != nullptr);

    auto* settings = tab.findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* automation = tab.findChild<QWidget*>("paymasterAutomationPage");
    QVERIFY(settings && automation);
    paymaster_tabs->setCurrentWidget(settings);
    settings->setCurrentWidget(automation);
    SelectPaymasterPage(paymaster_tabs, liquidity_page);
    QVERIFY(primary_save->isVisibleTo(liquidity_page));
    QCOMPARE(primary_save->text(), QStringLiteral("Save liquidity settings"));
    SelectPaymasterPage(paymaster_tabs, liquidity_page);
    advanced->setChecked(true);
    QVERIFY(save->isHidden()); // Only the combined targets/costs form remains visible.
    QVERIFY(target_save_status->text().contains(
        QStringLiteral("Not saved yet")));

    QVERIFY(automatic->isChecked());
    QVERIFY(!approved->isChecked());
    QCOMPARE(admission_dgb->value(), 3);
    QCOMPARE(operational_dgb->value(), 1);
    QCOMPARE(admission_carriers->value(), 3);
    QCOMPARE(operational_carriers->value(), 1);
    const qint64 transaction_limit = qRound64(per_transaction->text().toDouble() * 100000000);
    const qint64 hourly_limit = qRound64(per_hour->text().toDouble() * 100000000);
    const qint64 daily_limit = qRound64(per_day->text().toDouble() * 100000000);
    QVERIFY(transaction_limit > 0);
    QVERIFY(hourly_limit >= transaction_limit);
    QVERIFY(daily_limit >= hourly_limit);

    approved->setChecked(true);
    automatic->setChecked(false);
    admission_dgb->setValue(8);
    per_transaction->setText(QStringLiteral("42"));
    QVERIFY(status->text().contains(QStringLiteral("Unsaved")));
    QVERIFY(target_save_status->text().contains(QStringLiteral("Not saved")));
    restore->click();
    QVERIFY(automatic->isChecked());
    QVERIFY(!approved->isChecked());
    QCOMPARE(admission_dgb->value(), 3);
    QCOMPARE(per_transaction->text(), QStringLiteral("0.50000000"));
    QVERIFY(status->text().contains(QStringLiteral("Paid refill is disabled")));
    QVERIFY(save->toolTip().contains(QStringLiteral("does not start a stopped provider")));
    QVERIFY(primary_save->toolTip().contains(
        QStringLiteral("may immediately refill")));

    // The one-time setup draft must use the same proposal after a wallet
    // change, without carrying the previous wallet's draft or fee approval.
    auto* preparation_fee = tab.findChild<QLineEdit*>("paymasterPoolPreparationFee");
    QVERIFY(preparation_fee);
    QCOMPARE(preparation_fee->text(), QStringLiteral("0.50000000"));
    preparation_fee->setText(QStringLiteral("0.12500000"));
    tab.setWalletModel(nullptr);
    QCOMPARE(preparation_fee->text(), QStringLiteral("0.50000000"));
    QVERIFY(!approved->isChecked());
}

void PaymasterWidgetTests::paymasterLiquidityPolicySavePersistsVisibleValues()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());
    QStringList commands;
    std::vector<UniValue> parameters;
    bool malformed_ack{false};

    tab.setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            commands.push_back(QString::fromStdString(command));
            parameters.push_back(params);
            if (command == "setpaymasterliquiditypolicy") {
                if (malformed_ack) return UniValue{UniValue::VOBJ};
                UniValue result = params[0];
                result.pushKV("updated_at", 1234);
                return result;
            }
            if (command == "getpaymasterinfo") {
                throw std::runtime_error("injected follow-up refresh unavailable");
            }
            return UniValue{UniValue::VOBJ};
        });

    QStackedWidget* operator_tabs = tab.findChild<QStackedWidget*>(
        QStringLiteral("paymasterOperatorPages"));
    QVERIFY(operator_tabs != nullptr);
    for (int index = 0; index < operator_tabs->count(); ++index) {
        operator_tabs->widget(index)->setEnabled(true);
        operator_tabs->widget(index)->setProperty("paymasterPageAvailable", true);
    }

    QCheckBox* automatic = tab.findChild<QCheckBox*>(
        QStringLiteral("paymasterAutomaticReplenishment"));
    QCheckBox* approved = tab.findChild<QCheckBox*>(
        QStringLiteral("paymasterPaidMaintenanceApproved"));
    QSpinBox* admission_dgb = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterAdmissionDgbSlots"));
    QSpinBox* operational_dgb = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterOperationalDgbSlots"));
    QSpinBox* admission_carriers = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterAdmissionCarrierSlots"));
    QSpinBox* operational_carriers = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterOperationalCarrierSlots"));
    QLineEdit* per_transaction = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterMaintenanceFeePerTransaction"));
    QLineEdit* per_hour = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterMaintenanceFeePerHour"));
    QLineEdit* per_day = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterMaintenanceFeePerDay"));
    QPushButton* save = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterSaveLiquidityPolicy"));
    QPushButton* primary_save = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterSaveLiquidityPolicyPrimary"));
    QLabel* status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityPolicyStatus"));
    QLabel* target_save_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityTargetSaveStatus"));
    QVERIFY(automatic != nullptr);
    QVERIFY(approved != nullptr);
    QVERIFY(admission_dgb != nullptr);
    QVERIFY(operational_dgb != nullptr);
    QVERIFY(admission_carriers != nullptr);
    QVERIFY(operational_carriers != nullptr);
    QVERIFY(per_transaction != nullptr);
    QVERIFY(per_hour != nullptr);
    QVERIFY(per_day != nullptr);
    QVERIFY(save != nullptr);
    QVERIFY(primary_save != nullptr);
    QVERIFY(status != nullptr);
    QVERIFY(target_save_status != nullptr);

    automatic->setChecked(true);
    // Keeping paid maintenance disabled avoids a modal approval dialog while
    // still verifying that all displayed targets and finite limits are sent.
    approved->setChecked(false);
    admission_dgb->setValue(5);
    operational_dgb->setValue(2);
    admission_carriers->setValue(4);
    operational_carriers->setValue(2);
    per_transaction->setText(QStringLiteral("0.12000000"));
    per_hour->setText(QStringLiteral("0.60000000"));
    per_day->setText(QStringLiteral("2.40000000"));
    primary_save->click();

    QCOMPARE(commands.value(0),
             QStringLiteral("setpaymasterliquiditypolicy"));
    QVERIFY(parameters.at(0).isArray());
    const UniValue& policy = parameters.at(0)[0];
    QCOMPARE(policy.find_value("automatic_replenishment").get_bool(), true);
    QCOMPARE(policy.find_value("paid_maintenance_approved").get_bool(), false);
    QCOMPARE(policy.find_value("target_admission_dgb").getInt<int>(), 5);
    QCOMPARE(policy.find_value("target_operational_dgb").getInt<int>(), 2);
    QCOMPARE(policy.find_value("target_admission_carriers").getInt<int>(), 4);
    QCOMPARE(policy.find_value("target_operational_carriers").getInt<int>(), 2);
    QCOMPARE(policy.find_value(
                 "maximum_maintenance_fee_per_transaction_satoshis")
                 .getInt<qint64>(),
             12000000);
    QCOMPARE(policy.find_value("maximum_maintenance_fee_per_hour_satoshis")
                 .getInt<qint64>(),
             60000000);
    QCOMPARE(policy.find_value("maximum_maintenance_fee_per_day_satoshis")
                 .getInt<qint64>(),
             240000000);
    QVERIFY(status->text().contains(QStringLiteral("saved successfully")));
    QVERIFY(target_save_status->text().contains(QStringLiteral("Saved")));
    QVERIFY(commands.contains(QStringLiteral("getpaymasteroperatorinfo")));

    // A transport-level success is not a persistence acknowledgement. Keep
    // the edit dirty when Core does not echo the complete canonical policy.
    malformed_ack = true;
    admission_dgb->setValue(6);
    auto* capital_page = tab.findChild<QWidget*>("paymasterLiquidityPage");
    capital_page->setEnabled(true);
    capital_page->setProperty("paymasterPageAvailable", true);
    primary_save->click();
    QVERIFY(status->text().contains(
        QStringLiteral("did not confirm"), Qt::CaseInsensitive));
    QVERIFY(target_save_status->text().contains(QStringLiteral("Not saved")));
}

void PaymasterWidgetTests::paymasterLiquidityMaintenanceStatesAreReadable()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());

    // Maintenance now lives on Operating capital. This isolated presentation
    // fixture opens that page without invoking the unrelated setup wizard.
    auto* operator_tabs = tab.findChild<QStackedWidget*>(QStringLiteral("paymasterOperatorPages"));
    auto* capital_page = tab.findChild<QWidget*>(QStringLiteral("paymasterLiquidityPage"));
    QVERIFY(operator_tabs && capital_page);
    tab.findChild<QStackedWidget*>("paymasterSettingsPages")->setEnabled(true);

    capital_page->setEnabled(true);

    QLabel* state = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityMaintenanceState"));
    QLabel* next_step = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityMaintenanceNextStep"));
    QLabel* cost = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityMaintenanceCost"));
    QLabel* slot_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquiditySlotStatus"));
    QLabel* budget = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityBudgetStatus"));
    QPushButton* approve = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterApproveLiquidityMaintenance"));
    QGroupBox* maintenance_card = tab.findChild<QGroupBox*>(
        QStringLiteral("paymasterLiquidityMaintenanceCard"));
    QSpinBox* admission_carriers = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterAdmissionCarrierSlots"));
    QSpinBox* operational_carriers = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterOperationalCarrierSlots"));
    QLineEdit* maintenance_fee_per_transaction = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterMaintenanceFeePerTransaction"));
    QCheckBox* paid_maintenance = tab.findChild<QCheckBox*>(
        QStringLiteral("paymasterPaidMaintenanceApproved"));
    QPushButton* maintenance_limits = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterMaintenanceLimitsToggle"));
    QPushButton* save_policy = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterSaveLiquidityPolicy"));
    QVERIFY(state != nullptr);
    QVERIFY(next_step != nullptr);
    QVERIFY(cost != nullptr);
    QVERIFY(slot_status != nullptr);
    QVERIFY(budget != nullptr);
    QVERIFY(approve != nullptr);
    QVERIFY(maintenance_card != nullptr);
    QVERIFY(admission_carriers != nullptr);
    QVERIFY(operational_carriers != nullptr);
    QVERIFY(maintenance_fee_per_transaction != nullptr);
    QVERIFY(paid_maintenance != nullptr);
    QVERIFY(maintenance_limits != nullptr);
    QVERIFY(save_policy != nullptr);

    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "waiting_for_target_configuration", true, true, 0, 0,
        /*targets_satisfy_provider_policy=*/false));
    QVERIFY(state->text().contains(
        QStringLiteral("cannot make this offer ready")));
    QVERIFY(next_step->text().contains(
        QStringLiteral("one operational DigiDollar carrier")));
    QVERIFY(cost->text().contains(
        QStringLiteral("saved operational carrier target is zero")));
    QVERIFY(approve->text().contains(
        QStringLiteral("required liquidity targets")));
    QVERIFY(!approve->isHidden());
    QCOMPARE(maintenance_card->property("statusKind").toString(),
             QStringLiteral("action"));

    // Repairing an old zero-carrier policy is one visible, reviewable save
    // step: load the minimum targets, expose the finite fee limits and wait
    // for the operator to use the explicit save/approval action.
    int refill_changes{0};
    tab.setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue&) {
            if (command == "setpaymasterliquiditypolicy" || command == "preparepaymasterpool") ++refill_changes;
            return UniValue{UniValue::VOBJ};
        });
    admission_carriers->setValue(0);
    operational_carriers->setValue(0);
    paid_maintenance->setChecked(false);
    approve->click();
    auto* settings = tab.findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* automation = tab.findChild<QWidget*>("paymasterAutomationPage");
    QVERIFY(settings && automation);
    QCOMPARE(CurrentPaymasterPage(operator_tabs), capital_page);
    QVERIFY(tab.findChild<QLabel*>("paymasterLiquidityPolicyStatus")->text().contains(
        QStringLiteral("DigiDollar 3 / 1")));
    QCOMPARE(admission_carriers->value(), 3);
    QCOMPARE(operational_carriers->value(), 1);
    QVERIFY(paid_maintenance->isChecked());
    QVERIFY(maintenance_limits->isChecked());
    QCOMPARE(save_policy->text(),
             QStringLiteral("Save targets and approve refill…"));
    QVERIFY(save_policy->isEnabledTo(save_policy->parentWidget()));

    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "waiting_for_maintenance_approval", true, false, 1));
    QVERIFY(state->text().contains(
        QStringLiteral("targets are saved"), Qt::CaseInsensitive));
    QVERIFY(next_step->text().contains(
        QStringLiteral("No target update is needed")));
    QVERIFY(cost->text().contains(QStringLiteral("not approved")));
    QVERIFY(approve->text().contains(
        QStringLiteral("bounded refill costs")));
    QVERIFY(!approve->isHidden());
    QCOMPARE(maintenance_card->property("statusKind").toString(),
             QStringLiteral("action"));

    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "replenishing_liquidity", true, true, 1));
    QVERIFY(state->text().contains(
        QStringLiteral("waiting for provider start")));
    QVERIFY(next_step->text().contains(
        QStringLiteral("Start the provider")));
    QVERIFY(cost->text().contains(QStringLiteral("approved within finite limits")));
    QVERIFY(slot_status->text().contains(
        QStringLiteral("Operational DGB: 0 ready")));
    QVERIFY(budget->text().contains(QStringLiteral("reserved: 0.01000000 DGB")));
    QCOMPARE(maintenance_card->property("statusKind").toString(),
             QStringLiteral("waiting"));

    // A stale Regtest tip prevents creation of the maintenance transaction.
    // The UI must not claim that replenishment is already happening while the
    // backend still reports zero pending slots.
    UniValue node_wait{UniValue::VOBJ};
    node_wait.pushKV("wallet_eligible", true);
    node_wait.pushKV("enabled", true);
    node_wait.pushKV("ready", false);
    node_wait.pushKV("wallet_locked", false);
    UniValue node_wait_errors{UniValue::VARR};
    node_wait_errors.push_back("PAYMASTER_NODE_NOT_READY");
    node_wait.pushKV("readiness_errors", std::move(node_wait_errors));
    tab.setPaymasterReadinessStatusForTesting(node_wait);
    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "replenishing_liquidity", true, true, 1));
    QVERIFY(state->text().contains(
        QStringLiteral("waiting for a fresh Regtest block")));
    QVERIFY(next_step->text().contains(
        QStringLiteral("No refill transaction has been created yet")));
    QVERIFY(cost->text().contains(QStringLiteral("1 missing and 0 pending")));

    // The provider service may be running while Core safely rejects creation
    // of a refill whose estimated network fee exceeds the explicitly approved
    // per-transaction cap. This is an operator action, not an in-progress
    // transaction: zero pending slots must remain visible and the review
    // action must lead directly to the finite maintenance limits.
    UniValue fee_exceeded{UniValue::VOBJ};
    fee_exceeded.pushKV("wallet_eligible", true);
    fee_exceeded.pushKV("enabled", true);
    fee_exceeded.pushKV("ready", false);
    fee_exceeded.pushKV("running", true);
    fee_exceeded.pushKV("wallet_locked", false);
    fee_exceeded.pushKV("service_state", "replenishing_liquidity");
    fee_exceeded.pushKV("last_service_error",
                        "PAYMASTER_MAINTENANCE_FEE_EXCEEDED");
    UniValue fee_errors{UniValue::VARR};
    fee_errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    fee_exceeded.pushKV("readiness_errors", std::move(fee_errors));
    tab.setPaymasterReadinessStatusForTesting(fee_exceeded);
    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "replenishing_liquidity", true, true, 1));
    QVERIFY(state->text().contains(QStringLiteral("refill paused"),
                                   Qt::CaseInsensitive));
    QVERIFY(next_step->text().contains(QStringLiteral("0.10000000 DGB")));
    QVERIFY(next_step->text().contains(
        QStringLiteral("No transaction was created")));
    QVERIFY(cost->text().contains(QStringLiteral("1 missing and 0 pending")));
    QCOMPARE(approve->text(), QStringLiteral("Review refill cost limit…"));
    QVERIFY(!approve->isHidden());
    QCOMPARE(maintenance_card->property("statusKind").toString(),
             QStringLiteral("action"));
    const QString reviewed_fee = maintenance_fee_per_transaction->text();
    approve->click();
    QVERIFY(maintenance_limits->isChecked());
    // Opening review does not increase a limit, grant authority or prepare
    // funds. Editing the form still needs a separate save and confirmation.
    QCOMPARE(maintenance_fee_per_transaction->text(), reviewed_fee);
    QCOMPARE(refill_changes, 0);
    QVERIFY(tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityPolicyStatus"))->text().contains(
            QStringLiteral("no transaction has been created"),
            Qt::CaseInsensitive));

    for (const char* reason : {"PAYMASTER_POOL_WAITING_DGB", "PAYMASTER_POOL_WAITING_FUNDS"}) {
        fee_exceeded.pushKV("last_service_error", reason);
        tab.setPaymasterReadinessStatusForTesting(fee_exceeded);
        tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
            "replenishing_liquidity", true, true, 1));
        QVERIFY(state->text().contains("waiting for wallet funds"));
        QVERIFY(next_step->text().contains("Current refill funding amounts are unavailable"));
        QVERIFY(next_step->text().contains("outside the protected reserves"));
        QVERIFY(next_step->text().contains("no refill transaction has been created"));
        QCOMPARE(maintenance_card->property("statusKind").toString(), QStringLiteral("action"));
        QVERIFY(approve->isHidden()); // Already approved; adding funds needs no new fee approval.
        QCOMPARE(refill_changes, 0);

        auto liquidity = PaymasterLiquidityStatus("replenishing_liquidity", true, true, 1);
        UniValue funding{UniValue::VOBJ};
        funding.pushKV("required_dgb_satoshis", 60000000);
        funding.pushKV("available_dgb_satoshis", 30000000);
        funding.pushKV("shortfall_dgb_satoshis", 30000000);
        funding.pushKV("required_dd_cents", 300);
        funding.pushKV("available_dd_cents", 100);
        funding.pushKV("shortfall_dd_cents", 200);
        liquidity.pushKV("refill_funding", funding);
        tab.setPaymasterLiquidityStatusForTesting(liquidity);
        QVERIFY(next_step->text().contains("fewer complete reserve slots"));
        QVERIFY(next_step->text().contains("never funded with partial amounts"));
        QVERIFY(next_step->text().contains("unchanged target"));
        if (QString::fromLatin1(reason) == QLatin1String("PAYMASTER_POOL_WAITING_DGB")) {
            QVERIFY(next_step->text().contains("0.60000000 DGB"));
            QVERIFY(next_step->text().contains("0.30000000 DGB"));
            QVERIFY(next_step->text().contains("Network fees are additional"));
        } else {
            QVERIFY(next_step->text().contains("3.00 DD"));
            QVERIFY(next_step->text().contains("Missing capital: 2.00 DD"));
        }
        // An inconsistent snapshot must not keep the previous amounts visible.
        funding.pushKV("shortfall_dgb_satoshis", 0);
        funding.pushKV("shortfall_dd_cents", 0);
        liquidity.pushKV("refill_funding", funding);
        tab.setPaymasterLiquidityStatusForTesting(liquidity);
        QVERIFY(next_step->text().contains("Current refill funding amounts are unavailable"));
        QVERIFY(!next_step->text().contains("Missing capital"));
        QCOMPARE(refill_changes, 0);
    }

    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "waiting_for_liquidity_confirmation", true, true, 0, 1));
    QVERIFY(state->text().contains(QStringLiteral("waiting for confirmation")));
    QVERIFY(next_step->text().contains(QStringLiteral("1 pending slot")));
    QVERIFY(cost->text().contains(
        QStringLiteral("Fees of unconfirmed transactions: 0.01000000 DGB")));
    QVERIFY(cost->text().contains(
        QStringLiteral("Confirmed maintenance cost: 0.02000000 DGB")));

    UniValue refill_ready{UniValue::VOBJ};
    refill_ready.pushKV("wallet_eligible", true);
    refill_ready.pushKV("enabled", true);
    refill_ready.pushKV("ready", true);
    refill_ready.pushKV("running", true);
    refill_ready.pushKV("wallet_locked", false);
    refill_ready.pushKV("service_state", "active");
    refill_ready.pushKV("readiness_errors", UniValue{UniValue::VARR});
    tab.setPaymasterReadinessStatusForTesting(refill_ready);
    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "ready", true, true, 0));
    QVERIFY(state->text().contains(QStringLiteral("targets are satisfied")));
    QVERIFY(next_step->text().contains(QStringLiteral("reused automatically")));
    QVERIFY(cost->text().contains(
        QStringLiteral("0.02000000 DGB in the rolling hour")));
    QVERIFY(cost->text().contains(
        QStringLiteral("0.03000000 DGB in the rolling day")));
    QVERIFY(approve->isHidden());
    QCOMPARE(maintenance_card->property("statusKind").toString(),
             QStringLiteral("ready"));
}

void PaymasterWidgetTests::paymasterExternalReadinessIsSeparatedFromConfiguration()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    QStackedWidget* operator_tabs = tab.findChild<QStackedWidget*>(
        QStringLiteral("paymasterOperatorPages"));
    QVERIFY(operator_tabs != nullptr);
    for (int index = 0; index < operator_tabs->count(); ++index) {
        operator_tabs->widget(index)->setEnabled(true);
        operator_tabs->widget(index)->setProperty("paymasterPageAvailable", true);
    }

    QLabel* provider_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterProviderStatus"));
    QLabel* next_step = tab.findChild<QLabel*>(
        QStringLiteral("paymasterNextStep"));
    QLabel* operation = tab.findChild<QLabel*>(
        QStringLiteral("paymasterOverviewOperationStatus"));
    QLabel* liquidity = tab.findChild<QLabel*>(
        QStringLiteral("paymasterOverviewLiquidityStatus"));
    QPushButton* liquidity_action = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterOverviewLiquidityAction"));
    QPushButton* operation_action = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterOverviewOperationAction"));
    QLabel* blockchain = tab.findChild<QLabel*>(
        QStringLiteral("paymasterExternalBlockchainStatus"));
    QLabel* txindex = tab.findChild<QLabel*>(
        QStringLiteral("paymasterExternalTxIndexStatus"));
    QLabel* broadcast = tab.findChild<QLabel*>(
        QStringLiteral("paymasterExternalBroadcastStatus"));
    QLabel* activation = tab.findChild<QLabel*>(
        QStringLiteral("paymasterExternalActivationStatus"));
    QLabel* oracle = tab.findChild<QLabel*>(
        QStringLiteral("paymasterExternalOracleStatus"));
    QLabel* oracle_note = tab.findChild<QLabel*>(
        QStringLiteral("paymasterExternalOracleNote"));
    QGroupBox* prerequisites = tab.findChild<QGroupBox*>(
        QStringLiteral("paymasterOverviewNextStep"));
    QLabel* other_requirement = tab.findChild<QLabel*>(
        QStringLiteral("paymasterExternalOtherStatus"));
    QPushButton* wizard = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterSetupWizard"));
    QLabel* provider_id = tab.findChild<QLabel*>(
        QStringLiteral("paymasterOfferIdentityId"));
    QVERIFY(provider_status != nullptr);
    QVERIFY(next_step != nullptr);
    QVERIFY(operation != nullptr);
    QVERIFY(liquidity != nullptr);
    QVERIFY(liquidity_action != nullptr);
    QVERIFY(operation_action != nullptr);
    QVERIFY(blockchain != nullptr);
    QVERIFY(txindex != nullptr);
    QVERIFY(broadcast != nullptr);
    QVERIFY(activation != nullptr);
    QVERIFY(oracle != nullptr);
    QVERIFY(oracle_note != nullptr);
    QVERIFY(prerequisites != nullptr);
    QVERIFY(other_requirement != nullptr);
    QVERIFY(wizard != nullptr);
    QVERIFY(provider_id != nullptr);

    UniValue waiting{UniValue::VOBJ};
    waiting.pushKV("wallet_eligible", true);
    waiting.pushKV("enabled", true);
    waiting.pushKV("ready", false);
    waiting.pushKV("wallet_locked", false);
    const QString full_provider_id{
        QStringLiteral("371aaaaeea392e01f786ca55030708320e0f85cfed0de0ffcc820faa14d9af3d")};
    waiting.pushKV("provider_id", full_provider_id.toStdString());
    UniValue waiting_errors{UniValue::VARR};
    waiting_errors.push_back("PAYMASTER_NODE_NOT_READY");
    waiting.pushKV("readiness_errors", std::move(waiting_errors));
    waiting.pushKV("oracle_price_micro_usd", 0);
    tab.setPaymasterReadinessStatusForTesting(waiting);

    QVERIFY(provider_status->text().contains(
        QStringLiteral("Provider fully configured")));
    QVERIFY(!provider_status->text().contains(QStringLiteral("Setup incomplete")));
    QVERIFY(next_step->text().contains(
        QStringLiteral("Waiting for blockchain synchronization")));
    QVERIFY(operation->text().contains(QStringLiteral("Waiting")));
    QVERIFY(operation->text().contains(QStringLiteral("Regtest block")));
    QVERIFY(blockchain->text().contains(QStringLiteral("Waiting")));
    QVERIFY(txindex->text().contains(QStringLiteral("Ready")));
    QVERIFY(broadcast->text().contains(QStringLiteral("Waiting")));
    QVERIFY(activation->text().contains(QStringLiteral("Ready")));
    QVERIFY(oracle->text().contains(QStringLiteral("Not available yet")));
    QVERIFY(oracle_note->text().contains(
        QStringLiteral("Paymaster transfers do not require an Oracle price")));
    QVERIFY(!oracle_note->isHidden());
    QVERIFY(wizard->text().contains(QStringLiteral("Review setup")));
    QVERIFY(!operation_action->text().startsWith(QStringLiteral("Start")));
    QCOMPARE(provider_id->text(), full_provider_id);
    QVERIFY(provider_id->wordWrap());
    QVERIFY(provider_id->textInteractionFlags().testFlag(
        Qt::TextSelectableByMouse));
    QCOMPARE(prerequisites->property("statusKind").toString(),
             QStringLiteral("waiting"));
    QVERIFY(other_requirement->isHidden());

    // A transient inventory shortage and a stale Regtest tip must not be
    // presented as unsaved provider settings. The Liquidity card owns the
    // refill action, while Operations explains that a fresh block is needed.
    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "waiting_for_maintenance_approval", true, false, 1));
    UniValue stale_with_missing_slot{UniValue::VOBJ};
    stale_with_missing_slot.pushKV("wallet_eligible", true);
    stale_with_missing_slot.pushKV("enabled", true);
    stale_with_missing_slot.pushKV("ready", false);
    stale_with_missing_slot.pushKV("wallet_locked", false);
    UniValue stale_errors{UniValue::VARR};
    stale_errors.push_back("PAYMASTER_NODE_NOT_READY");
    stale_errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    stale_with_missing_slot.pushKV("readiness_errors", std::move(stale_errors));
    stale_with_missing_slot.pushKV("oracle_price_micro_usd", 6500);
    tab.setPaymasterReadinessStatusForTesting(stale_with_missing_slot);
    QVERIFY(provider_status->text().contains(
        QStringLiteral("fully configured")));
    QVERIFY(operation->text().contains(QStringLiteral("Regtest block")));
    QVERIFY(!operation->text().contains(
        QStringLiteral("complete the remaining setup")));
    QVERIFY(other_requirement->isHidden());

    UniValue ready{UniValue::VOBJ};
    ready.pushKV("wallet_eligible", true);
    ready.pushKV("enabled", true);
    ready.pushKV("ready", true);
    ready.pushKV("wallet_locked", false);
    ready.pushKV("readiness_errors", UniValue{UniValue::VARR});
    ready.pushKV("oracle_price_micro_usd", 0);
    tab.setPaymasterReadinessStatusForTesting(ready);
    QVERIFY(oracle->text().contains(QStringLiteral("Not available yet")));
    QCOMPARE(prerequisites->property("statusKind").toString(),
             QStringLiteral("ready"));

    // Once external readiness is green and bounded maintenance is approved,
    // a stopped provider must be presented with the actual next action. It is
    // not still being configured and it cannot prepare a refill while stopped.
    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "replenishing_liquidity", true, true, 1));
    UniValue stopped_with_missing_slot{UniValue::VOBJ};
    stopped_with_missing_slot.pushKV("wallet_eligible", true);
    stopped_with_missing_slot.pushKV("enabled", true);
    stopped_with_missing_slot.pushKV("ready", false);
    stopped_with_missing_slot.pushKV("running", false);
    stopped_with_missing_slot.pushKV("wallet_locked", false);
    stopped_with_missing_slot.pushKV("service_state", "stopped");
    UniValue stopped_errors{UniValue::VARR};
    stopped_errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    stopped_with_missing_slot.pushKV("readiness_errors",
                                     std::move(stopped_errors));
    stopped_with_missing_slot.pushKV("oracle_price_micro_usd", 6500);
    tab.setPaymasterReadinessStatusForTesting(stopped_with_missing_slot);
    QVERIFY(next_step->text().contains(
        QStringLiteral("All local prerequisites are ready")));
    QCOMPARE(prerequisites->property("statusKind").toString(),
             QStringLiteral("ready"));
    QVERIFY(operation->text().contains(
        QStringLiteral("start the provider to restore missing liquidity")));
    QCOMPARE(operation_action->text(),
             QStringLiteral("Review liquidity"));

    // The capital action opens the guarded refill/start confirmation. The
    // technical operation card only navigates to liquidity diagnostics. Qt 5.15
    // minimal/offscreen can crash in QMessageBox::showEvent, so headless runs
    // retain the state/action assertions above without opening a dialog.
    const bool native_dialogs_available =
        QApplication::platformName() != QLatin1String("minimal") &&
        QApplication::platformName() != QLatin1String("offscreen");
    if (native_dialogs_available) {
        const auto verify_start_action = [&](QPushButton* action) {
            bool confirmation_seen{false};
            QTimer::singleShot(0, [&] {
                for (QWidget* widget : QApplication::topLevelWidgets()) {
                    auto* confirmation = qobject_cast<QMessageBox*>(widget);
                    if (!confirmation ||
                        confirmation->windowTitle() !=
                            QLatin1String("Start provider")) {
                        continue;
                    }
                    confirmation_seen = true;
                    confirmation->button(QMessageBox::Cancel)->click();
                    break;
                }
            });
            const int overview_index = operator_tabs->currentIndex();
            action->click();
            QVERIFY(confirmation_seen);
            QCOMPARE(operator_tabs->currentIndex(), overview_index);
        };
        verify_start_action(liquidity_action);
        operation_action->click();
        QCOMPARE(CurrentPaymasterPage(operator_tabs)->objectName(), QStringLiteral("paymasterLiquidityPage"));
        operator_tabs->setCurrentIndex(0);
    }

    // A running provider can still pause before creating a maintenance
    // transaction when its estimated fee exceeds the operator-approved cap.
    // Operation must stop claiming that a refill is being prepared and route
    // both cards to the cost-limit review instead.
    UniValue fee_limited{UniValue::VOBJ};
    fee_limited.pushKV("wallet_eligible", true);
    fee_limited.pushKV("enabled", true);
    fee_limited.pushKV("ready", false);
    fee_limited.pushKV("running", true);
    fee_limited.pushKV("wallet_locked", false);
    fee_limited.pushKV("service_state", "replenishing_liquidity");
    fee_limited.pushKV("last_service_error",
                       "PAYMASTER_MAINTENANCE_FEE_EXCEEDED");
    UniValue fee_limited_errors{UniValue::VARR};
    fee_limited_errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    fee_limited.pushKV("readiness_errors",
                       std::move(fee_limited_errors));
    tab.setPaymasterReadinessStatusForTesting(fee_limited);
    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "replenishing_liquidity", true, true, 1));
    QVERIFY(liquidity->text().contains(
        QStringLiteral("cost exceeds the approved limit")));
    QVERIFY(operation->text().contains(
        QStringLiteral("exceeds the approved cost limit")));
    QCOMPARE(liquidity_action->text(),
             QStringLiteral("Review refill cost limit"));
    QCOMPARE(operation_action->text(),
             QStringLiteral("Review refill cost limit"));

    UniValue activation_wait{UniValue::VOBJ};
    activation_wait.pushKV("wallet_eligible", true);
    activation_wait.pushKV("enabled", true);
    activation_wait.pushKV("ready", false);
    activation_wait.pushKV("wallet_locked", false);
    UniValue activation_errors{UniValue::VARR};
    activation_errors.push_back("PAYMASTER_NODE_NOT_READY");
    activation_wait.pushKV("readiness_errors", std::move(activation_errors));
    activation_wait.pushKV("oracle_price_micro_usd", 6500);
    tab.setPaymasterReadinessStatusForTesting(activation_wait);
    QVERIFY(!operation_action->text().startsWith(QStringLiteral("Start")));
    QVERIFY(oracle->text().contains(QStringLiteral("0.006500")));

    UniValue missing_policy{UniValue::VOBJ};
    missing_policy.pushKV("wallet_eligible", true);
    missing_policy.pushKV("enabled", true);
    missing_policy.pushKV("ready", false);
    missing_policy.pushKV("wallet_locked", false);
    UniValue setup_errors{UniValue::VARR};
    setup_errors.push_back("PAYMASTER_POLICY_NOT_FOUND");
    missing_policy.pushKV("readiness_errors", std::move(setup_errors));
    missing_policy.pushKV("oracle_price_micro_usd", 6500);
    tab.setPaymasterReadinessStatusForTesting(missing_policy);
    QVERIFY(provider_status->text().contains(QStringLiteral("Setup incomplete")));
    QVERIFY(operation->text().contains(QStringLiteral("Action required")));
    // A provider-configuration error belongs to the task cards, not to the
    // independent node-prerequisites card. The latter may truthfully be ready
    // while Offer or Liquidity still needs operator action.
    QCOMPARE(prerequisites->property("statusKind").toString(),
             QStringLiteral("ready"));
    QVERIFY(other_requirement->isHidden());

    UniValue incomplete_targets{UniValue::VOBJ};
    incomplete_targets.pushKV("wallet_eligible", true);
    incomplete_targets.pushKV("enabled", true);
    incomplete_targets.pushKV("ready", false);
    incomplete_targets.pushKV("wallet_locked", false);
    UniValue target_errors{UniValue::VARR};
    target_errors.push_back("PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE");
    target_errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    incomplete_targets.pushKV("readiness_errors", std::move(target_errors));
    incomplete_targets.pushKV("oracle_price_micro_usd", 6500);
    tab.setPaymasterReadinessStatusForTesting(incomplete_targets);
    QVERIFY(provider_status->text().contains(
        QStringLiteral("liquidity change")));
    QVERIFY2(next_step->text().contains(
        QStringLiteral("saved DD reserve capacity is too low")), qPrintable(next_step->text()));
    QVERIFY(next_step->text().contains(QStringLiteral("only with your approval")));
    QVERIFY(operation->text().contains(
        QStringLiteral("payment-carrier target")));
    QVERIFY(!operation_action->text().startsWith(QStringLiteral("Start")));
    QCOMPARE(prerequisites->property("statusKind").toString(),
             QStringLiteral("ready"));
    QVERIFY(other_requirement->isHidden());

    UniValue unknown_failure{UniValue::VOBJ};
    unknown_failure.pushKV("wallet_eligible", true);
    unknown_failure.pushKV("enabled", true);
    unknown_failure.pushKV("ready", false);
    unknown_failure.pushKV("wallet_locked", false);
    UniValue unknown_errors{UniValue::VARR};
    unknown_errors.push_back("PAYMASTER_TEST_UNKNOWN_REQUIREMENT");
    unknown_failure.pushKV("readiness_errors", std::move(unknown_errors));
    unknown_failure.pushKV("oracle_price_micro_usd", 6500);
    tab.setPaymasterReadinessStatusForTesting(unknown_failure);
    QCOMPARE(prerequisites->property("statusKind").toString(),
             QStringLiteral("error"));
    QCOMPARE(other_requirement->property("statusKind").toString(),
             QStringLiteral("error"));
    QVERIFY(other_requirement->text().startsWith(QStringLiteral("!")));

    UniValue restored_provider{unknown_failure};
    UniValue restore_errors{UniValue::VARR};
    restore_errors.push_back("PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED");
    restore_errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    restored_provider.pushKV("readiness_errors", std::move(restore_errors));
    auto* restore_summary = tab.findChild<QLabel*>("paymasterReadinessSummary");
    QVERIFY(restore_summary != nullptr);
    const auto check_recovery_route = [&](const QString& expected) {
        // If the routing regresses, close the unexpected wizard instead of
        // leaving this test waiting for human input.
        bool unexpected_wizard{false};
        QTimer close_unexpected;
        close_unexpected.setSingleShot(true);
        QObject::connect(&close_unexpected, &QTimer::timeout, [&] {
            if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                unexpected_wizard = true;
                dialog->reject();
            }
        });
        close_unexpected.start(0);
        wizard->setEnabled(true);
        wizard->click();
        QVERIFY(!unexpected_wizard);
        QVERIFY(provider_status->text().contains(expected));
        auto* recovery_status = tab.findChild<QLabel*>("paymasterAdoptBackupStatus");
        QVERIFY(recovery_status != nullptr);
        QVERIFY(!recovery_status->isHidden());
        QVERIFY(recovery_status->text().contains(expected));
    };
    for (const auto& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
        QFile css(":/css/" + theme);
        QVERIFY(css.open(QIODevice::ReadOnly));
        tab.setStyleSheet(QString::fromUtf8(css.readAll()));
        tab.setPaymasterReadinessStatusForTesting(restored_provider);
        QVERIFY(next_step->text().contains(QStringLiteral("Restored provider wallet is protected")));
        QVERIFY(restore_summary->text().contains(QStringLiteral("restored from a backup")));
        QVERIFY(restore_summary->text().contains(QStringLiteral("New payments and reserve spending are blocked")));
        QVERIFY(restore_summary->text().contains(QStringLiteral("A rescan or a higher fee limit cannot resolve this")));
        QVERIFY(restore_summary->text().contains(QStringLiteral("review adoption")));
        auto* adopt = tab.findChild<QPushButton*>("paymasterAdoptBackup");
        QVERIFY(adopt != nullptr);
        QVERIFY(!adopt->isHidden());
        QVERIFY(!next_step->text().contains(QStringLiteral("PAYMASTER_")));
        QVERIFY(!restore_summary->text().contains(QStringLiteral("PAYMASTER_")));
        check_recovery_route(QStringLiteral("New setup cannot remove the restoration protection"));
        for (const auto& gate : {"PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED",
                                 "PAYMASTER_PROVIDER_CHECKPOINT_INCOMPLETE_OPERATION",
                                 "PAYMASTER_PROVIDER_CHECKPOINT_RETIRED",
                                 "PAYMASTER_PROVIDER_CHECKPOINT_WRITE"}) {
            UniValue checkpoint_provider{unknown_failure};
            UniValue checkpoint_errors{UniValue::VARR};
            checkpoint_errors.push_back(gate);
            checkpoint_provider.pushKV("readiness_errors", std::move(checkpoint_errors));
            tab.setPaymasterReadinessStatusForTesting(checkpoint_provider);
            QVERIFY(adopt->isHidden());
            QVERIFY(next_step->text().contains(QStringLiteral("Provider wallet safety check needs review")));
            QVERIFY(restore_summary->text().contains(QStringLiteral("New payments and reserve spending are blocked")));
            QVERIFY(!next_step->text().contains(QStringLiteral("PAYMASTER_")));
            QVERIFY(!restore_summary->text().contains(QStringLiteral("PAYMASTER_")));
            check_recovery_route(QStringLiteral("Do not delete or replace checkpoint files"));
        }
    }
    // The review cannot execute until the operator confirms independent state.
    std::vector<UniValue> adoption_calls;
    bool execution_confirmed{false};
    tab.setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command != "adoptpaymasterbackup") return UniValue{UniValue::VOBJ};
        adoption_calls.push_back(params);
        const bool execute = params.size() > 0 && params[0].find_value("execute").isTrue();
        if (execute) execution_confirmed = params[0].find_value("independent_checkpoint").isTrue();
        UniValue review{UniValue::VOBJ};
        review.pushKV("executed", execute);
        review.pushKV("provider_stopped", true);
        review.pushKV("provider_id", std::string(64, 'a'));
        review.pushKV("plan_id", std::string(64, 'b'));
        review.pushKV("pool_entries", 4);
        review.pushKV("dgb_satoshis", 50000000);
        review.pushKV("dd_cents", 400);
        review.pushKV("network_fee_satoshis", 0);
        return review;
    });
    restored_provider.pushKV("enabled", false);
    restored_provider.pushKV("running", false);
    for (const bool approve : {false, true}) {
        tab.setPaymasterReadinessStatusForTesting(restored_provider);
        auto* adopt = tab.findChild<QPushButton*>("paymasterAdoptBackup");
        QVERIFY(adopt != nullptr);
        bool dialog_seen{false};
        QTimer::singleShot(0, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog || dialog->objectName() != QLatin1String("paymasterAdoptBackupDialog")) return;
            dialog_seen = true;
            auto* independent = dialog->findChild<QCheckBox*>("paymasterAdoptIndependentCheckpoint");
            auto* buttons = dialog->findChild<QDialogButtonBox*>();
            QVERIFY(independent != nullptr);
            QVERIFY(buttons != nullptr);
            QVERIFY(!independent->isChecked());
            QVERIFY(!buttons->button(QDialogButtonBox::Ok)->isEnabled());
            if (approve) {
                independent->setChecked(true);
                QVERIFY(buttons->button(QDialogButtonBox::Ok)->isEnabled());
            }
            buttons->button(approve ? QDialogButtonBox::Ok : QDialogButtonBox::Cancel)->click();
        });
        adopt->click();
        QVERIFY(dialog_seen);
        QCOMPARE(adoption_calls.size(), approve ? size_t{3} : size_t{1});
    }
    QVERIFY(execution_confirmed);

}

void PaymasterWidgetTests::paymasterPendingStartUsesLiveStatusInsteadOfStaleModal()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());
    QLabel* provider_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterProviderStatus"));
    QVERIFY(provider_status != nullptr);

    UniValue pending{UniValue::VOBJ};
    pending.pushKV("running", true);
    pending.pushKV("ready", false);
    pending.pushKV("operation_mode", "automatic");
    pending.pushKV("service_state", "replenishing_liquidity");

    const auto message_box_count = [] {
        const QWidgetList widgets = QApplication::topLevelWidgets();
        return std::count_if(
            widgets.cbegin(), widgets.cend(),
            [](QWidget* widget) { return qobject_cast<QMessageBox*>(widget); });
    };
    const int message_boxes_before = message_box_count();
    tab.setPaymasterStartResultForTesting(pending);
    const int message_boxes_after = message_box_count();

    QCOMPARE(message_boxes_after, message_boxes_before);
    QVERIFY(provider_status->text().contains(
        QStringLiteral("Provider start accepted")));
    QVERIFY(provider_status->text().contains(
        QStringLiteral("restoring the saved liquidity targets")));

    tab.setPaymasterRpcExecutorForTesting(
        [](const std::string&, const UniValue&) {
            return UniValue{UniValue::VOBJ};
        });
    UniValue malformed{UniValue::VOBJ};
    malformed.pushKV("running", true);
    malformed.pushKV("ready", true);
    malformed.pushKV("service_state", "active");
    tab.setPaymasterStartResultForTesting(malformed);
    QVERIFY(provider_status->text().contains(
        QStringLiteral("did not confirm"), Qt::CaseInsensitive));
}

void PaymasterWidgetTests::paymasterCarrierWithdrawalActionsFailClosed()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    QStackedWidget* paymaster_tabs = tab.findChild<QStackedWidget*>(
        QStringLiteral("paymasterOperatorPages"));
    QWidget* liquidity_page = tab.findChild<QWidget*>(
        QStringLiteral("paymasterLiquidityPage"));
    QVERIFY(paymaster_tabs != nullptr);
    QVERIFY(liquidity_page != nullptr);
    tab.findChild<QStackedWidget*>("paymasterSettingsPages")->setEnabled(true);

    QVERIFY(tab.findChild<QStackedWidget*>("paymasterSettingsPages")->indexOf(liquidity_page) >= 0);
    liquidity_page->setEnabled(true);
    QVERIFY(liquidity_page->isEnabled());

    QLabel* value = tab.findChild<QLabel*>(
        QStringLiteral("paymasterCarrierValueStatus"));
    QLabel* recycling = tab.findChild<QLabel*>(
        QStringLiteral("paymasterLiquidityRecyclingStatus"));
    QComboBox* selection = tab.findChild<QComboBox*>(
        QStringLiteral("paymasterReleaseCarrierSelection"));
    QPushButton* preview_excess = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterPreviewCarrierExcess"));
    QPushButton* execute_excess = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterExecuteCarrierExcess"));
    QPushButton* preview_release = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterPreviewCarrierRelease"));
    QPushButton* execute_release = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterExecuteCarrierRelease"));
    QVERIFY(value != nullptr);
    QVERIFY(recycling != nullptr);
    QVERIFY(selection != nullptr);
    QVERIFY(preview_excess != nullptr);
    QVERIFY(execute_excess != nullptr);
    QVERIFY(preview_release != nullptr);
    QVERIFY(execute_release != nullptr);

    QVERIFY(!preview_excess->isEnabled());
    QVERIFY(!preview_release->isEnabled());
    QVERIFY(!execute_excess->isEnabled());
    QVERIFY(!execute_release->isEnabled());

    tab.setPaymasterLiquidityStatusForTesting(PaymasterLiquidityStatus(
        "waiting_for_liquidity_confirmation", true, true, 0, 1));
    QVERIFY(value->text().contains(QStringLiteral("1.00 DD")));
    QVERIFY(value->text().contains(QStringLiteral("0.06 DD")));
    QVERIFY(!preview_excess->isEnabled());
    QVERIFY(preview_excess->toolTip().contains(QStringLiteral("Minimum payout: 1.00 DD")));
    QVERIFY(!execute_excess->isEnabled());

    tab.setPaymasterLiquidityPoolForTesting(PaymasterLiquidityPoolStatus());
    QCOMPARE(selection->count(), 1);
    QVERIFY(selection->currentText().contains(QStringLiteral("1.06 DD")));
    QVERIFY(recycling->text().contains(QStringLiteral("Carrier is being reused: 1.03 DD")));
    QVERIFY(recycling->text().contains(QStringLiteral("DGB successor slot is being reused: 0.10000000 DGB")));
    QVERIFY(preview_release->isEnabled());
    QVERIFY(!execute_release->isEnabled());

    UniValue malformed_entry{UniValue::VOBJ};
    malformed_entry.pushKV("state", "available");
    malformed_entry.pushKV("purpose", "operational");
    malformed_entry.pushKV("asset", "dd_carrier");
    malformed_entry.pushKV("dd_cents", 106);
    UniValue malformed_entries{UniValue::VARR};
    malformed_entries.push_back(std::move(malformed_entry));
    UniValue malformed_pool{UniValue::VOBJ};
    malformed_pool.pushKV("pool", std::move(malformed_entries));
    tab.setPaymasterLiquidityPoolForTesting(malformed_pool);
    QCOMPARE(selection->count(), 0);
    QVERIFY(!preview_release->isEnabled());
    QVERIFY(recycling->text().contains(
        QStringLiteral("incomplete"), Qt::CaseInsensitive));

    UniValue empty_pool{UniValue::VOBJ};
    empty_pool.pushKV("pool", UniValue{UniValue::VARR});
    tab.setPaymasterLiquidityPoolForTesting(empty_pool);
    QCOMPARE(selection->count(), 0);
    QVERIFY(!preview_release->isEnabled());
    QVERIFY(!execute_release->isEnabled());
}

void PaymasterWidgetTests::paymasterCarrierWithdrawalPreviewsArePlanBound()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto* capital = panel->findChild<QWidget*>("paymasterLiquidityPage");
    QVERIFY(capital);
    for (const auto* name : {"paymasterWithdrawTask", "paymasterRestoreTask"}) {
        auto* action = panel->findChild<QPushButton*>(name);
        QVERIFY(action && action->isVisibleTo(capital));
    }
    auto* advanced = panel->findChild<QPushButton*>("paymasterAdvancedLiquidityToggle");
    auto* release = panel->findChild<QPushButton*>("paymasterReleaseTask");
    QVERIFY(advanced && release && !release->isVisibleTo(capital));
    advanced->setChecked(true);
    QVERIFY(release->isVisibleTo(capital));
    // Legacy execution surfaces must never offer another financial path.
    for (const auto* name : {"paymasterExecuteCarrierExcess", "paymasterExecuteCarrierRelease"}) {
        auto* action = panel->findChild<QPushButton*>(name);
        QVERIFY(action && !action->isVisibleTo(capital));
    }
    // Exact-plan, cancel, lost-reply and changed-selection contracts are
    // exercised for the shared flow by paymasterGuidedCapitalTasks.
}

void PaymasterWidgetTests::paymasterSafetyControlsDefaultFailClosed()
{
    std::unique_ptr<const PlatformStyle> platform_style(PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());

    QWidget* safety_page = tab.findChild<QWidget*>(QStringLiteral("paymasterSafetyPolicyPage"));
    QLabel* warning = tab.findChild<QLabel*>(QStringLiteral("paymasterSafetyPolicyWarning"));
    QLabel* provider_status = tab.findChild<QLabel*>(QStringLiteral("paymasterProviderSafetyStatus"));
    QLabel* client_status = tab.findChild<QLabel*>(QStringLiteral("paymasterClientSafetyStatus"));
    QPushButton* provider_action = tab.findChild<QPushButton*>(QStringLiteral("paymasterOperatorNextAction"));
    QPushButton* save_provider = tab.findChild<QPushButton*>(QStringLiteral("savePaymasterProviderSafetyPolicy"));
    QPushButton* save_client = tab.findChild<QPushButton*>(QStringLiteral("savePaymasterClientSafetyPolicy"));
    QLineEdit* public_hour = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterSafetyPublicSponsoredMaxNetworkFeePerHour"));
    QLineEdit* public_day = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterSafetyPublicSponsoredMaxNetworkFeePerDay"));
    QSpinBox* quote_total = tab.findChild<QSpinBox*>(QStringLiteral("paymasterSafetyMaxActiveQuotesTotal"));
    QSpinBox* client_transfer = tab.findChild<QSpinBox*>(QStringLiteral("paymasterClientSafetyMaxFeePerTransaction"));
    QSpinBox* client_day = tab.findChild<QSpinBox*>(QStringLiteral("paymasterClientSafetyMaxFeePerDay"));

    QVERIFY(safety_page != nullptr);
    QVERIFY(warning != nullptr);
    QVERIFY(provider_status != nullptr);
    QVERIFY(client_status != nullptr);
    QVERIFY(provider_action != nullptr);
    QVERIFY(save_provider != nullptr);
    QVERIFY(save_client != nullptr);
    QVERIFY(public_hour != nullptr);
    QVERIFY(public_day != nullptr);
    QVERIFY(quote_total != nullptr);
    QVERIFY(client_transfer != nullptr);
    QVERIFY(client_day != nullptr);
    QVERIFY(warning->text().contains(QStringLiteral("customer payments only")));
    QVERIFY(warning->text().contains(QStringLiteral("Reserve capital and refill fees are separate")));
    QVERIFY(provider_status->text().contains(QStringLiteral("not configured")));
    QVERIFY(client_status->text().contains(QStringLiteral("not configured")));
    QCOMPARE(public_hour->text(), QStringLiteral("0.00000000"));
    QCOMPARE(public_day->text(), QStringLiteral("0.00000000"));
    QCOMPARE(provider_action->text(), QStringLiteral("Refresh status")); // No start without a current operator snapshot.
    QVERIFY(quote_total->value() > 0);
    QVERIFY(client_day->value() >= client_transfer->value());

    const QStringList funding_prefixes{
        QStringLiteral("paymasterSafetyUserPaid"),
        QStringLiteral("paymasterSafetyPublicSponsored"),
        QStringLiteral("paymasterSafetyRestrictedSponsored"),
    };
    const QStringList limit_suffixes{
        QStringLiteral("MaxNetworkFeePerTransaction"),
        QStringLiteral("MaxReservedNetworkFee"),
        QStringLiteral("MaxNetworkFeePerHour"),
        QStringLiteral("MaxNetworkFeePerDay"),
        QStringLiteral("MaxCompletedPerHour"),
        QStringLiteral("MaxCompletedPerDay"),
    };
    for (const QString& prefix : funding_prefixes) {
        QVERIFY2(tab.findChild<QPushButton*>(prefix + QStringLiteral("RestoreDefaults")) != nullptr,
                 qPrintable(QStringLiteral("Missing Paymaster safety reset for %1")
                                .arg(prefix)));
        for (const QString& suffix : limit_suffixes) {
            const QString object_name = prefix + suffix;
            QVERIFY2(tab.findChild<QWidget*>(object_name) != nullptr,
                     qPrintable(QStringLiteral("Missing Paymaster safety control %1")
                                    .arg(object_name)));
        }
    }
    const QStringList quote_controls{
        QStringLiteral("paymasterSafetyMaxActiveQuotesTotal"),
        QStringLiteral("paymasterSafetyMaxActiveQuotesPerNetgroup"),
        QStringLiteral("paymasterSafetyMaxActiveQuotesPerRecipient"),
        QStringLiteral("paymasterSafetyMaxQuoteRequestsPerNetgroupMinute"),
    };
    for (const QString& object_name : quote_controls) {
        QVERIFY2(tab.findChild<QSpinBox*>(object_name) != nullptr,
                 qPrintable(QStringLiteral("Missing Paymaster quote limit %1")
                                .arg(object_name)));
    }
}

void PaymasterWidgetTests::paymasterSafetyPolicyDisplaysFiniteDisabledSemantics()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());

    QLabel* user_paid_mode = tab.findChild<QLabel*>(
        QStringLiteral("paymasterSafetyUserPaidMode"));
    QLabel* public_mode = tab.findChild<QLabel*>(
        QStringLiteral("paymasterSafetyPublicSponsoredMode"));
    QLabel* restricted_mode = tab.findChild<QLabel*>(
        QStringLiteral("paymasterSafetyRestrictedSponsoredMode"));
    QLabel* client_mode = tab.findChild<QLabel*>(
        QStringLiteral("paymasterClientSafetyMode"));
    QLineEdit* public_per_transaction = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterSafetyPublicSponsoredMaxNetworkFeePerTransaction"));
    QSpinBox* client_transfer = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterClientSafetyMaxFeePerTransaction"));
    QSpinBox* client_day = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterClientSafetyMaxFeePerDay"));

    QVERIFY(user_paid_mode != nullptr);
    QVERIFY(public_mode != nullptr);
    QVERIFY(restricted_mode != nullptr);
    QVERIFY(client_mode != nullptr);
    QVERIFY(public_per_transaction != nullptr);
    QVERIFY(client_transfer != nullptr);
    QVERIFY(client_day != nullptr);

    QVERIFY(user_paid_mode->text().contains(QStringLiteral("Unsaved limits")));
    QVERIFY(user_paid_mode->text().contains(QStringLiteral("DGB per transfer")));
    QVERIFY(public_mode->text().contains(QStringLiteral("Disabled")));
    QVERIFY(public_mode->text().contains(QStringLiteral("never means unlimited")));
    QVERIFY(restricted_mode->text().contains(QStringLiteral("Disabled")));

    public_per_transaction->setText(QStringLiteral("1"));
    QVERIFY(public_mode->text().contains(QStringLiteral("Incomplete")));
    QVERIFY(!public_mode->text().contains(QStringLiteral("unlimited")));

    client_transfer->setValue(0);
    client_day->setValue(0);
    QVERIFY(client_mode->text().contains(QStringLiteral("Zero service-fee budget")));
    QVERIFY(client_mode->text().contains(QStringLiteral("zero-fee")));
    QVERIFY(client_mode->text().contains(QStringLiteral("never means unlimited")));
    client_transfer->setValue(1);
    QVERIFY(client_mode->text().contains(QStringLiteral("Unsaved limits")));
}

void PaymasterWidgetTests::paymasterInjectedRpcCoversConfigurationWorkflows()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    QStringList commands;
    std::vector<UniValue> parameters;
    bool malformed_operating_ack{false};
    bool malformed_provider_safety_ack{false};

    tab.setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            commands.push_back(QString::fromStdString(command));
            parameters.push_back(params);
            if (command == "setpaymasterpolicy") {
                if (malformed_operating_ack) {
                    return UniValue{UniValue::VOBJ};
                }
                UniValue result = params[0];
                result.pushKV(
                    "policy_hash",
                    "2222222222222222222222222222222222222222222222222222222222222222");
                return result;
            }
            if (command == "setpaymastersafetypolicy") {
                if (malformed_provider_safety_ack) {
                    return UniValue{UniValue::VOBJ};
                }
                UniValue result = params[0];
                result.pushKV("updated_at", 1234);
                return result;
            }
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            if (command == "getpaymasterinfo" ||
                command == "getpaymastersafetystatus") {
                throw std::runtime_error("injected follow-up refresh unavailable");
            }
            return UniValue{UniValue::VOBJ};
        });

    // A new wallet intentionally keeps configuration tabs locked until the
    // operator chooses guided or expert setup. This contract test exercises
    // the controls behind that onboarding gate, so unlock only the local tab
    // container without altering persisted settings.
    QStackedWidget* operator_tabs = tab.findChild<QStackedWidget*>(
        QStringLiteral("paymasterOperatorPages"));
    QStackedWidget* settings_pages = tab.findChild<QStackedWidget*>(
        QStringLiteral("paymasterSettingsPages"));
    QTimer* status_refresh_timer = tab.findChild<QTimer*>(
        QStringLiteral("paymasterSetupStatusTimer"));
    QVERIFY(operator_tabs != nullptr);
    QVERIFY(settings_pages != nullptr);
    QVERIFY(status_refresh_timer != nullptr);
    for (int index = 0; index < operator_tabs->count(); ++index) {
        operator_tabs->widget(index)->setEnabled(true);
        operator_tabs->widget(index)->setProperty("paymasterPageAvailable", true);
    }
    status_refresh_timer->start();
    operator_tabs->setCurrentWidget(settings_pages);
    QVERIFY(!status_refresh_timer->isActive());
    operator_tabs->setCurrentIndex(0);
    QVERIFY(status_refresh_timer->isActive());

    QPushButton* create_identity = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterCreateIdentity"));
    QLineEdit* display_name = tab.findChild<QLineEdit*>(
        QStringLiteral("paymasterDisplayName"));
    QPushButton* save_policy = tab.findChild<QPushButton*>(
        QStringLiteral("savePaymasterPolicy"));
    QSpinBox* provider_fee_cap = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterPolicyMaximumUserPaidServiceFeeCents"));
    QPushButton* save_safety = tab.findChild<QPushButton*>(
        QStringLiteral("savePaymasterProviderSafetyPolicy"));
    QPushButton* save_client_safety = tab.findChild<QPushButton*>(
        QStringLiteral("savePaymasterClientSafetyPolicy"));
    QSpinBox* client_per_transaction = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterClientSafetyMaxFeePerTransaction"));
    QLabel* client_safety_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterClientSafetyStatus"));
    QLabel* provider_safety_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterProviderSafetyStatus"));
    QLabel* provider_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterProviderStatus"));
    QVERIFY(create_identity != nullptr);
    QVERIFY(display_name != nullptr);
    QVERIFY(save_policy != nullptr);
    QVERIFY(provider_fee_cap != nullptr);
    QVERIFY(save_safety != nullptr);
    QVERIFY(save_client_safety != nullptr);
    QVERIFY(client_per_transaction != nullptr);
    QVERIFY(client_safety_status != nullptr);
    QVERIFY(provider_safety_status != nullptr);
    QVERIFY(provider_status != nullptr);

    display_name->setText(QStringLiteral("test-provider"));
    create_identity->setEnabled(true);
    create_identity->click();
    QCOMPARE(commands.value(0), QStringLiteral("createpaymasteridentity"));
    QVERIFY(parameters.at(0).isArray());
    QCOMPARE(QString::fromStdString(parameters.at(0)[0].get_str()),
             QStringLiteral("test-provider"));
    QCOMPARE(commands.value(1), QStringLiteral("getpaymasteroperatorinfo"));

    commands.clear();
    parameters.clear();
    provider_fee_cap->setLocale(QLocale(QLocale::German));
    QLineEdit* provider_fee_cap_editor =
        provider_fee_cap->findChild<QLineEdit*>();
    QVERIFY(provider_fee_cap_editor != nullptr);
    provider_fee_cap_editor->setText(QStringLiteral("1.00 DD"));
    // The identity refresh intentionally returned no usable operator snapshot.
    // Supply a current snapshot before testing the subsequent policy mutation.
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    save_policy->setEnabled(true);
    save_policy->click();
    QCOMPARE(commands.value(0), QStringLiteral("setpaymasterpolicy"));
    QVERIFY(parameters.at(0)[0].find_value("funding_models").isArray());
    QCOMPARE(parameters.at(0)[0].find_value(
                 "maximum_user_paid_service_fee_cents").getInt<int64_t>(),
             int64_t{100});
    QCOMPARE(commands.value(1), QStringLiteral("getpaymasteroperatorinfo"));

    commands.clear();
    parameters.clear();
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    save_safety->setEnabled(true);
    save_safety->click();
    QCOMPARE(commands.value(0), QStringLiteral("setpaymastersafetypolicy"));
    QVERIFY(parameters.at(0)[0].find_value("user_paid").isObject());
    // Saving refreshes the complete operator snapshot, including safety data.
    QCOMPARE(commands.value(1), QStringLiteral("getpaymasteroperatorinfo"));

    commands.clear();
    parameters.clear();
    malformed_operating_ack = true;
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    save_policy->setEnabled(true);
    save_policy->click();
    QCOMPARE(commands.value(0), QStringLiteral("setpaymasterpolicy"));
    QVERIFY(provider_status->text().contains(
        QStringLiteral("did not confirm"), Qt::CaseInsensitive));
    malformed_operating_ack = false;

    commands.clear();
    parameters.clear();
    malformed_provider_safety_ack = true;
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    save_safety->setEnabled(true);
    save_safety->click();
    QCOMPARE(commands.value(0), QStringLiteral("setpaymastersafetypolicy"));
    QVERIFY(provider_safety_status->text().contains(
        QStringLiteral("did not confirm"), Qt::CaseInsensitive));
    malformed_provider_safety_ack = false;

    commands.clear();
    parameters.clear();
    client_per_transaction->setValue(101);
    save_client_safety->setEnabled(true);
    save_client_safety->click();
    QCOMPARE(commands.value(0),
             QStringLiteral("setpaymasterclientsafetypolicy"));
    QVERIFY(client_safety_status->text().contains(
        QStringLiteral("not confirmed"), Qt::CaseInsensitive));

    commands.clear();
    parameters.clear();
    UniValue running{UniValue::VOBJ};
    running.pushKV("wallet_eligible", true);
    running.pushKV("settings_present", true);
    running.pushKV("enabled", true);
    running.pushKV("running", true);
    running.pushKV("ready", true);
    running.pushKV("wallet_locked", false);
    running.pushKV("has_identity", true);
    running.pushKV("has_policy", true);
    running.pushKV("has_safety_policy", true);
    running.pushKV("operation_mode", "automatic");
    running.pushKV("autostart", false);
    running.pushKV("readiness_errors", UniValue{UniValue::VARR});
    tab.setPaymasterReadinessStatusForTesting(running);
    save_policy->setEnabled(true);
    int restart_reviews{0};
    QTimer decline_restart;
    decline_restart.setInterval(0);
    connect(&decline_restart, &QTimer::timeout, [&] {
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            ++restart_reviews;
            decline_restart.stop();
            dialog->done(QMessageBox::Cancel);
        }
    });
    decline_restart.start();
    save_policy->click();
    decline_restart.stop();
    QVERIFY(commands.isEmpty());
    QCOMPARE(restart_reviews, 1);
}

void PaymasterWidgetTests::paymasterInjectedRpcCoversLiquidityAndRuntimeWorkflows()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    QStringList commands;
    std::string omitted_preparation_field;
    std::vector<UniValue> parameters;

    tab.setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            commands.push_back(QString::fromStdString(command));
            parameters.push_back(params);
            if (command == "getpaymasterinfo") {
                throw std::runtime_error("injected follow-up refresh unavailable");
            }
            UniValue result{UniValue::VOBJ};
            if (command == "preparepaymasterpool") {
                if (omitted_preparation_field != "accepted") result.pushKV("accepted", params[0].find_value("execute").isTrue());
                result.pushKV("cancelled", false);
                result.pushKV("preparation", UniValue{UniValue::VARR});
                if (omitted_preparation_field != "maximum_fee_satoshis") result.pushKV("maximum_fee_satoshis", params[0].find_value("maximum_fee_satoshis"));
                if (omitted_preparation_field != "maximum_total_fee_satoshis") result.pushKV("maximum_total_fee_satoshis", 20000000);
                result.pushKV("executed", false);
                result.pushKV(
                    "plan_id",
                    "5555555555555555555555555555555555555555555555555555555555555555");
                result.pushKV("admission_dgb_slots",
                              params[0].find_value(
                                  "admission_dgb_slots").getInt<int>());
                result.pushKV("operational_dgb_slots",
                              params[0].find_value(
                                  "operational_dgb_slots").getInt<int>());
                result.pushKV("admission_carrier_slots",
                              params[0].find_value(
                                  "admission_carrier_slots").getInt<int>());
                result.pushKV("operational_carrier_slots",
                              params[0].find_value(
                                  "operational_carrier_slots").getInt<int>());
                result.pushKV("missing_admission_dgb_slots", 1);
                result.pushKV("missing_operational_dgb_slots", 0);
                result.pushKV("missing_admission_carrier_slots", 0);
                result.pushKV("missing_operational_carrier_slots", 0);
                result.pushKV("admission_dgb_satoshis_each", 10000000);
                result.pushKV("operational_dgb_satoshis_each", 20000000);
                result.pushKV("carrier_cents_each", 100);
                result.pushKV("total_output_satoshis", 10000000);
                result.pushKV("total_carrier_cents", 0);
            } else if (command == "rebalancepaymasterpool") {
                result.pushKV("executed", false);
                result.pushKV(
                    "plan_id",
                    "6666666666666666666666666666666666666666666666666666666666666666");
                result.pushKV("retired_admission_dgb_slots", 1);
                result.pushKV("retired_operational_dgb_slots", 0);
                result.pushKV("retired_admission_carrier_slots", 0);
                result.pushKV("retired_operational_carrier_slots", 0);
                result.pushKV("retired_dgb_satoshis", 10000000);
                result.pushKV("retired_carrier_cents", 0);
            } else if (command == "setpaymasterruntimesettings") {
                result.pushKV("operation_mode", "automatic");
                result.pushKV("autostart", true);
            }
            return result;
        });

    QStackedWidget* operator_tabs = tab.findChild<QStackedWidget*>(
        QStringLiteral("paymasterOperatorPages"));
    QVERIFY(operator_tabs != nullptr);
    for (int index = 0; index < operator_tabs->count(); ++index) {
        operator_tabs->widget(index)->setEnabled(true);
        operator_tabs->widget(index)->setProperty("paymasterPageAvailable", true);
    }

    QPushButton* preview = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterPreviewPoolPreparation"));
    QPushButton* execute_preparation = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterExecutePoolPreparation"));
    QPushButton* preview_retirement = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterPreviewPoolRetirement"));
    QPushButton* execute_retirement = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterExecutePoolRetirement"));
    QSpinBox* admission_dgb = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterAdmissionDgbSlots"));
    QCheckBox* autostart = tab.findChild<QCheckBox*>(
        QStringLiteral("paymasterProviderAutostart"));
    QPushButton* save_runtime = tab.findChild<QPushButton*>(
        QStringLiteral("savePaymasterRuntimeSettings"));
    QLabel* runtime_result = tab.findChild<QLabel*>(
        QStringLiteral("paymasterRuntimeSettingsResult"));
    QVERIFY(preview != nullptr);
    QVERIFY(execute_preparation != nullptr);
    QVERIFY(preview_retirement != nullptr);
    QVERIFY(execute_retirement != nullptr);
    QVERIFY(admission_dgb != nullptr);
    QVERIFY(autostart != nullptr);
    QVERIFY(save_runtime != nullptr);
    QVERIFY(runtime_result != nullptr);

    // Capital previews now use the common task controller, whose exact
    // funding contract is covered by the guided preparation/capital tests.
    QVERIFY(!execute_preparation->isVisibleTo(execute_preparation->window()));
    QVERIFY(!execute_retirement->isVisibleTo(execute_retirement->window()));
    commands.clear();
    parameters.clear();
    UniValue stopped{UniValue::VOBJ};
    stopped.pushKV("running", false);
    stopped.pushKV("wallet_eligible", true);
    stopped.pushKV("has_policy", true);
    stopped.pushKV("operation_mode", "manual");
    tab.setPaymasterReadinessStatusForTesting(stopped);
    auto* processing = tab.findChild<QComboBox*>("paymasterOperationMode");
    QVERIFY(processing);
    processing->setCurrentIndex(processing->findData(QStringLiteral("automatic")));
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    save_runtime->setEnabled(true);
    save_runtime->click();
    QCOMPARE(commands.value(0), QStringLiteral("setpaymasterruntimesettings"));
    QCOMPARE(QString::fromStdString(
                 parameters.at(0)[0].find_value("operation_mode").get_str()),
             QStringLiteral("automatic"));
    QVERIFY(parameters.at(0)[0].find_value("autostart").isNull());
    QCOMPARE(parameters.at(0)[0].size(), size_t{1});
    QVERIFY(runtime_result->text().contains(QStringLiteral("autostart"),
                                            Qt::CaseInsensitive));
    QCOMPARE(commands.value(1), QStringLiteral("getpaymasteroperatorinfo"));

    commands.clear();
    parameters.clear();
    tab.setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            commands.push_back(QString::fromStdString(command));
            parameters.push_back(params);
            if (command == "setpaymasterruntimesettings") {
                UniValue malformed{UniValue::VOBJ};
                malformed.pushKV("operation_mode", "automatic");
                return malformed;
            }
            throw std::runtime_error(
                "unexpected malformed runtime workflow RPC");
        });
    processing->setCurrentIndex(processing->findData(QStringLiteral("manual")));
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    save_runtime->setEnabled(true);
    save_runtime->click();
    QCOMPARE(commands.value(0),
             QStringLiteral("setpaymasterruntimesettings"));
    QVERIFY(runtime_result->text().contains(
        QStringLiteral("not confirmed"), Qt::CaseInsensitive));
    QVERIFY(save_runtime->isEnabled());

    commands.clear();
    parameters.clear();
    tab.setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            commands.push_back(QString::fromStdString(command));
            parameters.push_back(params);
            if (command == "setpaymasterruntimesettings") {
                throw std::runtime_error("injected runtime rejection");
            }
            if (command == "getpaymasterinfo") {
                throw std::runtime_error("injected follow-up refresh unavailable");
            }
            return UniValue{UniValue::VOBJ};
        });
    processing->setCurrentIndex(processing->findData(QStringLiteral("manual")));
    tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
    save_runtime->setEnabled(true);
    save_runtime->click();
    QCOMPARE(commands.value(0), QStringLiteral("setpaymasterruntimesettings"));
    QVERIFY(runtime_result->text().contains(
        QStringLiteral("not saved"), Qt::CaseInsensitive));
    QVERIFY(runtime_result->text().contains(
        QStringLiteral("injected runtime rejection")));
    QVERIFY(save_runtime->isEnabled());

    commands.clear();
    parameters.clear();
}

void PaymasterWidgetTests::paymasterManualActivityUsesExpectedRpcAndReadableStates()
{
    using wallet::paymaster_app::ProviderProcessingDisposition;
    using wallet::paymaster_app::ProviderProcessingResult;
    using wallet::paymaster_rpc::internal::ToJSON;
    struct ActivityCase {
        const char* name;
        UniValue result;
        bool submitted_payment;
        QString summary;
        QStringList details;
        QStringList absent;
    };
    std::vector<ActivityCase> cases;
    const auto add_native = [&](const char* name, const ProviderProcessingResult& result,
                                bool submitted_payment, const QString& summary,
                                QStringList details = {}, QStringList absent = {}) {
        auto encoded = ToJSON(result);
        QVERIFY2(encoded.find_value("disposition").isStr(), name);
        cases.push_back({name, std::move(encoded), submitted_payment, summary,
                         std::move(details), std::move(absent)});
    };
    const QString queued = QString::fromLatin1("The signed provider response was queued for delivery to the client.");
    const QString not_queued = QString::fromLatin1("The provider response was not queued. Check the technical result before retrying.");
    const QString delivery_unknown = QString::fromLatin1("The provider response delivery status was not reported. See the technical result.");
    const QString unexpected = QString::fromLatin1("Core returned an unexpected processing result. See the technical result.");
    const QString reservation_hint = QString::fromLatin1("A quote may now hold a reservation.");
    const QStringList no_response_claim{queued, not_queued, reservation_hint, QString::fromLatin1("process another request")};

    // Use the real serializer for native outcomes. Synthetic JSON also checks
    // legacy optional flags and malformed responses at the UI boundary.
    {
        ProviderProcessingResult result;
        result.queued = false;
        result.message_type = "capacity";
        result.disposition = ProviderProcessingDisposition::DEFERRED;
        result.deferral_reason = "PAYMASTER_SAFETY_LIMIT_EXHAUSTED";
        add_native("capacity_deferred", result, false,
            QString::fromLatin1("The capacity check was deferred. It remains waiting within its original expiry."),
            {QString::fromLatin1("Deferral reason: PAYMASTER_SAFETY_LIMIT_EXHAUSTED")}, no_response_claim);
        result.message_type = "quote";
        result.deferral_reason = "PAYMASTER_QUOTE_REQUEST_RATE_EXHAUSTED";
        add_native("quote_deferred", result, false,
            QString::fromLatin1("The quote request was deferred. It remains waiting within its original expiry."),
            {QString::fromLatin1("Deferral reason: PAYMASTER_QUOTE_REQUEST_RATE_EXHAUSTED")}, no_response_claim);
        result.deferral_reason.reset();
        result.queued.reset();
        add_native("deferred_optional_details_absent", result, false,
            QString::fromLatin1("The quote request was deferred. It remains waiting within its original expiry."),
            {}, no_response_claim);
    }

    {
        ProviderProcessingResult result;
        result.disposition = ProviderProcessingDisposition::PROCESSED;
        result.queued = true;
        result.message_type = "quote";
        add_native("quote_queued", result, false, QString::fromLatin1("Processed one quote request."),
            {queued, reservation_hint}, {not_queued, delivery_unknown});
        result.queued = false;
        add_native("quote_not_queued", result, false, QString::fromLatin1("Processed one quote request."),
            {not_queued, reservation_hint}, {queued, delivery_unknown});
        UniValue legacy{UniValue::VOBJ};
        legacy.pushKV("processed", true);
        legacy.pushKV("queued", false);
        legacy.pushKV("message_type", "quote");
        cases.push_back({"legacy_processed", legacy, false, QString::fromLatin1("Processed one quote request."),
            {not_queued, reservation_hint}, {queued, delivery_unknown}});
        UniValue known_false = ToJSON(result);
        known_false.pushKV("rejected", false);
        known_false.pushKV("deferred", false);
        cases.push_back({"optional_flags_known_false", known_false, false, QString::fromLatin1("Processed one quote request."),
            {not_queued}, {QString::fromLatin1("was deferred"), QString::fromLatin1("was discarded")}});
        result.queued.reset();
        add_native("quote_delivery_unknown", result, false, QString::fromLatin1("Processed one quote request."),
            {delivery_unknown}, {queued, not_queued});
        result.message_type.reset();
        add_native("submit_delivery_unknown", result, true, QString::fromLatin1("Processed one submitted payment."),
            {delivery_unknown}, {queued, not_queued, reservation_hint});
        result.queued = true;
        add_native("submit_without_message_type", result, true, QString::fromLatin1("Processed one submitted payment."),
            {queued}, {not_queued, delivery_unknown, reservation_hint});
        result.message_type = "recovery_submit";
        add_native("recovery_submit_queued", result, true, QString::fromLatin1("Processed one recovery submission."),
            {queued}, {reservation_hint});
        result.message_type = "recovery_request";
        add_native("recovery_request_queued", result, false, QString::fromLatin1("Processed one recovery-provider request."),
            {queued}, {reservation_hint});
    }

    {
        ProviderProcessingResult result;
        result.disposition = ProviderProcessingDisposition::PROCESSED;
        result.queued = false;
        result.disposition = ProviderProcessingDisposition::REJECTED;
        result.message_type = "quote";
        result.rejection_reason = "PAYMASTER_INVALID_QUOTE_REQUEST";
        add_native("quote_rejected_locally", result, false, QString::fromLatin1("The quote request was discarded locally."),
            {QString::fromLatin1("Rejection reason: PAYMASTER_INVALID_QUOTE_REQUEST")}, no_response_claim);
        result.message_type = "submit";
        result.rejection_reason = "PAYMASTER_SUBMIT_BINDING_MISMATCH";
        add_native("submit_rejected_locally", result, true, QString::fromLatin1("The submitted payment was discarded locally."),
            {QString::fromLatin1("Rejection reason: PAYMASTER_SUBMIT_BINDING_MISMATCH")}, no_response_claim);
        result.message_type = "recovery_submit";
        result.rejection_reason = "PAYMASTER_RECOVERY_UNKNOWN";
        add_native("recovery_submit_rejected_locally", result, true, QString::fromLatin1("The recovery submission was discarded locally."),
            {QString::fromLatin1("Rejection reason: PAYMASTER_RECOVERY_UNKNOWN")}, no_response_claim);
        result.message_type = "capacity";
        result.rejection_reason = "<b>PAYMASTER_INVALID_CAPACITY_REQUEST</b>";
        add_native("literal_rejection_reason", result, false, QString::fromLatin1("The capacity check was discarded locally."),
            {QString::fromLatin1("Rejection reason: <b>PAYMASTER_INVALID_CAPACITY_REQUEST</b>")}, no_response_claim);
        result.rejection_reason.reset();
        result.queued.reset();
        add_native("rejection_optional_details_absent", result, false, QString::fromLatin1("The capacity check was discarded locally."),
            {}, no_response_claim);
    }

    {
        ProviderProcessingResult result;
        result.disposition = ProviderProcessingDisposition::PROCESSED;
        result.queued = true;
        result.result_status = DigiDollar::Paymaster::PaymasterResultStatus::REJECTED;
        result.rejection_code = "PAYMASTER_TEMPLATE_INPUT_UNAVAILABLE";
        const QStringList signed_rejection{QString::fromLatin1("Result status: rejected"),
            QString::fromLatin1("Rejected safely: PAYMASTER_TEMPLATE_INPUT_UNAVAILABLE")};
        add_native("signed_rejection_queued", result, true, QString::fromLatin1("Processed one submitted payment."),
            signed_rejection + QStringList{queued}, {not_queued, QString::fromLatin1("discarded locally"), reservation_hint});
        result.queued = false;
        add_native("signed_rejection_not_queued", result, true, QString::fromLatin1("Processed one submitted payment."),
            signed_rejection + QStringList{not_queued}, {queued, QString::fromLatin1("discarded locally"), reservation_hint});
    }

    {
        ProviderProcessingResult result;
        result.disposition = ProviderProcessingDisposition::NO_MESSAGE;
        result.queued = false;
        add_native("request_no_message", result, false,
            QString::fromLatin1("No capacity, quote, or recovery request was processed by this operation."), {}, no_response_claim);
        add_native("submit_no_message", result, true,
            QString::fromLatin1("No submitted payment was processed by this operation."), {}, no_response_claim);
        result.queued.reset();
        add_native("no_message_delivery_absent", result, false,
            QString::fromLatin1("No capacity, quote, or recovery request was processed by this operation."), {}, no_response_claim);
        const UniValue absent{UniValue::VOBJ};
        cases.push_back({"processed_absent", absent, false, unexpected, {}, no_response_claim});
        cases.push_back({"submit_processed_absent", absent, true, unexpected, {}, no_response_claim});
    }

    const std::pair<const char*, const char*> malformed[] = {
        {"non_object", "[]"},
        {"unknown_disposition", R"({"disposition":"future","processed":true})"},
        {"wrong_disposition_type", R"({"disposition":false,"processed":true})"},
        {"contradictory_disposition", R"({"disposition":"processed","processed":true,"rejected":true})"},
        {"processed_null", R"({"processed":null,"queued":false})"},
        {"processed_string", R"({"processed":"false","queued":false})"},
        {"processed_number", R"({"processed":0,"queued":false})"},
        {"queued_null", R"({"processed":true,"queued":null})"},
        {"queued_string", R"({"processed":true,"queued":"false"})"},
        {"queued_number", R"({"processed":true,"queued":0})"},
        {"rejected_string", R"({"processed":true,"queued":false,"rejected":"false"})"},
        {"deferred_number", R"({"processed":true,"queued":false,"deferred":0})"},
        {"message_type_number", R"({"processed":true,"queued":true,"message_type":0})"},
        {"rejection_reason_object", R"({"processed":true,"rejected":true,"rejection_reason":{}})"},
        {"deferral_reason_null", R"({"processed":true,"deferred":true,"deferral_reason":null})"},
        {"rejection_code_bool", R"({"processed":true,"queued":false,"rejection_code":false})"},
        {"result_status_number", R"({"processed":true,"queued":true,"result_status":0})"},
        {"attempt_state_bool", R"({"processed":true,"queued":true,"attempt_state":false})"},
        {"txid_number", R"({"processed":true,"queued":true,"txid":0})"},
        {"rejected_and_deferred", R"({"processed":true,"queued":false,"rejected":true,"deferred":true})"},
        {"not_processed_but_queued", R"({"processed":false,"queued":true})"},
        {"not_processed_but_rejected", R"({"processed":false,"rejected":true})"},
        {"not_processed_but_deferred", R"({"processed":false,"deferred":true})"},
        {"queued_but_rejected", R"({"processed":true,"queued":true,"rejected":true})"},
        {"queued_but_deferred", R"({"processed":true,"queued":true,"deferred":true})"},
    };
    for (const auto& [name, json] : malformed) {
        UniValue value;
        QVERIFY2(value.read(json), name);
        cases.push_back({name, std::move(value), false, unexpected, {}, no_response_claim});
    }

    for (const ActivityCase& test_case : cases) {
        std::unique_ptr<const PlatformStyle> platform_style(PlatformStyle::instantiate("other"));
        DigiDollarTab tab(platform_style.get());
        tab.setPaymasterMutationSnapshotsAvailableForTesting(true, true, true);
        QStringList commands;
        std::vector<UniValue> parameters;
        const QString processing_command = test_case.submitted_payment
            ? QString::fromLatin1("processpaymastersubmits") : QString::fromLatin1("processpaymasterrequests");
        tab.setPaymasterRpcExecutorForTesting(
            [&](const std::string& command, const UniValue& params) {
                commands.push_back(QString::fromStdString(command));
                parameters.push_back(params);
                if (QString::fromStdString(command) == processing_command) return test_case.result;
                if (command == "listpaymasterreservations") {
                    UniValue reservations{UniValue::VARR};
                    UniValue reservation{UniValue::VOBJ};
                    reservation.pushKV("purpose", "operational");
                    reservation.pushKV("asset", "dd_carrier");
                    reservation.pushKV("dd_cents", 103);
                    reservation.pushKV("state", "reserved");
                    reservations.push_back(std::move(reservation));
                    return reservations;
                }
                if (command == "getpaymasteroperatorinfo") {
                    throw std::runtime_error("injected follow-up refresh unavailable");
                }
                throw std::runtime_error("unexpected injected activity RPC");
            });

        auto* operator_tabs = tab.findChild<QStackedWidget*>("paymasterOperatorPages");
        QVERIFY(operator_tabs);
        for (int index = 0; index < operator_tabs->count(); ++index) {
            operator_tabs->widget(index)->setEnabled(true);
            operator_tabs->widget(index)->setProperty("paymasterPageAvailable", true);
        }
        UniValue running;
        QVERIFY(running.read(R"({"wallet_eligible":true,"enabled":true,"ready":true,"running":true,
            "wallet_locked":false,"operation_mode":"manual","service_state":"manual","readiness_errors":[]})"));
        tab.setPaymasterReadinessStatusForTesting(running);

        auto* action = tab.findChild<QPushButton*>(test_case.submitted_payment
            ? "paymasterProcessOneSubmit" : "paymasterProcessOneRequest");
        auto* action_result = tab.findChild<QLabel*>("paymasterActivityActionResult");
        auto* technical_result = tab.findChild<QPlainTextEdit*>("paymasterActivityTechnicalResult");
        QVERIFY(action);
        QVERIFY(action_result);
        QVERIFY(technical_result);
        QVERIFY2(action->isEnabled(), test_case.name);
        bool confirmation_seen{false};
        bool action_disabled_during_confirmation{false};
        if (test_case.submitted_payment) {
            QTimer::singleShot(0, &tab, [&] {
                if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                    confirmation_seen = dialog->windowTitle() == QLatin1String("Process one submitted Paymaster payment?");
                    action_disabled_during_confirmation = !action->isEnabled();
                    dialog->done(QMessageBox::Yes);
                }
            });
        }
        action->click();
        QCOMPARE(confirmation_seen, test_case.submitted_payment);
        QCOMPARE(action_disabled_during_confirmation, test_case.submitted_payment);
        // Exactly one explicit processing action, followed only by the existing
        // status read. Neither rendering nor a missing response may retry it.
        const QStringList expected_commands{processing_command, QString::fromLatin1("getpaymasteroperatorinfo")};
        QCOMPARE(commands, expected_commands);
        QVERIFY(parameters.front().isArray());
        QCOMPARE(parameters.front().size(), size_t{0});
        QVERIFY2(action_result->text().section(QLatin1Char('\n'), 0, 0) == test_case.summary, test_case.name);
        for (const QString& expected : test_case.details) {
            QVERIFY2(action_result->text().contains(expected), qPrintable(QString::fromLatin1(test_case.name) + ": " + expected));
        }
        for (const QString& absent : test_case.absent) {
            QVERIFY2(!action_result->text().contains(absent), qPrintable(QString::fromLatin1(test_case.name) + ": " + absent));
        }
        QCOMPARE(action_result->textFormat(), Qt::PlainText);
        QCOMPARE(technical_result->toPlainText(), QString::fromStdString(test_case.result.write(2)));

        if (QString::fromLatin1(test_case.name) == QLatin1String("quote_queued")) {
            auto* refresh = tab.findChild<QPushButton*>("paymasterRefreshReservations");
            auto* summary = tab.findChild<QLabel*>("paymasterActivitySummary");
            QVERIFY(refresh);
            QVERIFY(summary);
            commands.clear();
            refresh->click();
            const QStringList expected_refresh{QString::fromLatin1("listpaymasterreservations"), QString::fromLatin1("getpaymasteroperatorinfo")};
            QCOMPARE(commands, expected_refresh);
            QVERIFY(summary->text().contains(QString::fromLatin1("1 unavailable")));
            auto* reservations = tab.findChild<QTableWidget*>("paymasterActivityReservations");
            QVERIFY(reservations);
            QCOMPARE(reservations->rowCount(), 1);
            QVERIFY(reservations->item(0, 1)->text().contains(QString::fromLatin1("1.03 DD carrier")));
            QVERIFY(reservations->item(0, 2)->text().contains(QString::fromLatin1("reserved for in-progress work")));
        }
    }
}

void PaymasterWidgetTests::paymasterFinancesAndBackupWorkflow()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarTab tab(platform_style.get());
    QStringList commands;
    std::vector<UniValue> parameters;

    const std::string provider_id(64, 'a');
    UniValue finance = FinanceTestSnapshot();

    UniValue finance_without_oracle{UniValue::VOBJ};
    UniValue finance_partial_history{UniValue::VOBJ};
    const std::vector<std::string>& finance_keys = finance.getKeys();
    const std::vector<UniValue>& finance_values = finance.getValues();
    for (size_t index = 0; index < finance_keys.size(); ++index) {
        if (finance_keys.at(index) == "oracle_price_micro_usd" ||
            finance_keys.at(index) == "valuation_time" ||
            finance_keys.at(index) == "estimated_result_usd") {
            continue;
        }
        finance_without_oracle.pushKV(finance_keys.at(index),
                                      finance_values.at(index));
        if (finance_keys.at(index) !=
                "history_partially_reconstructable" &&
            finance_keys.at(index) != "history_complete_from") {
            finance_partial_history.pushKV(finance_keys.at(index),
                                           finance_values.at(index));
        }
    }
    finance_partial_history.pushKV(
        "history_partially_reconstructable", true);
    finance_partial_history.pushKV("history_complete_from", 100);
    const auto finance_for_period = [](const UniValue& source,
                                       const std::string& period) {
        UniValue result{UniValue::VOBJ};
        const std::vector<std::string>& keys = source.getKeys();
        const std::vector<UniValue>& values = source.getValues();
        for (size_t index = 0; index < keys.size(); ++index) {
            if (keys.at(index) == "period") continue;
            result.pushKV(keys.at(index), values.at(index));
        }
        result.pushKV("period", period);
        const auto& totals = source.find_value("period_summaries").find_value(period);
        for (const auto* key : {"service_fee_income_cents", "dgb_operating_cost_satoshis", "successful_transfers"})
            result.pushKV(key, totals.find_value(key));
        return result;
    };
    const auto finance_page_for_period = [](
        const UniValue& source, const std::string& period,
        UniValue page_events, const std::string& next_cursor) {
        UniValue result{UniValue::VOBJ};
        const std::vector<std::string>& keys = source.getKeys();
        const std::vector<UniValue>& values = source.getValues();
        for (size_t index = 0; index < keys.size(); ++index) {
            if (keys.at(index) == "period" || keys.at(index) == "events" ||
                keys.at(index) == "next_cursor") {
                continue;
            }
            result.pushKV(keys.at(index), values.at(index));
        }
        result.pushKV("period", period);
        result.pushKV("events", std::move(page_events));
        if (next_cursor.empty()) {
            result.pushKV("next_cursor", UniValue{UniValue::VNULL});
        } else {
            result.pushKV("next_cursor", next_cursor);
        }
        return result;
    };
    constexpr qint64 LARGE_EXPORT_EVENTS{10251};
    bool oracle_available{true};
    bool partial_history{false};
    bool malformed_finance{false};
    bool large_export{false};
    // Cover exact zero, fractional units, grouped display values and limits
    // through the real CSV writer, independently of its display formatter.
    static constexpr std::array<std::pair<int64_t, int64_t>, 4> CSV_AMOUNTS{{
        {0, 0}, {1, 1}, {1234567, 1234567890000LL},
        {DigiDollar::MAX_DD_RPC_AMOUNT_CENTS, MAX_MONEY},
    }};
    bool switch_period_during_request{false};
    QComboBox* period_control{nullptr};

    tab.setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            commands.push_back(QString::fromStdString(command));
            parameters.push_back(params);
            if (command == "getpaymasterfinancestatus") {
                const std::string requested_period =
                    params[0].find_value("period").get_str();
                if (switch_period_during_request && period_control) {
                    switch_period_during_request = false;
                    period_control->setCurrentIndex(period_control->findData(
                        QStringLiteral("today")));
                }
                if (malformed_finance) {
                    UniValue malformed{UniValue::VOBJ};
                    malformed.pushKV("period", requested_period);
                    return malformed;
                }
                if (large_export) {
                    const UniValue& cursor_value =
                        params[0].find_value("cursor");
                    qulonglong first_index{0};
                    if (!cursor_value.isNull()) {
                        if (!cursor_value.isStr()) {
                            throw std::runtime_error(
                                "finance cursor is not a string");
                        }
                        bool cursor_ok{false};
                        first_index = QString::fromStdString(
                            cursor_value.get_str()).toULongLong(
                                &cursor_ok, 16);
                        if (!cursor_ok || first_index >=
                                static_cast<qulonglong>(
                                    LARGE_EXPORT_EVENTS)) {
                            throw std::runtime_error(
                                "finance cursor is outside the test corpus");
                        }
                    }
                    const qulonglong end_index = std::min(
                        first_index + qulonglong{250},
                        static_cast<qulonglong>(LARGE_EXPORT_EVENTS));
                    UniValue page_events{UniValue::VARR};
                    for (qulonglong index = first_index;
                         index < end_index; ++index) {
                        const std::string event_id =
                            QStringLiteral("%1")
                                .arg(index + 1, 64, 16,
                                     QLatin1Char('0'))
                                .toStdString();
                        UniValue event{UniValue::VOBJ};
                        event.pushKV("event_id", event_id);
                        event.pushKV("kind", "transfer");
                        event.pushKV("state", "confirmed");
                        event.pushKV("dd_income_cents", CSV_AMOUNTS.at(index % CSV_AMOUNTS.size()).first);
                        event.pushKV("dgb_cost_satoshis", CSV_AMOUNTS.at(index % CSV_AMOUNTS.size()).second);
                        event.pushKV("created_at",
                                     static_cast<int64_t>(1000 + index));
                        event.pushKV("confirmed_at",
                                     static_cast<int64_t>(1001 + index));
                        event.pushKV("funding_model", "user_paid");
                        if (index == 1) {
                            event.pushKV("kind", "recovery");
                            event.pushKV("funding_model", UniValue{});
                        }
                        event.pushKV("transaction_id",
                                     std::string(64, 'c'));
                        page_events.push_back(std::move(event));
                    }
                    const std::string next_cursor =
                        end_index < static_cast<qulonglong>(
                                        LARGE_EXPORT_EVENTS)
                        ? QStringLiteral("%1")
                              .arg(end_index, 64, 16,
                                   QLatin1Char('0'))
                              .toStdString()
                        : std::string{};
                    return finance_page_for_period(
                        finance, requested_period,
                        std::move(page_events), next_cursor);
                }
                const UniValue& selected = partial_history
                    ? finance_partial_history
                    : oracle_available ? finance : finance_without_oracle;
                return finance_for_period(selected, requested_period);
            }
            if (command == "acknowledgepaymasterproviderbackup") {
                UniValue malformed{UniValue::VOBJ};
                malformed.pushKV("acknowledged", true);
                return malformed;
            }
            if (command == "getpaymasterinfo") {
                throw std::runtime_error(
                    "injected follow-up provider refresh unavailable");
            }
            throw std::runtime_error("unexpected injected finance RPC");
        });

    QStackedWidget* operator_tabs = tab.findChild<QStackedWidget*>(
        QStringLiteral("paymasterOperatorPages"));
    QWidget* finance_page = tab.findChild<QWidget*>(
        QStringLiteral("paymasterFinancesPage"));
    QVERIFY(operator_tabs != nullptr);
    QVERIFY(finance_page != nullptr);
    for (int index = 0; index < operator_tabs->count(); ++index) {
        operator_tabs->widget(index)->setEnabled(true);
        operator_tabs->widget(index)->setProperty("paymasterPageAvailable", true);
    }
    finance_page->setEnabled(true);
    finance_page->setProperty("paymasterPageAvailable", true);

    operator_tabs->setCurrentWidget(finance_page);

    QVERIFY(commands.contains(QStringLiteral("getpaymasterfinancestatus")));

    QLabel* period_income = tab.findChild<QLabel*>(
        QStringLiteral("paymasterFinancePeriodIncome2"));
    QLabel* result_estimate = tab.findChild<QLabel*>(
        QStringLiteral("paymasterFinanceResultEstimate"));
    QLabel* user_paid_costs = tab.findChild<QLabel*>("paymasterFinance_user_paid_costs");
    QLabel* user_paid_transfers = tab.findChild<QLabel*>("paymasterFinance_user_paid_transfers");
    QLabel* income = tab.findChild<QLabel*>("paymasterFinance_income");
    QLabel* pool_dgb = tab.findChild<QLabel*>(
        QStringLiteral("paymasterFinance_dgb_available"));
    QGroupBox* history_notice = tab.findChild<QGroupBox*>(
        QStringLiteral("paymasterFinanceHistoryNotice"));
    QLabel* history_notice_text = tab.findChild<QLabel*>(
        QStringLiteral("paymasterFinanceHistoryNoticeText"));
    QTableWidget* booking_table = tab.findChild<QTableWidget*>(
        QStringLiteral("paymasterFinanceEvents"));
    QTableWidget* daily_table = tab.findChild<QTableWidget*>(
        QStringLiteral("paymasterFinanceDailyTotals"));
    QWidget* details = tab.findChild<QWidget*>(
        QStringLiteral("paymasterFinanceDetailsPanel"));
    QPushButton* details_toggle = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterFinanceDetailsToggle"));
    QGroupBox* backup_notice = tab.findChild<QGroupBox*>(
        QStringLiteral("paymasterOverviewBackupNotice"));
    QLabel* backup_provider = tab.findChild<QLabel*>(
        QStringLiteral("paymasterOverviewBackupProviderId"));
    QPushButton* backup_now = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterOverviewBackupNow"));
    QPushButton* external_backup = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterOverviewExternalBackup"));
    QPushButton* finance_refresh = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterFinanceRefresh"));
    QPushButton* finance_export = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterFinanceExport"));
    QComboBox* period = tab.findChild<QComboBox*>(
        QStringLiteral("paymasterFinancePeriod"));
    QLabel* history_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterFinanceHistoryStatus"));
    auto* selected_summary = tab.findChild<QLabel*>(QStringLiteral("paymasterFinanceSelectedSummary"));
    QVERIFY(selected_summary);
    QVERIFY(income);
    QCOMPARE(income->text(), QStringLiteral("1.25 DD"));
    QVERIFY(selected_summary->text().contains(QStringLiteral("Last 30 days")));
    auto* overview_finance = tab.findChild<QLabel*>("paymasterOverviewFinanceStatus");
    QVERIFY(overview_finance);
    // The detail page is 30d, but the overview stays explicitly all-time.
    QVERIFY(overview_finance->text().contains("All time · confirmed"));
    auto* overview_income = tab.findChild<QLabel*>("paymasterCapital_income");
    QVERIFY(overview_income);
    QVERIFY(overview_income->text().contains("2.50 DD"));
    QVERIFY(period_income != nullptr);
    QVERIFY(result_estimate != nullptr);
    QVERIFY(user_paid_costs);
    QVERIFY(user_paid_transfers);
    QVERIFY(pool_dgb != nullptr);
    QVERIFY(history_notice != nullptr);
    QVERIFY(history_notice_text != nullptr);
    QVERIFY(booking_table != nullptr);
    QVERIFY(daily_table != nullptr);
    QVERIFY(details != nullptr);
    QVERIFY(details_toggle != nullptr);
    QVERIFY(!tab.findChild<QWidget*>(QStringLiteral("paymasterFinanceBackupNotice")));
    QVERIFY(!tab.findChild<QPushButton*>(QStringLiteral("paymasterFinanceBackupNow")));
    QVERIFY(backup_notice != nullptr);
    QVERIFY(backup_provider != nullptr);
    QVERIFY(backup_now != nullptr);
    QVERIFY(external_backup != nullptr);
    QVERIFY(finance_refresh != nullptr);
    QVERIFY(finance_export != nullptr);
    QVERIFY(period != nullptr);
    QVERIFY(history_status != nullptr);
    period_control = period;
    QCOMPARE(QString::fromStdString(
                 parameters.front()[0].find_value("period").get_str()),
             QStringLiteral("30d"));
    QCOMPARE(parameters.front()[0].find_value("include_events").get_bool(),
             true);
    QCOMPARE(parameters.front()[0].find_value("limit").getInt<int>(), 250);
    QCOMPARE(period_income->text(), QStringLiteral("1.25"));
    QVERIFY(result_estimate->text().contains(QStringLiteral("USD")));
    QCOMPARE(user_paid_transfers->text(), QStringLiteral("3"));
    QCOMPARE(user_paid_costs->text(), QStringLiteral("0.0006"));
    QCOMPARE(pool_dgb->text(), QStringLiteral("5 DGB"));
    QVERIFY(history_notice->isHidden());
    QCOMPARE(booking_table->rowCount(), 1);
    QCOMPARE(booking_table->columnCount(), 6);
    QCOMPARE(daily_table->rowCount(), 1);
    QCOMPARE(daily_table->columnCount(), 5);
    QCOMPARE(daily_table->item(0, 1)->text(), QStringLiteral("0.25"));
    QCOMPARE(daily_table->item(0, 4)->text(), QStringLiteral("2"));
    QVERIFY(daily_table->item(0, 1)->textAlignment() & Qt::AlignRight);
    QVERIFY(booking_table->item(0, 3)->textAlignment() & Qt::AlignRight);
    QVERIFY(booking_table->item(0, 4)->textAlignment() & Qt::AlignRight);
    // The fixture remains hidden. Polish its ancestor hierarchy as showing
    // the real window would, before testing stylesheet changes on its tables.
    tab.ensurePolished();
    for (const auto& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
        QFile css(":/css/" + theme);
        QVERIFY(css.open(QIODevice::ReadOnly));
        tab.setStyleSheet(QString::fromUtf8(css.readAll()));
        for (auto* table : {daily_table, booking_table}) {
            table->ensurePolished();
            QCOMPARE(table->palette().color(QPalette::Base).name(),
                     theme == QLatin1String("dark") ? QStringLiteral("#09251a") : QStringLiteral("#ffffff"));
            QCOMPARE(table->palette().color(QPalette::Text).name(),
                     theme == QLatin1String("dark") ? QStringLiteral("#e4f8ec") : QStringLiteral("#163e28"));
            const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_FINANCE_SCREENSHOT");
            if (!screenshot.isEmpty()) {
                table->setRowCount(2);
                for (int column = 0; column < table->columnCount(); ++column)
                    table->setItem(1, column, table->item(0, column)->clone());
                table->resize(1050, 220);
                QVERIFY(table->grab().save(screenshot + "-" + theme + "-" + table->objectName() + ".png"));
                table->setRowCount(1);
            }
        }
    }
    finance_page->setEnabled(true);
    finance_page->setProperty("paymasterPageAvailable", true); // This finance-only fixture has no configured provider.
    QVERIFY(details->isHidden());
    details_toggle->click();
    QVERIFY(!details->isHidden());
    QVERIFY(!backup_notice->isHidden());
    QVERIFY(backup_provider->text().contains(
        QString::fromStdString(provider_id)));
    QVERIFY(!backup_provider->text().contains(QStringLiteral("…")));
    tab.setPrivacy(true);
    QVERIFY(!backup_provider->text().contains(
        QString::fromStdString(provider_id)));
    QVERIFY(backup_provider->toolTip().isEmpty());
    QVERIFY(backup_provider->accessibleName().isEmpty());
    QVERIFY(backup_provider->accessibleDescription().isEmpty());
    QVERIFY(!income->text().contains(QStringLiteral("1.25")));
    QVERIFY(booking_table->isHidden());
    QVERIFY(daily_table->isHidden());
    QVERIFY(!finance_export->isEnabled());
    tab.setPrivacy(false);
    // This isolated fixture has no configured provider, so the normal setup
    // access refresh closes the tab that the test opened manually above.
    // Reopen only that presentation surface before checking cached export.
    finance_page->setEnabled(true);
    finance_page->setProperty("paymasterPageAvailable", true);
    operator_tabs->setCurrentWidget(finance_page);

    QVERIFY(backup_provider->text().contains(
        QString::fromStdString(provider_id)));
    QVERIFY(!booking_table->isHidden());
    QVERIFY(!daily_table->isHidden());
    QTRY_VERIFY(finance_export->isEnabled());
    commands.clear();
    parameters.clear();
    period->setCurrentIndex(period->findData(QStringLiteral("today")));
    QCOMPARE(commands.value(0),
             QStringLiteral("getpaymasterfinancestatus"));
    QCOMPARE(QString::fromStdString(
                 parameters.at(0)[0].find_value("period").get_str()),
             QStringLiteral("today"));
    const auto open_backup_settings = [&] {
        auto* settings = tab.findChild<QStackedWidget*>("paymasterSettingsPages");
        auto* connection = tab.findChild<QWidget*>("paymasterManagementPage");
        QVERIFY(settings && connection);
        operator_tabs->widget(operator_tabs->indexOf(settings))->setEnabled(true);
        operator_tabs->setCurrentWidget(settings);
        settings->setCurrentWidget(connection);
        QVERIFY(connection->isAncestorOf(backup_notice));
        QVERIFY(backup_now->isEnabled());
    };
    open_backup_settings();
    QSignalSpy backup_requested(
        &tab, &DigiDollarTab::providerWalletBackupRequested);
    backup_now->click();
    QCOMPARE(backup_requested.count(), 1);
    finance_page->setEnabled(true);
    finance_page->setProperty("paymasterPageAvailable", true);
    operator_tabs->setCurrentWidget(finance_page);

    oracle_available = false;
    finance_refresh->click();
    QCOMPARE(result_estimate->text(), QStringLiteral("Estimate unavailable"));
    partial_history = true;
    finance_refresh->click();
    QVERIFY(!history_notice->isHidden());
    QVERIFY(history_notice_text->text().contains(
        QStringLiteral("Earlier Paymaster transfers may be absent")));
    QVERIFY(history_notice_text->text().contains(
        QStringLiteral("no earlier income is estimated")));
    // If the selection changes during an asynchronous request, the old
    // period must never be rendered under the new combo-box label. The first
    // result is discarded and a replacement request is issued immediately.
    partial_history = false;
    oracle_available = true;
    period->setCurrentIndex(period->findData(QStringLiteral("30d")));
    commands.clear();
    parameters.clear();
    switch_period_during_request = true;
    finance_refresh->click();
    QCOMPARE(commands.size(), 2);
    QCOMPARE(QString::fromStdString(
                 parameters.at(0)[0].find_value("period").get_str()),
             QStringLiteral("30d"));
    QCOMPARE(QString::fromStdString(
                 parameters.at(1)[0].find_value("period").get_str()),
             QStringLiteral("today"));
    QCOMPARE(period->currentData().toString(), QStringLiteral("today"));
    QCOMPARE(income->text(), QStringLiteral("0.25 DD"));
    malformed_finance = true;
    finance_refresh->click();
    QVERIFY(selected_summary->text().contains(QStringLiteral("incomplete")));
    QVERIFY(history_status->text().contains(
        QStringLiteral("incomplete"), Qt::CaseInsensitive));
    // Retain the last complete authoritative rows instead of replacing them
    // with plausible-looking zero totals from a malformed object.
    QCOMPARE(booking_table->rowCount(), 1);
    QCOMPARE(daily_table->rowCount(), 1);
    malformed_finance = false;
    const bool native_dialogs_available =
        QApplication::platformName() != QLatin1String("minimal") &&
        QApplication::platformName() != QLatin1String("offscreen");
    if (native_dialogs_available) {
        open_backup_settings();
        bool confirmation_seen{false};
        QTimer::singleShot(0, [&] {
            for (QWidget* widget : QApplication::topLevelWidgets()) {
                auto* confirmation = qobject_cast<QMessageBox*>(widget);
                if (!confirmation ||
                    confirmation->windowTitle() !=
                        QLatin1String("Acknowledge external wallet backup")) {
                    continue;
                }
                confirmation_seen = true;
                // Exercise the real confirmation: the static helper returns
                // clickedButton(), not the value supplied to done().
                QAbstractButton* yes = confirmation->button(QMessageBox::Yes);
                QVERIFY(yes != nullptr);
                yes->click();
                break;
            }
        });
        external_backup->click();
        QVERIFY(confirmation_seen);
        QVERIFY(!backup_notice->isHidden());
        QVERIFY(history_status->text().contains(
            QStringLiteral("not confirm"), Qt::CaseInsensitive));
    }

    // Technical event and transaction identifiers are intentionally absent
    // from the normal booking table and remain backend-only detail data.
    for (int column = 0; column < booking_table->columnCount(); ++column) {
        const QTableWidgetItem* item = booking_table->item(0, column);
        QVERIFY(item != nullptr);
        QVERIFY(!item->text().contains(QString(16, QLatin1Char('b'))));
        QVERIFY(!item->text().contains(QString(16, QLatin1Char('c'))));
    }

    QTemporaryDir export_directory;
    QVERIFY(export_directory.isValid());
    const QString export_filename =
        export_directory.filePath(QStringLiteral("paymaster-finance.csv"));
    tab.setPaymasterFinanceExportFilenameForTesting(export_filename);
    large_export = true;
    commands.clear();
    parameters.clear();
    bool event_loop_yielded{false};
    int writing_heartbeats{0};
    QTimer heartbeat;
    heartbeat.setInterval(1);
    QObject::connect(&heartbeat, &QTimer::timeout, [&] {
        if (history_status->text().contains(QStringLiteral("Writing complete export"))) ++writing_heartbeats;
    });
    heartbeat.start();
    QTimer::singleShot(0, &tab,
                       [&event_loop_yielded] { event_loop_yielded = true; });
    finance_export->click();
    QTRY_VERIFY_WITH_TIMEOUT(
        history_status->text().contains(
            QStringLiteral("10251 booking(s)")),
        30000);
    QVERIFY(event_loop_yielded);
    QVERIFY2(writing_heartbeats > 0, "Qt must process events during final CSV serialization and writing");
    heartbeat.stop();
    QCOMPARE(commands.count(QStringLiteral("getpaymasterfinancestatus")),
             42);
    QCOMPARE(commands.size(), static_cast<int>(parameters.size()));
    for (size_t index = 0; index < parameters.size(); ++index) {
        // Provider refreshes may legitimately be queued between export pages.
        // Only the finance calls participate in the cursor contract below.
        if (commands.at(static_cast<int>(index)) !=
            QLatin1String("getpaymasterfinancestatus")) {
            continue;
        }
        const UniValue& page_parameters = parameters.at(index);
        QVERIFY2(page_parameters.isArray() && page_parameters.size() == 1,
                 qPrintable(QStringLiteral(
                     "Finance export RPC %1 has malformed parameters")
                                .arg(index)));
        const UniValue& limit = page_parameters[0].find_value("limit");
        QVERIFY2(limit.isNum(),
                 qPrintable(QStringLiteral(
                     "Finance export RPC %1 omitted its page limit")
                                .arg(index)));
        QCOMPARE(limit.getInt<int>(), 250);
    }
    QFile export_file(export_filename);
    QVERIFY(export_file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QByteArray exported = export_file.readAll();
    QCOMPARE(exported.count('\n'),
             static_cast<int>(LARGE_EXPORT_EVENTS + 1));
    const auto rows = exported.split('\n');
    for (size_t index{0}; index < CSV_AMOUNTS.size(); ++index) {
        const auto cells = rows.at(static_cast<int>(index + 1)).split(',');
        QCOMPARE(cells.size(), 7);
        int64_t income{-1}, cost{-1};
        QVERIFY(ParseFixedPoint(cells.at(3).toStdString(), 2, &income));
        // ParseFixedPoint's 10^18 bound is below DigiByte's MAX_MONEY.
        // Validate the fixed scale, then read every satoshi as an integer.
        auto cost_digits = cells.at(4);
        QCOMPARE(cost_digits.count('.'), 1);
        const int decimal = cost_digits.indexOf('.');
        QCOMPARE(decimal, cost_digits.size() - 9);
        cost_digits.remove(decimal, 1);
        QVERIFY(ParseInt64(cost_digits.toStdString(), &cost));
        QCOMPARE(income, CSV_AMOUNTS.at(index).first);
        QCOMPARE(cost, CSV_AMOUNTS.at(index).second);
        if (index == 1) {
            QCOMPARE(cells.at(1), QByteArray{"\"Payment recovery\""});
            QCOMPARE(cells.at(5), QByteArray{"\"Recovery\""});
        }
    }
}

void PaymasterWidgetTests::paymasterFinancePaging()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* finance_page = panel->findChild<QWidget*>("paymasterFinancesPage");
    auto* refresh = panel->findChild<QPushButton*>("paymasterFinanceRefresh");
    auto* previous = panel->findChild<QPushButton*>("paymasterFinancePreviousPage");
    auto* next = panel->findChild<QPushButton*>("paymasterFinanceNextPage");
    auto* period = panel->findChild<QComboBox*>("paymasterFinancePeriod");
    auto* bookings = panel->findChild<QTableWidget*>("paymasterFinanceEvents");
    auto* status = panel->findChild<QLabel*>("paymasterFinanceHistoryStatus");
    auto* page_status = panel->findChild<QLabel*>("paymasterFinancePageStatus");
    QVERIFY(pages && finance_page && refresh && previous && next && period && bookings && status && page_status);

    enum class PageFault { NONE, DUPLICATE_IN_PAGE, DUPLICATE_PREVIOUS_PAGE };
    PageFault fault{PageFault::NONE};
    std::string provider(64, 'a');
    int revision{1};
    std::array<int, 3> event_ids{{1, 2, 3}};
    int reads{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command != "getpaymasterfinancestatus") throw std::runtime_error("unexpected finance paging RPC");
        ++reads;
        const auto& cursor = params[0].find_value("cursor");
        const size_t index = cursor.isNull() ? 0 : cursor.get_str() == "01" ? 1 : 2;
        UniValue result = FinanceTestSnapshot();
        UniValue events{UniValue::VARR};
        const auto add_event = [&](int id) {
            UniValue event = result.find_value("events")[0];
            event.pushKV("event_id", QStringLiteral("%1").arg(id, 64, 16, QLatin1Char('0')).toStdString());
            event.pushKV("dd_income_cents", id);
            if (id == 2) {
                event.pushKV("kind", "recovery");
                event.pushKV("funding_model", UniValue{});
            }
            events.push_back(std::move(event));
        };
        add_event(event_ids.at(index));
        if (index == 2 && fault != PageFault::NONE) {
            add_event(fault == PageFault::DUPLICATE_IN_PAGE ? event_ids.at(index) : event_ids.front());
        }
        result.pushKV("provider_id", provider);
        result.pushKV("revision", revision);
        result.pushKV("period", params[0].find_value("period"));
        result.pushKV("events", std::move(events));
        result.pushKV("next_cursor", index == 2 ? UniValue{} : UniValue{index == 0 ? "01" : "02"});
        return result;
    });
    // No wallet is needed for this presentation fixture. Enable only its
    // isolated finance surface, as in the existing accounting workflow test.
    finance_page->setEnabled(true);
    finance_page->setProperty("paymasterPageAvailable", true);
    pages->setCurrentWidget(finance_page);
    refresh->click();
    QCOMPARE(bookings->rowCount(), 1);
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.01"));
    next->click();
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.02"));
    QCOMPARE(bookings->item(0, 1)->text(), QStringLiteral("Payment recovery"));
    QCOMPARE(bookings->item(0, 5)->text(), QStringLiteral("Recovery"));
    QVERIFY(page_status->text().contains(QStringLiteral("Page 2")));

    fault = PageFault::DUPLICATE_IN_PAGE;
    next->click();
    QVERIFY(status->text().contains(QStringLiteral("duplicate event in one page")));
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.02"));
    fault = PageFault::DUPLICATE_PREVIOUS_PAGE;
    next->click();
    QVERIFY(status->text().contains(QStringLiteral("repeated an event across cursor pages")));
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.02"));
    fault = PageFault::NONE;
    ++revision;
    next->click();
    QVERIFY(status->text().contains(QStringLiteral("revision changed")));
    --revision;
    provider.assign(64, 'b');
    next->click();
    QVERIFY(status->text().contains(QStringLiteral("revision changed")));
    provider.assign(64, 'a');
    next->click();
    // Both failed duplicate pages contained event 3. They must not pollute
    // the accepted-page history or prevent this valid retry from succeeding.
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.03"));
    QVERIFY(page_status->text().contains(QStringLiteral("Page 3")));
    QVERIFY(!next->isEnabled());

    const int loaded_reads = reads;
    previous->click();
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.02"));
    previous->click();
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.01"));
    next->click();
    next->click();
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.03"));
    QCOMPARE(reads, loaded_reads);

    // A replacement starts a new history. Reuse an older event on its
    // second page so stale duplicate identities cannot hide behind the
    // replacement first page's independently unique event.
    ++revision;
    event_ids = {{4, 1, 3}};
    refresh->click();
    next->click();
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.01"));
    QVERIFY(page_status->text().contains(QStringLiteral("Page 2")));
    provider.assign(64, 'b');
    event_ids = {{5, 4, 3}};
    refresh->click();
    next->click();
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.04"));
    event_ids = {{6, 5, 3}};
    period->setCurrentIndex(period->findData(QStringLiteral("today")));
    next->click();
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.05"));
    QVERIFY(page_status->text().contains(QStringLiteral("Page 2")));

    panel->setWalletModel(nullptr);
    QCOMPARE(bookings->rowCount(), 0);
    panel->setEnabled(true);
    finance_page->setEnabled(true);
    finance_page->setProperty("paymasterPageAvailable", true);
    pages->setCurrentWidget(finance_page);
    event_ids = {{7, 6, 3}};
    refresh->click();
    next->click();
    QCOMPARE(bookings->item(0, 3)->text(), QStringLiteral("0.06"));
    QVERIFY(page_status->text().contains(QStringLiteral("Page 2")));
}

void PaymasterWidgetTests::paymasterClientConfirmationRequiresObservation()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-paymaster-confirmation-observation");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(mini_gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    QVERIFY(client);
    UniValue snapshot = PaymasterSessionView("MEMPOOL", "final_transaction", "MEMPOOL");
    QStringList dialogs;
    QStringList calls;
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString& title, const QString&,
                                       QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        dialogs.push_back(title);
        return QMessageBox::Ok;
    });
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        calls.push_back(QString::fromStdString(command));
        if (command == "resolvepaymastersession") return snapshot;
        throw std::runtime_error("unexpected payment mutation during observation");
    });
    form.setWalletModel(mini_gui.walletModel.get());
    const QString recipient = QString::fromStdString(
        snapshot.find_value("session").find_value("to_address").get_str());
    client->setPaymasterSessionForTesting(QStringLiteral("MEMPOOL"), QStringLiteral("final_transaction"),
        true, recipient, 3.25, QStringLiteral("MEMPOOL"));
    dialogs.clear();
    calls.clear();
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterSessionState", Qt::DirectConnection));
    QVERIFY(dialogs.isEmpty());
    QCOMPARE(calls, QStringList{QStringLiteral("resolvepaymastersession")});
    snapshot = PaymasterSessionView("CONFIRMED", "final_transaction", "MEMPOOL");
    UniValue missing = snapshot.find_value("session");
    missing.pushKV("payment_confirmed", false);
    missing.pushKV("outcome", "pending");
    missing.pushKV("status", "pending");
    missing.pushKV("confirmation_state", "unconfirmed");
    snapshot.pushKV("session", missing);
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterSessionState", Qt::DirectConnection));
    QVERIFY(dialogs.contains(QStringLiteral("Paymaster payment status unavailable")));
    QVERIFY(!dialogs.contains(QStringLiteral("Payment sent")));
    QCOMPARE(calls.size(), 2);
}

void PaymasterWidgetTests::paymasterConfirmationGuardDetectsMaterialChanges()
{
    // Core decides the payment outcome (PaymasterSessionObservation::Outcome,
    // covered by paymaster_wallet_store_tests); Qt only reads it.
    PaymasterConfirmationGuard guard;
    PaymasterConfirmationSelection incomplete;
    QVERIFY(guard.RequiresConfirmation(incomplete));
    QCOMPARE(guard.ChangedFields(incomplete), QStringList{QStringLiteral("incomplete")});
    QVERIFY(!guard.Accept(incomplete));
    QVERIFY(!guard.HasAcceptedSelection());

    PaymasterConfirmationSelection accepted;
    accepted.provider_id = QString(64, QLatin1Char('1'));
    accepted.offer_id = QString(64, QLatin1Char('2'));
    accepted.policy_hash = QString(64, QLatin1Char('3'));
    accepted.funding_model = QStringLiteral("user_paid");
    accepted.recipient = QStringLiteral("dgb1-recipient");
    accepted.authorization_commitment = QString(64, QLatin1Char('4'));
    accepted.payment_cents = 1250;
    accepted.service_fee_cents = 25;
    accepted.user_total_cents = 1275;
    accepted.expires_at = 2000000000;
    QVERIFY(guard.RequiresConfirmation(accepted));
    QCOMPARE(guard.ChangedFields(accepted),
              QStringList({QStringLiteral("provider"), QStringLiteral("offer"),
                           QStringLiteral("policy"), QStringLiteral("funding_model"),
                           QStringLiteral("recipient"), QStringLiteral("amount"),
                           QStringLiteral("service_fee"),
                           QStringLiteral("total"),
                           QStringLiteral("expiry"),
                           QStringLiteral("authorization_commitment")}));
    QVERIFY(guard.Accept(accepted));
    QVERIFY(guard.HasAcceptedSelection());
    QVERIFY(!guard.RequiresConfirmation(accepted));
    QVERIFY(guard.ChangedFields(accepted).isEmpty());

    PaymasterConfirmationSelection changed = accepted;
    changed.provider_id = QString(64, QLatin1Char('5'));
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed), QStringList{QStringLiteral("provider")});
    changed = accepted;
    changed.offer_id = QString(64, QLatin1Char('6'));
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed), QStringList{QStringLiteral("offer")});
    changed = accepted;
    changed.policy_hash = QString(64, QLatin1Char('7'));
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed), QStringList{QStringLiteral("policy")});
    changed = accepted;
    changed.funding_model = QStringLiteral("sponsored");
    changed.service_fee_cents = 0;
    changed.user_total_cents = changed.payment_cents;
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed),
             QStringList({QStringLiteral("funding_model"),
                          QStringLiteral("service_fee"),
                          QStringLiteral("total")}));
    changed = accepted;
    changed.recipient = QStringLiteral("dgb1-other");
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed), QStringList{QStringLiteral("recipient")});
    changed = accepted;
    ++changed.payment_cents;
    ++changed.user_total_cents;
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed),
             QStringList({QStringLiteral("amount"), QStringLiteral("total")}));
    changed = accepted;
    ++changed.service_fee_cents;
    ++changed.user_total_cents;
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed),
             QStringList({QStringLiteral("service_fee"), QStringLiteral("total")}));
    changed = accepted;
    ++changed.user_total_cents;
    QVERIFY(!changed.IsComplete());
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed), QStringList{QStringLiteral("incomplete")});
    changed = accepted;
    changed.funding_model = QStringLiteral("sponsored");
    QVERIFY(!changed.IsComplete());
    changed = accepted;
    ++changed.expires_at;
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed), QStringList{QStringLiteral("expiry")});
    changed = accepted;
    changed.authorization_commitment = QString(64, QLatin1Char('8'));
    QVERIFY(guard.RequiresConfirmation(changed));
    QCOMPARE(guard.ChangedFields(changed),
             QStringList{QStringLiteral("authorization_commitment")});

    guard.Reset();
    QVERIFY(!guard.HasAcceptedSelection());
    QVERIFY(guard.RequiresConfirmation(accepted));
}

void PaymasterWidgetTests::paymasterRecoveryConfirmationGuardDetectsMaterialChanges()
{
    PaymasterRecoveryConfirmationGuard guard;
    PaymasterRecoveryConfirmationSelection incomplete;
    QVERIFY(guard.RequiresConfirmation(incomplete));
    QCOMPARE(guard.ChangedFields(incomplete),
             QStringList{QStringLiteral("incomplete")});
    QVERIFY(!guard.Accept(incomplete));
    QVERIFY(!guard.HasAcceptedSelection());

    PaymasterRecoveryConfirmationSelection accepted;
    accepted.recovery_provider_id = QString(64, QLatin1Char('1'));
    accepted.privacy_profile = QStringLiteral("high");
    accepted.offer_id = QString(64, QLatin1Char('2'));
    accepted.policy_hash = QString(64, QLatin1Char('3'));
    accepted.original_commit_key = QString(64, QLatin1Char('4'));
    accepted.original_template_commitment =
        QString(64, QLatin1Char('5'));
    accepted.wallet_returns = QStringList{
        QStringLiteral("0:wallet-script-a:1000"),
        QStringLiteral("1:wallet-script-b:250")};
    accepted.authorization_commitment = QString(64, QLatin1Char('6'));
    accepted.maximum_service_fee_cents = 25;
    accepted.service_fee_cents = 20;
    accepted.network_fee_satoshis = 1500;
    accepted.expires_at = 2000000000;

    QVERIFY(guard.RequiresConfirmation(accepted));
    QCOMPARE(guard.ChangedFields(accepted),
             QStringList({QStringLiteral("recovery_provider"),
                          QStringLiteral("privacy"), QStringLiteral("offer"),
                          QStringLiteral("policy"),
                          QStringLiteral("original_commit"),
                          QStringLiteral("original_template_commitment"),
                          QStringLiteral("wallet_returns"),
                          QStringLiteral("maximum_service_fee"),
                          QStringLiteral("service_fee"),
                          QStringLiteral("network_fee"),
                          QStringLiteral("expiry"),
                          QStringLiteral("authorization_commitment")}));
    QVERIFY(guard.Accept(accepted));
    QVERIFY(guard.HasAcceptedSelection());
    QVERIFY(!guard.RequiresConfirmation(accepted));
    QVERIFY(guard.ChangedFields(accepted).isEmpty());

    const auto expect_change = [&guard, &accepted](
                                   PaymasterRecoveryConfirmationSelection changed,
                                   const QString& field) {
        QVERIFY(guard.RequiresConfirmation(changed));
        QCOMPARE(guard.ChangedFields(changed), QStringList{field});
        QVERIFY(!changed.IsComplete() || guard.HasAcceptedSelection());
        QVERIFY(!guard.RequiresConfirmation(accepted));
    };

    PaymasterRecoveryConfirmationSelection changed = accepted;
    changed.recovery_provider_id = QString(64, QLatin1Char('7'));
    expect_change(changed, QStringLiteral("recovery_provider"));
    changed = accepted;
    changed.privacy_profile = QStringLiteral("standard");
    expect_change(changed, QStringLiteral("privacy"));
    changed = accepted;
    changed.offer_id = QString(64, QLatin1Char('8'));
    expect_change(changed, QStringLiteral("offer"));
    changed = accepted;
    changed.policy_hash = QString(64, QLatin1Char('9'));
    expect_change(changed, QStringLiteral("policy"));
    changed = accepted;
    changed.original_commit_key = QString(64, QLatin1Char('a'));
    expect_change(changed, QStringLiteral("original_commit"));
    changed = accepted;
    changed.original_template_commitment = QString(64, QLatin1Char('b'));
    expect_change(changed, QStringLiteral("original_template_commitment"));
    changed = accepted;
    changed.wallet_returns[0] = QStringLiteral("0:other-wallet-script:1000");
    expect_change(changed, QStringLiteral("wallet_returns"));
    changed = accepted;
    ++changed.maximum_service_fee_cents;
    expect_change(changed, QStringLiteral("maximum_service_fee"));
    changed = accepted;
    ++changed.service_fee_cents;
    expect_change(changed, QStringLiteral("service_fee"));
    changed = accepted;
    ++changed.network_fee_satoshis;
    expect_change(changed, QStringLiteral("network_fee"));
    changed = accepted;
    ++changed.expires_at;
    expect_change(changed, QStringLiteral("expiry"));
    changed = accepted;
    changed.authorization_commitment = QString(64, QLatin1Char('c'));
    expect_change(changed, QStringLiteral("authorization_commitment"));

    guard.Reset();
    QVERIFY(!guard.HasAcceptedSelection());
    QVERIFY(guard.RequiresConfirmation(accepted));
}

void PaymasterWidgetTests::paymasterClientOfferPreviewUsesExactRpcAndPlainText()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-offers");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    QStringList commands;
    std::vector<UniValue> parameters;
    int offer_calls{0};
    bool waiting_seen{false};
    bool progress_seen{false};
    bool refresh_disabled_while_busy{false};
    bool stale_rows_cleared_before_rpc{false};
    bool duplicate_refresh_blocked{false};
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
            commands.push_back(QString::fromStdString(command));
            parameters.push_back(params);
            if (command == "getpaymasteroffers") {
                ++offer_calls;
                QLabel* status = send_widget.findChild<QLabel*>(
                    QStringLiteral("paymasterOffersStatus"));
                QPushButton* refresh = send_widget.findChild<QPushButton*>(
                    QStringLiteral("refreshPaymasterOffers"));
                QTableWidget* table = send_widget.findChild<QTableWidget*>(
                    QStringLiteral("paymasterOffers"));
                waiting_seen = status &&
                               status->property("statusKind").toString() == QStringLiteral("waiting");
                auto* icon = send_widget.findChild<QLabel*>(QStringLiteral("paymasterOfferStateIcon"));
                progress_seen = icon && !icon->isHidden() && !icon->pixmap(Qt::ReturnByValue).isNull() &&
                                refresh->text() == QStringLiteral("Checking…");
                refresh_disabled_while_busy = refresh && !refresh->isEnabled();
                stale_rows_cleared_before_rpc = table && table->rowCount() == 0;
                const int calls_before_reentry = offer_calls;
                QMetaObject::invokeMethod(
                    send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection);
                duplicate_refresh_blocked = offer_calls == calls_before_reentry;

                UniValue offers{UniValue::VARR};
                offers.push_back(PaymasterOffer(
                    "<b>Alice & Co</b>",
                    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                    "user_paid",
                    1, 325, true, 2000000000, 50, 1));
                auto sponsor = PaymasterOffer(
                    "Sponsor",
                    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
                    "sponsored",
                    0, 325, false, 2000000100);
                // Both models from one provider are distinct offer bindings.
                sponsor.pushKV("provider_id", std::string(64, 'b'));
                sponsor.pushKV("offer_id", std::string(64, 'e'));
                offers.push_back(sponsor);
                auto rejected = PaymasterOffer("<b>Fee above limit</b>", std::string(64, 'c'),
                    "user_paid", 4, 325, false, 2000000000, 100);
                rejected.pushKV("eligible", false);
                rejected.pushKV("fee_limit_reason", "percentage");
                rejected.pushKV("maximum_service_fee_bps", 100);
                rejected.pushKV("available_service_fee_cents", 100);
                offers.push_back(rejected);
                return offers;
            }
            throw std::runtime_error("unexpected Paymaster RPC");
        });
    wallet->EnsureDDWallet();
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 99), 1000);
    send_widget.setWalletModel(mini_gui.walletModel.get());
    send_widget.setAvailableDigiDollarBalanceForTesting(1000);
    commands.clear();
    parameters.clear();

    QRadioButton* paymaster = send_widget.findChild<QRadioButton*>(
        QStringLiteral("feeFundingPaymaster"));
    QLineEdit* amount = send_widget.findChild<QLineEdit*>(
        QStringLiteral("amountEdit"));
    QTableWidget* table = send_widget.findChild<QTableWidget*>(
        QStringLiteral("paymasterOffers"));
    QLabel* status = send_widget.findChild<QLabel*>(
        QStringLiteral("paymasterOffersStatus"));
    QVERIFY(paymaster != nullptr);
    QVERIFY(amount != nullptr);
    QVERIFY(table != nullptr);
    QVERIFY(status != nullptr);

    paymaster->setChecked(true);
    amount->setText(QStringLiteral("3.25"));
    table->setRowCount(1); // Must disappear before the next RPC is entered.
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));

    QCOMPARE(offer_calls, 1);
    QVERIFY(waiting_seen);
    QVERIFY(progress_seen);
    QVERIFY(refresh_disabled_while_busy);
    QVERIFY(stale_rows_cleared_before_rpc);
    QVERIFY(duplicate_refresh_blocked);
    QCOMPARE(commands, QStringList{QStringLiteral("getpaymasteroffers")});
    QCOMPARE(parameters.size(), size_t{1});
    QVERIFY(parameters.front().isArray());
    QCOMPARE(parameters.front().size(), size_t{2});
    QCOMPARE(parameters.front()[0].getInt<int64_t>(), int64_t{325});
    const UniValue& preview_options = parameters.front()[1];
    QVERIFY(preview_options.isObject());
    QVERIFY(preview_options.find_value("include_fee_rejected").isTrue());
    QCOMPARE(preview_options.find_value(
                 "subtract_paymaster_fee_from_amount").get_bool(), false);
    QCOMPARE(preview_options.find_value(
                 "maximum_paymaster_fee_cents").getInt<int64_t>(),
             int64_t{100});

    QCOMPARE(table->rowCount(), 2);
    QCOMPARE(table->item(0, 0)->text(), QStringLiteral("<b>Alice & Co</b>"));
    QCOMPARE(table->item(0, 1)->text(), QStringLiteral("Service fee in $DD"));
    QCOMPARE(table->item(0, 2)->text(),
             QStringLiteral("0.01 $DD (≈ 0.31%) · max 0.01 $DD"));
    QCOMPARE(table->item(0, 3)->text(), QStringLiteral("3.26 $DD"));
    QCOMPARE(table->item(0, 4)->text(), QStringLiteral("98.75%"));
    QVERIFY(table->item(0, 5)->text().contains(QStringLiteral("2033")));
    QVERIFY(table->item(0, 0)->toolTip().contains(QString(64, QLatin1Char('b'))));
    QCOMPARE(table->item(1, 1)->text(), QStringLiteral("Sponsored by provider"));
    QCOMPARE(table->item(1, 4)->text(),
             QStringLiteral("New provider — not enough history yet"));
    // A cached announcement is not a live capacity check, even when affordable.
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("info"));
    QCOMPARE(status->text(), QStringLiteral("Matching Paymaster offers: 2"));
    auto* updated = send_widget.findChild<QLabel*>(QStringLiteral("paymasterOffersUpdated"));
    auto* help = send_widget.findChild<QLabel*>(QStringLiteral("paymasterOfferCheckHelp"));
    QVERIFY(help && help->textFormat() == Qt::PlainText);
    auto* excluded = send_widget.findChild<QFrame*>("paymasterExcludedOffersFrame");
    auto* rejected_card = send_widget.findChild<QFrame*>("paymasterExcludedOfferCard0");
    QVERIFY(excluded && !excluded->isHidden() && rejected_card);
    QVERIFY(rejected_card->property("feeExcluded").toBool());
    QVERIFY(rejected_card->findChildren<QAbstractButton*>().isEmpty());
    QVERIFY(rejected_card->findChild<QLabel*>("paymasterExcludedOfferTitle")->text().contains("<b>Fee above limit</b>"));
    QVERIFY(rejected_card->findChild<QLabel*>("paymasterExcludedOfferReason")->text().contains("Above your 1.00% limit"));
    bool rejected_fee_seen{false};
    for (auto* label : rejected_card->findChildren<QLabel*>()) {
        QCOMPARE(label->textFormat(), Qt::PlainText);
        rejected_fee_seen |= label->text().contains("effective 1.23%");
    }
    QVERIFY(rejected_fee_seen);
    QCOMPARE(send_widget.findChild<QLabel*>("paymasterOffersSummary")->text(), QStringLiteral("2 selectable · 1 unavailable"));
    auto* client = send_widget.findChild<PaymasterSendWidget*>();
    const QString selected_offer = client->m_selectedOfferId;
    QTest::mouseClick(rejected_card, Qt::LeftButton);
    QCOMPARE(client->m_selectedOfferId, selected_offer);
    QCOMPARE(client->m_offerPreview.size(), size_t{2});
    QVERIFY(!send_widget.findChild<QRadioButton*>("paymasterOfferChoice2"));
    QVERIFY(updated && help);
    QVERIFY(updated->text().contains(QStringLiteral("List updated:")));
    QVERIFY(updated->toolTip().contains(QStringLiteral("up to 10 minutes")));
    QVERIFY(help->text().contains(QStringLiteral("Offers may become unavailable before the displayed expiry time")));
    QVERIFY(help->text().contains(QStringLiteral("Availability is checked automatically when you prepare your payment")));
    QVERIFY(!status->text().contains(QStringLiteral("List updated:")));
    QVERIFY(help->text().contains(QStringLiteral("before signing")));
    QVERIFY(help->toolTip().contains(QStringLiteral("can still fail")));
    QCOMPARE(status->accessibleDescription(), status->text());
    auto* icon = send_widget.findChild<QLabel*>(QStringLiteral("paymasterOfferStateIcon"));
    auto* animation = send_widget.findChild<QTimer*>(QStringLiteral("paymasterOfferIconTimer"));
    auto* frame = send_widget.findChild<QFrame*>(QStringLiteral("paymasterOfferCheckFrame"));
    auto* advanced = send_widget.findChild<QFrame*>(QStringLiteral("advancedPaymasterSettings"));
    auto* refresh = send_widget.findChild<QPushButton*>(QStringLiteral("refreshPaymasterOffers"));
    QVERIFY(frame && advanced && icon && animation && refresh);
    QVERIFY(advanced->isHidden());
    QVERIFY(!frame->isHidden()); // Search status is visible without expert settings.
    QCOMPARE(icon->text(), QStringLiteral("—"));
    client->m_sessionDiscoveryReady = false;
    client->updateOfferCheckControls();
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("info"));
    QCOMPARE(icon->text(), QStringLiteral("—"));
    QVERIFY(help->text().contains("Preparation remains blocked"));
    client->m_sessionDiscoveryReady = true;
    client->updateOfferCheckControls();
    QCOMPARE(icon->text(), QStringLiteral("—"));
    QVERIFY(!animation->isActive());
    QCOMPARE(icon->accessibleName(), status->text());
    QCOMPARE(refresh->text(), QStringLiteral("Refresh offers"));
    const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_OFFERS_SCREENSHOT");
    for (const QString& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
        QFile css(":/css/" + theme);
        QVERIFY(css.open(QIODevice::ReadOnly));
        send_widget.setStyleSheet(QString::fromUtf8(css.readAll()));
        for (int width : {900, 1700}) {
            send_widget.resize(width, 1100);
            send_widget.show();
            QCoreApplication::processEvents();
            QVERIFY(refresh->width() < frame->width() / 3);
            QVERIFY(status->geometry().right() < refresh->geometry().left());
            QVERIFY(icon->geometry().right() < status->geometry().left());
            QVERIFY(status->geometry().bottom() < help->geometry().top());
            QVERIFY(help->geometry().bottom() < updated->geometry().top());
            QVERIFY(status->font().pointSizeF() >= help->font().pointSizeF() + 4);
            QVERIFY(status->height() >= status->heightForWidth(status->width()));
            QVERIFY(help->height() >= help->heightForWidth(help->width()));
            QVERIFY(!help->font().bold());
            QVERIFY(!updated->font().bold());
            if (!screenshot.isEmpty()) {
                const auto* safety = send_widget.findChild<QFrame*>(QStringLiteral("paymasterClientSafetyFrame"));
                const QRect area(frame->mapTo(&send_widget, QPoint(0, 0)),
                                 QSize(frame->width(), safety->mapTo(&send_widget, QPoint(0, safety->height())).y() - frame->mapTo(&send_widget, QPoint(0, 0)).y()));
                QVERIFY(send_widget.grab(area).save(screenshot + "-" + theme + "-" + QString::number(width) + ".png"));
                auto* cards = send_widget.findChild<QFrame*>("paymasterOfferCardsFrame");
                QVERIFY(cards->grab().save(screenshot + "-cards-" + theme + "-" + QString::number(width) + ".png"));
                QVERIFY(excluded->grab().save(screenshot + "-excluded-" + theme + "-" + QString::number(width) + ".png"));
                auto* scroll = send_widget.findChild<QScrollArea*>("paymasterOfferCardsScroll");
                scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
                QVERIFY(send_widget.grab().save(screenshot + "-form-" + theme + "-" + QString::number(width) + ".png"));
            }
        }
    }
    send_widget.hide();
    client->setPrivacy(true);
    QVERIFY(!send_widget.findChild<QFrame*>("paymasterExcludedOfferCard0"));
    QVERIFY(icon->isHidden());
    QVERIFY(icon->text().isEmpty());
    QVERIFY(icon->accessibleName().isEmpty());
    QVERIFY(!updated->text().contains(QStringLiteral("List updated:")));
    QVERIFY(updated->toolTip().isEmpty());
    client->setPrivacy(false);
    QVERIFY(send_widget.findChild<QFrame*>("paymasterExcludedOfferCard0"));
    QCOMPARE(icon->text(), QStringLiteral("—"));
    QVERIFY(updated->text().contains(QStringLiteral("List updated:")));
    QVERIFY(QMetaObject::invokeMethod(send_widget.findChild<PaymasterSendWidget*>(),
                                      "expirePaymasterOfferPreview", Qt::DirectConnection));
    QVERIFY(!send_widget.findChild<QFrame*>("paymasterExcludedOfferCard0"));
    QVERIFY(excluded->isHidden());
    QCOMPARE(offer_calls, 1); // Expiry invalidates locally; it does not search or send.
    QCOMPARE(table->rowCount(), 0);
    QVERIFY(status->text().contains(QStringLiteral("expired")));
    QVERIFY(!updated->text().contains(QStringLiteral("List updated:")));
    QVERIFY(updated->toolTip().isEmpty());
    QVERIFY(refresh->isEnabled());
}

void PaymasterWidgetTests::paymasterClientOfferPreviewInvalidatesAndHandlesFailures()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-offer-states");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    int offer_response{0};
    QLineEdit* in_flight_amount{nullptr};
    bool switch_wallet_during_request{false};
    QString dialog_title;
    QString dialog_message;
    send_widget.setDialogHandlerForTesting(
        [&](QMessageBox::Icon, const QString& title, const QString& message,
            QMessageBox::StandardButtons, QMessageBox::StandardButton) {
            dialog_title = title;
            dialog_message = message;
            return QMessageBox::Ok;
        });
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue&) {
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            if (command != "getpaymasteroffers") {
                throw std::runtime_error("unexpected Paymaster RPC");
            }
            if (offer_response == 2) {
                throw std::runtime_error("preview transport failed");
            }
            if (offer_response == 3) {
                UniValue malformed{UniValue::VARR};
                UniValue offer{UniValue::VOBJ};
                offer.pushKV("display_name", "Malformed provider");
                offer.pushKV("funding_model", "user_paid");
                offer.pushKV("service_fee_cents", 2);
                // Missing payment, total, reputation, expiry and bindings.
                malformed.push_back(std::move(offer));
                return malformed;
            }
            if (offer_response == 6 || offer_response == 7) {
                UniValue rejected{UniValue::VARR};
                auto offer = PaymasterOffer("Rejected", std::string(64, 'b'),
                    "user_paid", 4, 325, false, 2000000000, 100);
                offer.pushKV("eligible", false);
                offer.pushKV("fee_limit_reason", offer_response == 6 ? "unrecognized" : "percentage");
                offer.pushKV("maximum_service_fee_bps", 100);
                offer.pushKV("available_service_fee_cents", 100);
                rejected.push_back(offer);
                if (offer_response == 7) {
                    // Every validated result must be visible, including beyond
                    // the previous five-line diagnostic limit.
                    for (int index = 1; index < 7; ++index) {
                        offer.pushKV("provider_id", std::string(64, static_cast<char>('1' + index)));
                        offer.pushKV("offer_id", std::string(64, static_cast<char>('1' + index)));
                        rejected.push_back(offer);
                    }
                }
                return rejected;
            }
            if (offer_response == 4 && in_flight_amount) {
                // Simulate a user edit while the production asynchronous RPC
                // is in flight. The returned offer is bound to the old amount
                // and must therefore remain invisible.
                in_flight_amount->setText(QStringLiteral("3.26"));
            }
            if (offer_response == 5 && switch_wallet_during_request) {
                // A late reply owned by the previously selected wallet must
                // not repopulate the reset state after a wallet switch.
                switch_wallet_during_request = false;
                send_widget.setWalletModel(nullptr);
                send_widget.setWalletModel(mini_gui.walletModel.get());
            }
            UniValue offers{UniValue::VARR};
            if (offer_response == 0 || offer_response == 4 ||
                offer_response == 5) {
                offers.push_back(PaymasterOffer(
                    "Provider",
                    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                    "user_paid",
                    2, 325, true, 2000000000));
            }
            return offers;
        });
    wallet->EnsureDDWallet();
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 99), 1000);
    send_widget.setWalletModel(mini_gui.walletModel.get());
    send_widget.setAvailableDigiDollarBalanceForTesting(1000);

    QRadioButton* paymaster = send_widget.findChild<QRadioButton*>(
        QStringLiteral("feeFundingPaymaster"));
    QRadioButton* direct_dgb = send_widget.findChild<QRadioButton*>(
        QStringLiteral("feeFundingDgb"));
    QLineEdit* amount = send_widget.findChild<QLineEdit*>(
        QStringLiteral("amountEdit"));
    QCheckBox* subtract = send_widget.findChild<QCheckBox*>(
        QStringLiteral("subtractPaymasterFeeFromAmount"));
    QSpinBox* fee_cap = send_widget.findChild<QSpinBox*>(
        QStringLiteral("paymasterFeeCap"));
    QSpinBox* attempts = send_widget.findChild<QSpinBox*>(
        QStringLiteral("paymasterMaximumAttempts"));
    QComboBox* privacy = send_widget.findChild<QComboBox*>(
        QStringLiteral("paymasterPrivacy"));
    QComboBox* selection = send_widget.findChild<QComboBox*>(
        QStringLiteral("paymasterSelection"));
    QTableWidget* table = send_widget.findChild<QTableWidget*>(
        QStringLiteral("paymasterOffers"));
    QLabel* status = send_widget.findChild<QLabel*>(
        QStringLiteral("paymasterOffersStatus"));
    QPushButton* refresh = send_widget.findChild<QPushButton*>(
        QStringLiteral("refreshPaymasterOffers"));
    QVERIFY(paymaster && direct_dgb && amount && subtract && fee_cap && attempts);
    QVERIFY(privacy && selection && table && status && refresh);
    in_flight_amount = amount;

    paymaster->setChecked(true);
    amount->setText(QStringLiteral("3.25"));
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 1);

    const auto seed_stale_row = [&] {
        table->setRowCount(1);
        table->setItem(0, 0, new QTableWidgetItem(QStringLiteral("stale")));
    };
    amount->setText(QStringLiteral("3.26"));
    QCOMPARE(table->rowCount(), 0);
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("info"));
    seed_stale_row();
    subtract->setChecked(true);
    QCOMPARE(table->rowCount(), 0);
    seed_stale_row();
    fee_cap->setValue(fee_cap->value() - 1);
    QCOMPARE(table->rowCount(), 0);
    seed_stale_row();
    privacy->setCurrentIndex(privacy->findData(QStringLiteral("high")));
    QCOMPARE(table->rowCount(), 0);
    seed_stale_row();
    selection->setCurrentIndex(
        selection->findData(QStringLiteral("privacy_weighted")));
    QCOMPARE(table->rowCount(), 0);
    privacy->setCurrentIndex(privacy->findData(QStringLiteral("standard")));
    seed_stale_row();
    attempts->setValue(2);
    QCOMPARE(table->rowCount(), 0);
    seed_stale_row();
    direct_dgb->setChecked(true);
    QCOMPARE(table->rowCount(), 0);

    paymaster->setChecked(true);
    amount->setText(QStringLiteral("3.25"));
    subtract->setChecked(false);
    offer_response = 1;
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 0);
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("info"));
    QVERIFY(status->text().contains(QStringLiteral("No matching public Paymaster offer currently listed.")));
    QCOMPARE(refresh->text(), QStringLiteral("Check again"));
    QVERIFY(!send_widget.findChild<QTimer*>(QStringLiteral("paymasterOfferIconTimer"))->isActive());

    offer_response = 2;
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 0);
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("error"));
    QVERIFY(refresh->isEnabled());
    QCOMPARE(dialog_title, QStringLiteral("Paymaster offers unavailable"));
    QCOMPARE(dialog_message, QStringLiteral("preview transport failed"));
    QCOMPARE(refresh->text(), QStringLiteral("Try again"));
    QVERIFY(!send_widget.findChild<QTimer*>(QStringLiteral("paymasterOfferIconTimer"))->isActive());

    offer_response = 3;
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 0);
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("error"));
    QVERIFY(status->text().contains(QStringLiteral("malformed")));
    QCOMPARE(dialog_title, QStringLiteral("Paymaster offers unavailable"));
    QVERIFY(dialog_message.contains(QStringLiteral("invalid Paymaster offer preview")));

    offer_response = 6;
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 0);
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("error"));
    offer_response = 7;
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 0);
    QVERIFY(status->text().contains("currently unavailable"));
    QVERIFY(send_widget.findChild<QLabel*>("paymasterExcludedOfferReason")->text().contains("Above your 1.00% limit"));
    QCOMPARE(send_widget.findChild<QWidget*>("paymasterExcludedOfferCards")->layout()->count(), 7);
    QVERIFY(!send_widget.findChild<QFrame*>("paymasterOfferCardsFrame")->isHidden());
    QVERIFY(send_widget.findChild<QWidget*>("paymasterSelectableOffers")->isHidden());
    QCOMPARE(send_widget.findChild<QLabel*>("paymasterOffersSummary")->text(), QStringLiteral("0 selectable · 7 unavailable"));
    QVERIFY(!send_widget.findChild<QRadioButton*>("paymasterOfferChoice0"));
    QVERIFY(send_widget.findChild<QTimer*>("paymasterOfferExpiryTimer")->isActive());

    offer_response = 4;
    amount->setText(QStringLiteral("3.25"));
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(amount->text(), QStringLiteral("3.26"));
    QCOMPARE(table->rowCount(), 0);
    QCOMPARE(status->property("statusKind").toString(),
             QStringLiteral("info"));
    QVERIFY(!send_widget.findChild<QFrame*>("paymasterExcludedOfferCard0"));
    QVERIFY(status->text().contains(QStringLiteral("inputs changed"),
                                    Qt::CaseInsensitive));
    QVERIFY(refresh->isEnabled());

    offer_response = 5;
    switch_wallet_during_request = true;
    amount->setText(QStringLiteral("3.25"));
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 0);
    QVERIFY(!refresh->isEnabled()); // The new wallet's balance is still unknown.
    QTRY_VERIFY(refresh->isEnabled()); // Its own balance read enables discovery.
    QCOMPARE(table->rowCount(), 0); // The old-wallet preview remains discarded.

    offer_response = 0;
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 1);

    seed_stale_row();
    send_widget.setWalletModel(nullptr);
    QCOMPARE(table->rowCount(), 0);
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("info"));
    QVERIFY(!refresh->isEnabled());

    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [](const std::string& command, const UniValue&) {
            if (command != "getpaymasterclientsafetystatus") {
                throw std::runtime_error("unexpected client-safety RPC");
            }
            UniValue malformed{UniValue::VOBJ};
            malformed.pushKV("configured", true);
            malformed.pushKV("policy", UniValue{UniValue::VOBJ});
            return malformed;
        });
    send_widget.setWalletModel(mini_gui.walletModel.get());
    QLabel* client_safety = send_widget.findChild<QLabel*>(
        QStringLiteral("sendPaymasterClientSafetyStatus"));
    QVERIFY(client_safety != nullptr);
    QVERIFY(client_safety->toolTip().contains(
        QStringLiteral("incomplete Paymaster client-safety status")));
}

void PaymasterWidgetTests::paymasterClientAuthorizationIsTwoStageAndFailClosed()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-authorization");
    const SecureString passphrase{"qt-paymaster-client-authorization"};
    QVERIFY(wallet->EncryptWallet(passphrase));
    QVERIFY(wallet->IsLocked());
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    bool unlock_succeeded{false};
    QObject::connect(mini_gui.walletModel.get(), &WalletModel::requireUnlock,
                     [&] {
                         unlock_succeeded =
                             mini_gui.walletModel->setWalletLocked(
                                 false, passphrase);
                     });

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    QMessageBox::StandardButton authorization_answer{QMessageBox::Cancel};
    QStringList dialog_titles;
    std::vector<bool> wallet_locked_during_dialog;
    send_widget.setDialogHandlerForTesting(
        [&](QMessageBox::Icon, const QString& title, const QString&,
            QMessageBox::StandardButtons, QMessageBox::StandardButton) {
            dialog_titles.push_back(title);
            wallet_locked_during_dialog.push_back(wallet->IsLocked());
            return title == QStringLiteral("Confirm exact Paymaster authorization")
                ? authorization_answer
                : QMessageBox::Ok;
        });

    std::vector<UniValue> send_parameters;
    int send_calls{0};
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            if (command == "resolvepaymastersession") {
                if (params[1].get_str() == "abandon_unsigned") {
                    auto result = PaymasterSessionView("FAILED", "none", "REJECTED");
                    result.pushKV("requires_attention", false);
                    result.pushKV("unsigned_closed", true);
                    return result;
                }
                return PaymasterSessionView(
                    "AWAITING_USER_SIGNATURE", "none", "QUOTED");
            }
            if (command != "senddigidollar") {
                throw std::runtime_error("unexpected Paymaster RPC");
            }
            ++send_calls;
            send_parameters.push_back(params);
            if (send_calls <= 2) {
                return PaymasterAuthorizationResult(
                    true, std::string(64, 'c'),
                    "AWAITING_USER_SIGNATURE", "none");
            }
            return PaymasterAuthorizationResult(
                false, std::string(64, 'f'),
                "PENDING_PROVIDER", "user_psbt");
        });
    send_widget.setWalletModel(mini_gui.walletModel.get());
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterSessionForTesting(
        QStringLiteral("AWAITING_USER_SIGNATURE"), QStringLiteral("none"),
        true, QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, QStringLiteral("QUOTED"), QString{},
        {QStringLiteral("refresh"), QStringLiteral("resume")}, true);

    QPushButton* primary = send_widget.findChild<QPushButton*>(
        QStringLiteral("paymasterSessionPrimaryAction"));
    QLabel* state = send_widget.findChild<QLabel*>(
        QStringLiteral("paymasterSessionState"));
    QVERIFY(primary != nullptr);
    QVERIFY(state != nullptr);
    QCOMPARE(primary->text(), QStringLiteral("Review exact offer"));

    primary->click();
    QCOMPARE(send_calls, 1);
    QVERIFY(state->text().contains(QStringLiteral("canceled")));
    QCOMPARE(send_parameters.at(0)[5].get_str(), std::string{"cents"});
    const UniValue& canceled_options = send_parameters.at(0)[6];
    QCOMPARE(canceled_options.find_value("prepare_only").get_bool(), true);
    QVERIFY(canceled_options.find_value("authorization_commitment").isNull());

    authorization_answer = QMessageBox::Yes;
    // A new explicit order is needed after cancellation; the old quote cannot
    // silently be resumed and signed.
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterSessionForTesting(
        QStringLiteral("AWAITING_USER_SIGNATURE"), QStringLiteral("none"),
        true, QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, QStringLiteral("QUOTED"), QString{},
        {QStringLiteral("refresh"), QStringLiteral("resume")}, true);
    QCOMPARE(primary->text(), QStringLiteral("Review exact offer"));
    primary->click();
    QCOMPARE(send_calls, 3);
    const UniValue& reviewed_options = send_parameters.at(1)[6];
    const UniValue& authorized_options = send_parameters.at(2)[6];
    QCOMPARE(reviewed_options.find_value("prepare_only").get_bool(), true);
    QVERIFY(reviewed_options.find_value("authorization_commitment").isNull());
    QVERIFY(authorized_options.find_value("prepare_only").isNull());
    QCOMPARE(QString::fromStdString(
                 authorized_options.find_value("authorization_commitment").get_str()),
             QString(64, QLatin1Char('c')));
    QCOMPARE(QString::fromStdString(
                 authorized_options.find_value("selection").get_str()),
             QStringLiteral("lowest_total_cost"));
    QCOMPARE(QString::fromStdString(
                 authorized_options.find_value("privacy").get_str()),
             QStringLiteral("standard"));
    QVERIFY(state->text().contains(
        QStringLiteral("authorization blocked: commitment changed or missing")));
    QCOMPARE(dialog_titles.count(
                 QStringLiteral("Confirm exact Paymaster authorization")), 2);
    QVERIFY(dialog_titles.contains(QStringLiteral("Paymaster authorization blocked")));
    QVERIFY(unlock_succeeded);
    QVERIFY(!wallet_locked_during_dialog.empty());
    QVERIFY(std::all_of(wallet_locked_during_dialog.begin(),
                        wallet_locked_during_dialog.end(),
                        [](bool locked) { return locked; }));
    QVERIFY(wallet->IsLocked());
}

void PaymasterWidgetTests::paymasterClientLiveSendProgressesAcrossAsyncPhases_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* outcome : {"cancel_review", "empty_preview", "authorized", "completed", "stop", "rpc_error", "endpoint_unreachable", "transport_signed_refresh", "session_disappeared", "quote_expires", "wallet_close", "auto_cancel", "auto_prepare", "privacy_prepare", "review_wallet_switch", "unlock_wallet_switch", "review_changed_controls"}) {
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
    }
}

void PaymasterWidgetTests::paymasterClientLiveSendProgressesAcrossAsyncPhases()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-paymaster-live-send");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    auto* client = send_widget.findChild<PaymasterSendWidget*>();
    QVERIFY(client);
    QSignalSpy history_changed(mini_gui.walletModel.get(), &WalletModel::digiDollarChanged);
    const bool approves = outcome == QStringLiteral("authorized") || outcome == QStringLiteral("completed") || outcome == QStringLiteral("review_changed_controls") || outcome == QStringLiteral("unlock_wallet_switch");
    const SecureString passphrase{"qt-paymaster-unlock-switch"};
    if (outcome == QStringLiteral("unlock_wallet_switch")) {
        QVERIFY(wallet->EncryptWallet(passphrase));
        QObject::connect(mini_gui.walletModel.get(), &WalletModel::requireUnlock, &send_widget, [&] {
            QVERIFY(mini_gui.walletModel->setWalletLocked(false, passphrase));
            send_widget.setWalletModel(nullptr);
            send_widget.setWalletModel(mini_gui.walletModel.get());
        });
    }
    int reviews{0};
    QString failure_title;
    QString failure_message;
    send_widget.setDialogHandlerForTesting(
        [&](QMessageBox::Icon, const QString& title, const QString& message,
            QMessageBox::StandardButtons, QMessageBox::StandardButton) {
            if (title == QStringLiteral("Confirm exact Paymaster authorization")) {
                ++reviews;
                if (outcome == QStringLiteral("review_wallet_switch")) {
                    // Close and reopen the same model while the old approval
                    // dialog is still returning. Pointer equality is insufficient.
                    send_widget.setWalletModel(nullptr);
                    send_widget.setWalletModel(mini_gui.walletModel.get());
                    return QMessageBox::Yes;
                }
                if (outcome == QStringLiteral("review_changed_controls")) {
                    send_widget.findChild<QComboBox*>(QStringLiteral("paymasterFeeMode"))->setCurrentIndex(0);
                }
                return approves ? QMessageBox::Yes : QMessageBox::Cancel;
            }
            failure_title = title;
            failure_message = message;
            return QMessageBox::Yes;
        });
    std::vector<UniValue> sends;
    QString request_id;
    int refreshes{0};
    bool canceled{false};
    bool offer_available = outcome != QStringLiteral("empty_preview");
    client->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
            if (command == "getpaymasteroffers") return offer_available ? PaymasterPublicOffers() : UniValue{UniValue::VARR};
            if (command == "listdigidollarsendsessions") {
                return EmptyPaymasterSessionList();
            }
            if (command == "resolvepaymastersession") {
                ++refreshes;
                if (outcome == QStringLiteral("session_disappeared")) {
                    throw std::runtime_error("PAYMASTER_SESSION_NOT_FOUND: Paymaster session not found");
                }
                auto result = sends.size() >= 5 ? PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED") : PaymasterSessionView("CREATED", "none", "", false);
                if (outcome == QLatin1String("transport_signed_refresh"))
                    result = PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
                if (outcome == QStringLiteral("quote_expires") && sends.size() >= 4) {
                    result = PaymasterSessionView("FAILED", "none", "REJECTED");
                    result.pushKV("requires_attention", false);
                    result.pushKV("unsigned_closed", true);
                    // Core retains the historical inputs even after releasing
                    // reservations; requires_attention proves none remain live.
                    UniValue session = result.find_value("session");
                    UniValue inputs{UniValue::VARR};
                    UniValue input{UniValue::VOBJ};
                    input.pushKV("txid", std::string(64, 'a'));
                    input.pushKV("vout", 1);
                    inputs.push_back(input);
                    session.pushKV("reserved_user_inputs", inputs);
                    session.pushKV("provider_attempts", 1);
                    result.pushKV("session", session);
                }
                if (params[1].get_str() == "abandon_unsigned") canceled = true;
                if (canceled) {
                    result = PaymasterSessionView("FAILED", "none", "REJECTED");
                    result.pushKV("requires_attention", false);
                    result.pushKV("unsigned_closed", true);
                }
                UniValue session = result.find_value("session");
                session.pushKV("request_id", request_id.toStdString());
                result.pushKV("session", session);
                return result;
            }
            if (command != "senddigidollar") throw std::runtime_error("unexpected live-send RPC");
            sends.push_back(params);
            request_id = QString::fromStdString(params[6].find_value("request_id").get_str());
            if ((outcome == QStringLiteral("rpc_error") || outcome == QStringLiteral("endpoint_unreachable") || outcome == QStringLiteral("transport_signed_refresh") || outcome == QStringLiteral("session_disappeared")) && sends.size() == 2) {
                const char* code = outcome == QStringLiteral("endpoint_unreachable") ? "PAYMASTER_PROXY_OR_ENDPOINT_UNREACHABLE" : "PAYMASTER_DIRECT_CONNECTION_FAILED";
                UniValue error{UniValue::VOBJ};
                error.pushKV("code", -4);
                error.pushKV("message", code);
                UniValue data{UniValue::VOBJ};
                data.pushKV("paymaster_code", code);
                data.pushKV("disposition", "reconcile");
                error.pushKV("data", std::move(data));
                throw error;
            }
            if (outcome == QStringLiteral("quote_expires") && sends.size() == 4) {
                throw std::runtime_error("PAYMASTER_NO_ELIGIBLE_OFFER");
            }
            const size_t phase = sends.size();
            auto result = PaymasterAuthorizationResult(
                phase == 4, phase >= 4 ? std::string(64, 'c') : "",
                phase == 1 ? "CREATED" : phase == 2 ? "INPUTS_RESERVED" :
                                     phase <= 4     ? "AWAITING_USER_SIGNATURE" :
                                     phase == 5     ? "PENDING_PROVIDER" :
                                                      "MEMPOOL",
                phase < 5 ? "none" : phase == 5 ? "user_psbt" :
                                                  "final_transaction");
            result.pushKV("request_id", request_id.toStdString());
            if (phase == 1) {
                result.pushKV("connection_pending", true);
                UniValue transport{UniValue::VOBJ};
                transport.pushKV("state", "connecting");
                result.pushKV("transport", transport);
            }
            if (phase == 6) {
                result.pushKV("txid", std::string(64, 'e'));
                result.pushKV("broadcast_state", "accepted_mempool");
                if (outcome == QStringLiteral("completed")) {
                    result.pushKV("session_state", "CONFIRMED");
                    result.pushKV("broadcast_state", "confirmed");
                    result.pushKV("confirmation_state", "payment_confirmed");
                    result.pushKV("payment_confirmed", true);
                    result.pushKV("outcome", "paid");
                    result.pushKV("status", "success");
                    result.pushKV("result_status", "final_committed");
                    result.pushKV("result_sequence", 1);
                    result.pushKV("final", true);
                }
            }
            // Match the real send RPC: artifact classification is supplied by
            // the authoritative refresh envelope, not the initial send reply.
            UniValue wire_result{UniValue::VOBJ};
            for (const auto& key : result.getKeys()) {
                if (key != "artifact" && !(phase == 3 && key == "authorization_required")) {
                    wire_result.pushKV(key, result.find_value(key));
                }
            }
            return wire_result;
        });
    send_widget.setWalletModel(mini_gui.walletModel.get());
    auto* mode = send_widget.findChild<QComboBox*>(QStringLiteral("paymasterFeeMode"));
    QVERIFY(mode);
    const bool automatic = outcome == QStringLiteral("auto_cancel");
    std::vector<COutPoint> delayed_fee_coins;
    if (outcome == QStringLiteral("auto_prepare")) {
        {
            LOCK(wallet->cs_wallet);
            for (const auto& coin : wallet::AvailableCoins(*wallet).All()) delayed_fee_coins.push_back(coin.outpoint);
        }
        for (const auto& outpoint : delayed_fee_coins) QVERIFY(mini_gui.walletModel->wallet().lockCoin(outpoint, false));
        mini_gui.walletModel->updateTransaction();
        DigiDollarTest::SyncDGBBalance(*mini_gui.walletModel);
        QVERIFY(mini_gui.walletModel->getSpendableDGBBalance().has_value());
        QCOMPARE(*mini_gui.walletModel->getSpendableDGBBalance(), CAmount{0});
    }
    if (automatic) {
        mini_gui.walletModel->pollBalanceChanged();
        QTRY_VERIFY(mini_gui.walletModel->getSpendableDGBBalance() && *mini_gui.walletModel->getSpendableDGBBalance() > 0);
    }
    mode->setCurrentIndex(mode->findData(automatic || outcome == QStringLiteral("auto_prepare") ? QStringLiteral("auto") : QStringLiteral("paymaster")));
    QCOMPARE(send_widget.findChild<QPushButton*>(QStringLiteral("sendButton"))->text(),
             QStringLiteral("Send payment"));
    send_widget.findChild<QLineEdit*>("addressEdit")->setText(QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"));
    send_widget.findChild<QLineEdit*>("amountEdit")->setText(QStringLiteral("3.25"));
    send_widget.setAvailableDigiDollarBalanceForTesting(1000);
    if (outcome == QStringLiteral("empty_preview")) {
        QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
        QCOMPARE(send_widget.findChild<QTableWidget*>("paymasterOffers")->rowCount(), 0);
        QVERIFY(send_widget.findChild<QLabel*>("paymasterOffersStatus")->text().contains("No matching public Paymaster offer"));
        auto* prepare = send_widget.findChild<QPushButton*>("sendButton");
        QVERIFY(!prepare->isEnabled());
        QVERIFY(prepare->toolTip().contains("Wait for a current Paymaster offer"));
        client->send(QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"), 325);
        QVERIFY(sends.empty()); // Empty preview cannot prepare, reserve or sign.
        offer_available = true;
    }
    if (!automatic) {
        QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
        QVERIFY(client->hasCurrentPaymasterOffer());
        QVERIFY(send_widget.findChild<QPushButton*>("sendButton")->isEnabled());
    }
    if (outcome == QStringLiteral("privacy_prepare")) client->setPrivacy(true);
    // Fail promptly if preparation still opens the old redundant confirmation.
    bool redundant_dialog{false};
    bool automatic_dialog{false};
    QTimer::singleShot(0, &send_widget, [&redundant_dialog, &automatic_dialog] {
        for (QWidget* widget : QApplication::topLevelWidgets()) {
            if (widget->objectName() == QStringLiteral("paymasterOfferRequestConfirmation")) {
                redundant_dialog = true;
                if (auto* dialog = qobject_cast<QDialog*>(widget)) dialog->done(QMessageBox::Cancel);
            } else if (widget->objectName() == QStringLiteral("digiDollarSendConfirmation")) {
                automatic_dialog = true;
                if (auto* dialog = qobject_cast<QDialog*>(widget)) dialog->done(QMessageBox::Cancel);
            }
        }
    });
    client->send(QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"), 325);
    QCoreApplication::processEvents();
    QVERIFY(!redundant_dialog);
    if (automatic || outcome == QStringLiteral("privacy_prepare")) {
        QCOMPARE(automatic_dialog, automatic);
        QVERIFY(sends.empty());
        QCOMPARE(reviews, 0);
        return;
    }
    QVERIFY(!automatic_dialog);
    QCOMPARE(sends.size(), size_t{1});
    if (outcome == QStringLiteral("auto_prepare")) {
        QCOMPARE(sends[0][6].find_value("fee_mode").get_str(), std::string{"paymaster"});
        // Newly available DGB cannot switch this request to direct spending.
        for (const auto& outpoint : delayed_fee_coins) QVERIFY(mini_gui.walletModel->wallet().unlockCoin(outpoint));
        mini_gui.walletModel->updateTransaction();
        DigiDollarTest::SyncDGBBalance(*mini_gui.walletModel);
        QTRY_VERIFY(mini_gui.walletModel->getSpendableDGBBalance() && *mini_gui.walletModel->getSpendableDGBBalance() > 0);
    }
    auto* next_step = send_widget.findChild<QLabel*>(QStringLiteral("paymasterSessionNextStep"));
    QVERIFY(next_step);
    QVERIFY(next_step->text().contains(QStringLiteral("Provider found")));
    QVERIFY(next_step->text().contains(QStringLiteral("automatically")));
    QVERIFY(next_step->text().contains(QStringLiteral("no refresh")));
    const auto poll = [&] { return QMetaObject::invokeMethod(client, "pollPaymasterSession", Qt::DirectConnection); };
    if (outcome == QStringLiteral("stop") || outcome == QStringLiteral("wallet_close")) {
        if (outcome == QStringLiteral("stop")) {
            QVERIFY(QMetaObject::invokeMethod(client, "cancelPaymasterQuote", Qt::DirectConnection));
        } else {
            send_widget.setWalletModel(nullptr);
        }
        QVERIFY(poll());
        QCOMPARE(sends.size(), size_t{1});
        return;
    }
    QVERIFY(poll());
    QCOMPARE(sends.size(), size_t{2});
    QCOMPARE(sends[1].write(), sends[0].write());
    if (outcome == QStringLiteral("session_disappeared")) {
        QCOMPARE(reviews, 0);
        QCOMPARE(refreshes, 1);
        QVERIFY(!canceled);
        QVERIFY(send_widget.findChild<QLineEdit*>("addressEdit")->isReadOnly());
        QVERIFY(send_widget.findChild<QLabel*>("paymasterTransferNotice")->text().contains("saved status could not be verified"));
        QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterSessionState", Qt::DirectConnection));
        QCOMPARE(refreshes, 2);
        QCOMPARE(sends.size(), size_t{2});
        return;
    }
    if (outcome == QStringLiteral("transport_signed_refresh")) {
        QCOMPARE(refreshes, 1);
        QVERIFY(!canceled); // Stale local prepare-only state cannot override Core's signed artifact.
        QCOMPARE(client->m_send.view().artifact, QStringLiteral("user_psbt"));
        QVERIFY(send_widget.findChild<QLineEdit*>("addressEdit")->isReadOnly());
        QVERIFY(poll());
        QCOMPARE(refreshes, 2);
        QCOMPARE(sends.size(), size_t{2});
        QCOMPARE(reviews, 0);
        QVERIFY(!canceled);
        return;
    }
    if (outcome == QStringLiteral("rpc_error") || outcome == QStringLiteral("endpoint_unreachable")) {
        QVERIFY(poll());
        QCOMPARE(sends.size(), size_t{2});
        QCOMPARE(reviews, 0);
        QCOMPARE(refreshes, 3); // Refresh, one cancellation, durable outcome read-back.
        QVERIFY(failure_title.isEmpty());
        QVERIFY(failure_message.isEmpty());
        QVERIFY(send_widget.findChild<QLabel*>("paymasterTransferNotice")->text().contains("No payment was sent"));
        QVERIFY(!send_widget.findChild<QLineEdit*>("addressEdit")->isReadOnly());
        QVERIFY(sends.back()[6].find_value("prepare_only").isTrue());
        QVERIFY(sends.back()[6].find_value("authorization_commitment").isNull());
        return;
    }
    QCOMPARE(refreshes, 0);
    QVERIFY(poll());
    QCOMPARE(sends.size(), size_t{3});
    QCOMPARE(reviews, 0);
    QVERIFY(next_step->text().contains(QStringLiteral("Waiting for the provider's exact offer")));
    auto* primary = send_widget.findChild<QPushButton*>(QStringLiteral("paymasterSessionPrimaryAction"));
    QCOMPARE(primary->text(), QStringLiteral("Preparing payment…"));
    QVERIFY(!primary->isEnabled());
    QVERIFY(poll());
    if (outcome == QStringLiteral("quote_expires")) {
        QCOMPARE(reviews, 0);
        QCOMPARE(refreshes, 1);
        QVERIFY(send_widget.findChild<QFrame*>("paymasterSessionFrame")->isHidden());
        QVERIFY(send_widget.findChild<QLabel*>("paymasterTransferNotice")->text().contains("No payment was sent"));
        QVERIFY(!send_widget.findChild<QLineEdit*>(QStringLiteral("addressEdit"))->isReadOnly());
        QCOMPARE(sends.size(), size_t{4});
        return;
    }
    QCOMPARE(reviews, 1);
    if (outcome == QStringLiteral("review_wallet_switch") || outcome == QStringLiteral("unlock_wallet_switch")) {
        QCOMPARE(sends.size(), size_t{4});
        QCOMPARE(send_widget.findChild<QLabel*>(QStringLiteral("paymasterSessionState"))->text(), QStringLiteral("No active session"));
        QVERIFY(!client->isBusy());
        return;
    }
    for (size_t i = 1; i < 4; ++i)
        QCOMPARE(sends[i].write(), sends[0].write());
    for (size_t i = 0; i < 4; ++i) {
        QVERIFY(sends[i][6].find_value("prepare_only").isTrue());
        QVERIFY(sends[i][6].find_value("authorization_commitment").isNull());
        QVERIFY(sends[i][6].find_value("retry_transport").isNull());
    }
    if (approves) {
        QCOMPARE(history_changed.count(), 0); // Authorization alone is not a payment.
        QCOMPARE(sends.size(), size_t{5});
        QCOMPARE(sends[4][6].find_value("fee_mode").get_str(), std::string{"paymaster"});
        QCOMPARE(sends[4][6].find_value("maximum_paymaster_fee_cents").write(), sends[0][6].find_value("maximum_paymaster_fee_cents").write());
        QCOMPARE(sends[4][6].find_value("authorization_commitment").get_str(), std::string(64, 'c'));
        QVERIFY(poll());
        QCOMPARE(sends.size(), size_t{6});
        QCOMPARE(sends[5].write(), sends[4].write());
        QVERIFY2(history_changed.count() == 1, qPrintable(failure_message)); // Accepted transactions appear before confirmation.
        QVERIFY(poll()); // After submission, observe only; never repeat the send.
        QCOMPARE(sends.size(), size_t{6});
        QCOMPARE(history_changed.count(), 1);
    } else {
        QCOMPARE(sends.size(), size_t{4});
        QVERIFY(!send_widget.findChild<QLineEdit*>("addressEdit")->isReadOnly());
        QVERIFY(poll()); // Canceling the exact review must end active continuation.
        QCOMPARE(sends.size(), size_t{4});
    }
}

void PaymasterWidgetTests::paymasterClientSessionActionMatrix_data()
{
    QTest::addColumn<QString>("state");
    QTest::addColumn<QString>("artifact");
    QTest::addColumn<QString>("attempt_state");
    QTest::addColumn<QString>("pending_phase");
    QTest::addColumn<QStringList>("allowed_actions");
    QTest::addColumn<QString>("primary_text");
    QTest::addColumn<bool>("retry_visible");
    QTest::addColumn<bool>("fallback_visible");
    QTest::addColumn<bool>("recover_visible");
    QTest::addColumn<bool>("abandon_visible");
    QTest::addColumn<bool>("more_visible");

    QTest::newRow("created-unsigned")
        << QStringLiteral("CREATED") << QStringLiteral("none") << QString{}
        << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("resume"),
                       QStringLiteral("abandon_unsigned")}
        << QStringLiteral("Resume preparation")
        << false << false << false << true << false;
    QTest::newRow("created-core-allows-refresh-only")
        << QStringLiteral("CREATED") << QStringLiteral("none") << QString{}
        << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh")}
        << QStringLiteral("Check current status")
        << false << false << false << false << false;
    QTest::newRow("awaiting-unlock-unsigned")
        << QStringLiteral("AWAITING_WALLET_UNLOCK") << QStringLiteral("none")
        << QStringLiteral("CANDIDATE") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("resume"),
                       QStringLiteral("fallback"),
                       QStringLiteral("abandon_unsigned")}
        << QStringLiteral("Unlock and continue")
        << false << true << false << true << true;
    QTest::newRow("exact-offer-review")
        << QStringLiteral("AWAITING_USER_SIGNATURE") << QStringLiteral("none")
        << QStringLiteral("QUOTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("resume"),
                       QStringLiteral("fallback"),
                       QStringLiteral("abandon_unsigned")}
        << QStringLiteral("Review exact offer")
        << false << true << false << true << true;
    QTest::newRow("authorized-signed")
        << QStringLiteral("AUTHORIZED") << QStringLiteral("user_psbt")
        << QStringLiteral("QUOTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same"),
                       QStringLiteral("cancel_to_self")}
        << QStringLiteral("Check current status")
        << true << false << true << false << true;
    QTest::newRow("provider-offline-signature-still-local")
        << QStringLiteral("PENDING_PROVIDER") << QStringLiteral("user_psbt")
        << QStringLiteral("USER_SIGNED") << QStringLiteral("CLIENT_SIGNATURE_LOCAL")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same"),
                       QStringLiteral("abandon_unsigned")}
        << QStringLiteral("Cancel payment…")
        << true << false << false << false << true;
    QTest::newRow("restored-local-signature-no-safe-cancel")
        << QStringLiteral("PENDING_PROVIDER") << QStringLiteral("user_psbt")
        << QStringLiteral("USER_SIGNED") << QStringLiteral("CLIENT_SIGNATURE_LOCAL")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("cancel_to_self")}
        << QStringLiteral("Check current status")
        << false << false << true << false << false;
    QTest::newRow("provider-pending-signed")
        << QStringLiteral("PENDING_PROVIDER") << QStringLiteral("user_psbt")
        << QStringLiteral("SUBMITTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same"),
                       QStringLiteral("cancel_to_self")}
        << QStringLiteral("Check current status")
        << true << false << true << false << true;
    QTest::newRow("mempool-final")
        << QStringLiteral("MEMPOOL") << QStringLiteral("final_transaction")
        << QStringLiteral("SUBMITTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same"),
                       QStringLiteral("cancel_to_self")}
        << QStringLiteral("Check current status")
        << true << false << true << false << true;
    QTest::newRow("failed-unsigned")
        << QStringLiteral("FAILED") << QStringLiteral("none")
        << QStringLiteral("REJECTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"),
                       QStringLiteral("abandon_unsigned")}
        << QStringLiteral("Check current status")
        << false << false << false << true << false;
    QTest::newRow("failed-signed")
        << QStringLiteral("FAILED") << QStringLiteral("user_psbt")
        << QStringLiteral("SUBMITTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same"),
                       QStringLiteral("cancel_to_self")}
        << QStringLiteral("Cancel payment and return funds…")
        << true << false << false << false << true;
    QTest::newRow("failed-signed-core-denies-recovery")
        << QStringLiteral("FAILED") << QStringLiteral("user_psbt")
        << QStringLiteral("SUBMITTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same")}
        << QStringLiteral("Check current status")
        << true << false << false << false << true;
    QTest::newRow("conflicted-final")
        << QStringLiteral("CONFLICTED") << QStringLiteral("final_transaction")
        << QStringLiteral("SUBMITTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same"),
                       QStringLiteral("cancel_to_self")}
        << QStringLiteral("Cancel payment and return funds…")
        << true << false << false << false << true;
    QTest::newRow("contradictory-unsigned-provider-pending")
        << QStringLiteral("PENDING_PROVIDER") << QStringLiteral("none")
        << QStringLiteral("SUBMITTED") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh")}
        << QStringLiteral("Check current status")
        << false << false << false << false << false;
    QTest::newRow("mempool-fee-replacement")
        << QStringLiteral("MEMPOOL") << QStringLiteral("final_transaction")
        << QStringLiteral("MEMPOOL") << QStringLiteral("NONE")
        << QStringList{QStringLiteral("refresh"), QStringLiteral("replacement_status")}
        << QStringLiteral("Check current status")
        << false << false << false << false << true;
    QTest::newRow("confirmed-terminal")
        << QStringLiteral("CONFIRMED") << QStringLiteral("final_transaction")
        << QStringLiteral("SUBMITTED") << QStringLiteral("NONE")
        << QStringList{}
        << QStringLiteral("Start a new transfer")
        << false << false << false << false << false;
    QTest::newRow("canceled-terminal")
        << QStringLiteral("CANCELED_SAFE") << QStringLiteral("none")
        << QStringLiteral("REJECTED") << QStringLiteral("NONE")
        << QStringList{}
        << QStringLiteral("Start a new transfer")
        << false << false << false << false << false;
}

void PaymasterWidgetTests::paymasterClientSessionActionMatrix()
{
    QFETCH(QString, state);
    QFETCH(QString, artifact);
    QFETCH(QString, attempt_state);
    QFETCH(QString, pending_phase);
    QFETCH(QStringList, allowed_actions);
    QFETCH(QString, primary_text);
    QFETCH(bool, retry_visible);
    QFETCH(bool, fallback_visible);
    QFETCH(bool, recover_visible);
    QFETCH(bool, abandon_visible);
    QFETCH(bool, more_visible);

    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarSendWidget send_widget(platform_style.get());
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterSessionForTesting(
        state, artifact, true,
        QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, attempt_state, pending_phase, allowed_actions, true);

    QPushButton* primary = send_widget.findChild<QPushButton*>(
        QStringLiteral("paymasterSessionPrimaryAction"));
    QPushButton* retry = send_widget.findChild<QPushButton*>(
        QStringLiteral("retryPaymasterSession"));
    QPushButton* increase_fee = send_widget.findChild<QPushButton*>(QStringLiteral("increasePaymasterMinerFee"));
    QPushButton* fallback = send_widget.findChild<QPushButton*>(
        QStringLiteral("fallbackPaymasterSession"));
    QPushButton* recover = send_widget.findChild<QPushButton*>(
        QStringLiteral("recoverPaymasterSession"));
    QPushButton* abandon = send_widget.findChild<QPushButton*>(
        QStringLiteral("abandonUnsignedPaymasterSession"));
    QPushButton* more = send_widget.findChild<QPushButton*>(
        QStringLiteral("paymasterSessionMoreOptions"));
    QLineEdit* address = send_widget.findChild<QLineEdit*>(
        QStringLiteral("addressEdit"));
    QLineEdit* amount = send_widget.findChild<QLineEdit*>(
        QStringLiteral("amountEdit"));
    QVERIFY(primary && retry && increase_fee && fallback && recover && abandon && more);
    QVERIFY(address && amount);

    QCOMPARE(primary->text(), primary_text);
    QCOMPARE(!retry->isHidden(), retry_visible);
    QCOMPARE(!increase_fee->isHidden(), allowed_actions.contains(QStringLiteral("replacement_status")));
    QCOMPARE(!fallback->isHidden(), fallback_visible);
    QCOMPARE(!recover->isHidden(), recover_visible);
    QCOMPARE(!abandon->isHidden(), abandon_visible);
    QCOMPARE(!more->isHidden(), more_visible);
    QVERIFY(address->isReadOnly());
    QVERIFY(amount->isReadOnly());
}

void PaymasterWidgetTests::paymasterClientRestoresOriginalOrderFromNativeStatus()
{
    using namespace DigiDollar::Paymaster;
    using namespace wallet::paymaster_app;
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-original-client-order");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    ClientPaymentOptions original;
    original.request_id = "550e8400-e29b-41d4-a716-446655440031";
    original.address = "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx";
    original.fee_cap = 57;
    original.maximum_attempts = 1;
    original.selection = SelectionMode::PRIVACY_WEIGHTED;
    original.mode = FeeMode::AUTO;
    original.preferred_provider = uint256S("81");
    original.preferred_offer = uint256S("82");
    const std::vector<COutPoint> inputs{{uint256::ONE, 2}, {uint256S("02"), 9}};
    auto order = BuildClientPaymentOrder(original, DDCents{325}, inputs);
    QVERIFY(order.has_value());
    wallet::PaymasterStore store{*wallet};
    PaymentSession session;
    std::string native_error;
    QVERIFY2(store.CreateOrJoinSession(original.request_id, order->canonical_request_hash,
        original.mode, GetTime(), session, native_error, &*order) == wallet::CreatePaymasterSessionResult::CREATED,
        native_error.c_str());

    // A newly constructed frontend has different Compose defaults. Feed the
    // actual native persisted view through the actual RPC serializer/decoder.
    // No mocked send handler is allowed to skip Core's request-hash comparison.
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    QVERIFY(client);
    QVERIFY(client->m_send.restoreRequest(QString::fromStdString(original.request_id)));
    wallet::PaymasterStore reopened{*wallet};
    const UniValue view = wallet::paymaster_rpc::internal::ToJSON(CaptureClientSession(reopened, session, "refresh"));
    QString error;
    QVERIFY2(client->updatePaymasterSessionView(view, &error), qPrintable(error));
    QVERIFY(client->m_send.view().restoredSendParams.isArray());
    const auto replay = client->buildPaymasterSendParams(QString::fromStdString(original.address), 325);
    QVERIFY(replay.isArray());
    QVERIFY(!client->beginSweep());
    form.setSelectedDigiDollarInputsForTesting({COutPoint{uint256::ONE, 99}});
    client->amountChanged(false);
    QCOMPARE(client->buildPaymasterSendParams(QString::fromStdString(original.address), 325).write(), replay.write());
    const auto& options = replay[6];
    QCOMPARE(options.find_value("maximum_paymaster_fee_cents").getInt<int>(), 57);
    QCOMPARE(options.find_value("maximum_provider_attempts").getInt<int>(), 1);
    QCOMPARE(options.find_value("selection").get_str(), std::string{"privacy_weighted"});
    QCOMPARE(options.find_value("fee_mode").get_str(), std::string{"auto"});
    QCOMPARE(options.find_value("preferred_provider_id").get_str(), original.preferred_provider->GetHex());
    QCOMPARE(options.find_value("preferred_offer_id").get_str(), original.preferred_offer->GetHex());
    QVERIFY(options.find_value("prepare_only").isTrue());
    QVERIFY(options.find_value("authorization_commitment").isNull());
    QCOMPARE(replay[4][0].find_value("vout").getInt<int>(), 2);
    QCOMPARE(replay[4][1].find_value("vout").getInt<int>(), 9);
    auto restored = original;
    restored.fee_cap = options.find_value("maximum_paymaster_fee_cents").getInt<int64_t>();
    restored.maximum_attempts = options.find_value("maximum_provider_attempts").getInt<int>();
    const auto replay_hash = CanonicalClientRequestHash(restored, DDCents{replay[1].getInt<int64_t>()}, inputs);
    QVERIFY(replay_hash == session.canonical_request_hash);
    QVERIFY(reopened.CreateOrJoinSession(restored.request_id, replay_hash, restored.mode,
        GetTime(), session, native_error) == wallet::CreatePaymasterSessionResult::JOINED);
    QVERIFY(session.attempt_ids.empty()); // Status/replay metadata grants no acceptance or signature.
    QVERIFY(session.user_inputs.empty());

    QVERIFY(wallet::WalletBatch{wallet->GetDatabase()}.ErasePaymasterClientOrder(original.request_id));
    const UniValue legacy = wallet::paymaster_rpc::internal::ToJSON(CaptureClientSession(reopened, session, "refresh"));
    QVERIFY2(client->updatePaymasterSessionView(legacy, &error), qPrintable(error));
    QVERIFY(!client->m_send.allows(QStringLiteral("resume")));
    QVERIFY(client->m_send.allows(QStringLiteral("abandon_unsigned")));
    QVERIFY(client->buildPaymasterSendParams(QString::fromStdString(original.address), 325).isNull());
    client->m_send.walletChanged();
    QVERIFY(client->m_send.view().restoredSendParams.isNull());
}

void PaymasterWidgetTests::paymasterClientComposeInputSelection_data()
{
    QTest::addColumn<QString>("funding_mode");
    for (const char* mode : {"auto", "paymaster", "dgb"}) {
        QTest::newRow(mode) << QString::fromLatin1(mode);
    }
}

void PaymasterWidgetTests::paymasterClientComposeInputSelection()
{
    QFETCH(QString, funding_mode);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-compose-input-selection");
    wallet->EnsureDDWallet();
    const COutPoint input{uint256::ONE, 99};
    wallet->GetDDWallet()->AddDDUTXO(input, 1000);
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarTest::SyncDGBBalance(*gui.walletModel);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    auto* use_balance = form.findChild<QPushButton*>("useAvailableBalanceButton");
    auto* inputs = form.findChild<QPushButton*>("coinControlButton");
    auto* subtract = form.findChild<QCheckBox*>("subtractPaymasterFeeFromAmount");
    auto* notice = form.findChild<QLabel*>("paymasterTransferNotice");
    QVERIFY(client && mode && amount && use_balance && inputs && subtract && notice);
    client->setPaymasterRpcExecutorForTesting([](const std::string& command, const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        throw std::runtime_error("Compose selection must not prepare a payment");
    });
    form.setWalletModel(gui.walletModel.get());
    mode->setCurrentIndex(mode->findData(funding_mode));
    form.setAvailableDigiDollarBalanceForTesting(1000);
    const QString recipient{"RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"};
    const bool paymaster_mode = funding_mode != QLatin1String("dgb");
    int warnings{0};
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString& title, const QString&,
                                       QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        if (title == QLatin1String("Wallet emptying needs automatic input selection")) ++warnings;
        return QMessageBox::Ok;
    });

    // Selecting inputs first prevents the Paymaster sweep. Own-DGB Max keeps
    // the ordinary manual selection and does not acquire Paymaster sweep intent.
    amount->setText("3.25");
    form.setSelectedDigiDollarInputsForTesting({input});
    use_balance->click();
    QCOMPARE(warnings, paymaster_mode ? 1 : 0);
    QCOMPARE(amount->text(), paymaster_mode ? QStringLiteral("3.25") : QStringLiteral("10.00"));
    auto params = client->buildPaymasterSendParams(recipient, 1000);
    QCOMPARE(params[4].size(), size_t{1});
    QVERIFY(params[6].find_value("send_all_spendable_dd").isFalse());

    form.setSelectedDigiDollarInputsForTesting({});
    use_balance->click();
    params = client->buildPaymasterSendParams(recipient, 1000);
    QVERIFY(params[4].isNull());
    QCOMPARE(params[6].find_value("send_all_spendable_dd").get_bool(), paymaster_mode);
    QCOMPARE(subtract->isChecked(), paymaster_mode);

    // Drive the actual modal selection transaction, including edits followed
    // by Escape/close. Rejected edits must not alter either selection or intent.
    const auto edit_selection = [&](Qt::CheckState checked, bool accept) {
        bool edited{false};
        QTimer answer;
        connect(&answer, &QTimer::timeout, &form, [&] {
            auto* dialog = form.findChild<DigiDollarCoinControlDialog*>();
            if (!dialog || !dialog->isVisible()) return;
            auto* tree = dialog->findChild<QTreeWidget*>("treeWidget");
            if (tree && tree->topLevelItemCount() > 0) {
                auto* item = tree->topLevelItem(0);
                if (item->childCount() > 0) item = item->child(0);
                item->setCheckState(0, checked);
                edited = true;
            }
            dialog->done(accept ? QDialog::Accepted : QDialog::Rejected);
        });
        answer.start(0);
        inputs->click();
        answer.stop();
        return edited;
    };
    QVERIFY(edit_selection(Qt::Checked, false));
    QCOMPARE(client->buildPaymasterSendParams(recipient, 1000).write(), params.write());
    QVERIFY(edit_selection(Qt::Unchecked, true)); // Unchanged acceptance preserves sweep.
    QCOMPARE(client->buildPaymasterSendParams(recipient, 1000).write(), params.write());

    QVERIFY(edit_selection(Qt::Checked, true));
    params = client->buildPaymasterSendParams(recipient, 1000);
    QCOMPARE(params[4].size(), size_t{1});
    QCOMPARE(params[4][0].find_value("txid").get_str(), input.hash.GetHex());
    QVERIFY(params[6].find_value("send_all_spendable_dd").isFalse());
    QCOMPARE(subtract->isChecked(), paymaster_mode);
    QCOMPARE(amount->text(), QStringLiteral("10.00"));
    if (paymaster_mode) QVERIFY(notice->text().contains("Wallet emptying was turned off"));

    QVERIFY(edit_selection(Qt::Unchecked, false));
    QCOMPARE(client->buildPaymasterSendParams(recipient, 1000).write(), params.write());
    QVERIFY(edit_selection(Qt::Unchecked, true));
    params = client->buildPaymasterSendParams(recipient, 1000);
    QVERIFY(params[4].isNull());
    QVERIFY(params[6].find_value("send_all_spendable_dd").isFalse()); // Unselecting does not restore sweep.
    use_balance->click();
    QCOMPARE(client->buildPaymasterSendParams(recipient, 1000)[6].find_value("send_all_spendable_dd").get_bool(), paymaster_mode);
    amount->setText("9.00");
    QVERIFY(client->buildPaymasterSendParams(recipient, 900)[6].find_value("send_all_spendable_dd").isFalse());
}

void PaymasterWidgetTests::paymasterClientProviderFirstPublication()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-paymaster-client-publication");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    auto* paymaster = send_widget.findChild<PaymasterSendWidget*>();
    auto* primary = send_widget.findChild<QPushButton*>(QStringLiteral("paymasterSessionPrimaryAction"));
    QVERIFY(paymaster && primary);
    std::vector<UniValue> publications;
    const std::string commitment(64, 'e');
    bool accept{false};
    bool core_allows_publish{true};
    int confirmation_dialogs{0};
    send_widget.setDialogHandlerForTesting(
        [&](QMessageBox::Icon icon, const QString&, const QString&, QMessageBox::StandardButtons,
            QMessageBox::StandardButton) {
            if (icon != QMessageBox::Question) return QMessageBox::Ok;
            ++confirmation_dialogs;
            return accept ? QMessageBox::Yes : QMessageBox::Cancel;
        });
    paymaster->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command != "resolvepaymastersession") throw std::runtime_error("unexpected Paymaster RPC");
        if (params[1].get_str() == "publish") {
            publications.push_back(params);
            return PaymasterSessionView("MEMPOOL", "final_transaction", "MEMPOOL");
        }
        auto result = PaymasterSessionView("AWAITING_USER_SIGNATURE", "none", "QUOTED");
        UniValue actions{UniValue::VARR};
        actions.push_back("refresh");
        actions.push_back("abandon_unsigned");
        if (core_allows_publish) actions.push_back("publish");
        result.pushKV("allowed_actions", std::move(actions));
        auto session = result.find_value("session");
        session.pushKV("authorization_commitment", commitment);
        session.pushKV("authorization_accepted", true);
        result.pushKV("session", std::move(session));
        return result;
    });
    send_widget.setWalletModel(mini_gui.walletModel.get());
    paymaster->setPaymasterSessionForTesting(QStringLiteral("AWAITING_USER_SIGNATURE"), QStringLiteral("none"),
        true, QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"), 3.25,
        QStringLiteral("QUOTED"));
    const auto refresh = [&] {
        return QMetaObject::invokeMethod(paymaster, "refreshPaymasterSessionState", Qt::DirectConnection);
    };
    QVERIFY(refresh());
    QCOMPARE(primary->text(), QStringLiteral("Publish payment…"));
    primary->click();
    QCOMPARE(confirmation_dialogs, 1);
    QVERIFY(publications.empty());
    core_allows_publish = false;
    primary->click();
    QCOMPARE(confirmation_dialogs, 1);
    QVERIFY(publications.empty());
    core_allows_publish = accept = true;
    QVERIFY(refresh());
    primary->click();
    QCOMPARE(confirmation_dialogs, 2);
    QCOMPARE(publications.size(), size_t{1});
    QCOMPARE(publications.front()[0].find_value("request_id").get_str(), std::string{"00000000-0000-4000-8000-000000000001"});
    QCOMPARE(publications.front()[2].find_value("authorization_commitment").get_str(), commitment);
}

void PaymasterWidgetTests::paymasterClientProviderFirstSwitchKeepsClosedOrder()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-paymaster-provider-first-switch");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    QVERIFY(client);
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    bool closed{false};
    bool provider_first_preview{false};
    form.setDialogHandlerForTesting([](QMessageBox::Icon, const QString&, const QString&,
                                       QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        return QMessageBox::Yes;
    });
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") {
            const auto deadline = QDateTime::currentSecsSinceEpoch() + 120;
            provider_first_preview = params[1].find_value("signing_order").isStr() &&
                params[1].find_value("signing_order").get_str() == "provider_first";
            UniValue offers{UniValue::VARR};
            offers.push_back(PaymasterOffer("Original provider", std::string(64, 'b'), "user_paid", 2, 325, true, deadline));
            offers.push_back(PaymasterOffer("Other provider", std::string(64, 'a'), "user_paid", 2, 325, true, deadline));
            return offers;
        }
        if (command != "resolvepaymastersession") throw std::runtime_error("unexpected Paymaster RPC");
        if (params[1].get_str() == "abandon_unsigned") closed = true;
        auto result = PaymasterSessionView(closed ? "FAILED" : "AWAITING_USER_SIGNATURE", "none",
                                           closed ? "REJECTED" : "QUOTED");
        auto session = result.find_value("session");
        auto order = session.find_value("resume_order");
        order.pushKV("signing_order", "provider_first");
        session.pushKV("resume_order", order);
        result.pushKV("session", session);
        UniValue actions{UniValue::VARR};
        actions.push_back("refresh");
        if (!closed) actions.push_back("abandon_unsigned");
        result.pushKV("allowed_actions", std::move(actions));
        if (closed) {
            result.pushKV("unsigned_closed", true);
            result.pushKV("requires_attention", false);
        }
        return result;
    });
    form.setWalletModel(gui.walletModel.get());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    client->setPaymasterSessionForTesting(QStringLiteral("AWAITING_USER_SIGNATURE"), QStringLiteral("none"),
        true, recipient, 3.25, QStringLiteral("QUOTED"));
    QVERIFY(QMetaObject::invokeMethod(client, "abandonUnsignedPaymasterSession", Qt::DirectConnection));
    QVERIFY(closed);
    QCOMPARE(form.findChild<QLineEdit*>("addressEdit")->text(), recipient);
    QCOMPARE(form.findChild<QLineEdit*>("amountEdit")->text(), QStringLiteral("3.25"));
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    QVERIFY(provider_first_preview);
    QCOMPARE(form.findChild<QTableWidget*>("paymasterOffers")->rowCount(), 1);
    const auto replacement = client->buildPaymasterSendParams(recipient, 325);
    QCOMPARE(replacement[6].find_value("previous_session_id").get_str(), std::string(64, '1'));
    QCOMPARE(replacement[6].find_value("preferred_provider_id").get_str(), std::string(64, 'a'));
    QCOMPARE(replacement[6].find_value("signing_order").get_str(), std::string{"provider_first"});
    QVERIFY(replacement[4].isNull()); // Let Core prefer an old spendable input.
}

void PaymasterWidgetTests::paymasterClientSessionRpcActionsAreBound()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-session-actions");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    QStringList commands;
    QStringList resolve_actions;
    std::vector<UniValue> send_parameters;
    QString action_warning;
    send_widget.setDialogHandlerForTesting(
        [&](QMessageBox::Icon, const QString&, const QString& message,
            QMessageBox::StandardButtons, QMessageBox::StandardButton) {
            action_warning = message;
            return QMessageBox::Ok;
        });
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            commands.push_back(QString::fromStdString(command));
            if (command == "resolvepaymastersession") {
                resolve_actions.push_back(
                    QString::fromStdString(params[1].get_str()));
                return PaymasterSessionView(
                    "INPUTS_RESERVED", "none", "CANDIDATE");
            }
            if (command == "senddigidollar") {
                send_parameters.push_back(params);
                return PaymasterSessionView(
                    "INPUTS_RESERVED", "none", "CANDIDATE");
            }
            throw std::runtime_error("unexpected Paymaster RPC");
        });
    send_widget.setWalletModel(mini_gui.walletModel.get());
    commands.clear();
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterSessionForTesting(
        QStringLiteral("INPUTS_RESERVED"), QStringLiteral("none"), true,
        QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, QStringLiteral("CANDIDATE"));

    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterSessionState", Qt::DirectConnection));
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "retryPaymasterSession", Qt::DirectConnection));
    QPushButton* primary = send_widget.findChild<QPushButton*>(
        QStringLiteral("paymasterSessionPrimaryAction"));
    QVERIFY(primary != nullptr);
    QCOMPARE(primary->text(), QStringLiteral("Resume preparation"));
    primary->click();

    QCOMPARE(resolve_actions,
             QStringList({QStringLiteral("refresh"),
                          QStringLiteral("refresh"),
                          QStringLiteral("refresh")}));
    QVERIFY(action_warning.contains(
        QStringLiteral("no longer allows"), Qt::CaseInsensitive));
    QCOMPARE(commands,
             QStringList({QStringLiteral("resolvepaymastersession"),
                          QStringLiteral("resolvepaymastersession"),
                          QStringLiteral("resolvepaymastersession"),
                          QStringLiteral("senddigidollar")}));
    QCOMPARE(send_parameters.size(), size_t{1});
    const UniValue options = send_parameters.front()[6];
    QCOMPARE(options.find_value("prepare_only").get_bool(), true);
    QVERIFY(options.find_value("retry_transport").isTrue());
    QVERIFY(options.find_value("authorization_commitment").isNull());
    QVERIFY(QMetaObject::invokeMethod(send_widget.findChild<PaymasterSendWidget*>(), "pollPaymasterSession", Qt::DirectConnection));
    QCOMPARE(send_parameters.size(), size_t{2});
    QVERIFY(send_parameters.back()[6].find_value("retry_transport").isNull());
    QCOMPARE(QString::fromStdString(options.find_value("request_id").get_str()),
             QStringLiteral("00000000-0000-4000-8000-000000000001"));

    auto* paymaster = send_widget.findChild<PaymasterSendWidget*>();
    int exact_retries{0};
    QSignalSpy history_changed(mini_gui.walletModel.get(), &WalletModel::digiDollarChanged);
    bool completed{false};
    bool retry_error{false};
    paymaster->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
            if (command != "resolvepaymastersession")
                throw std::runtime_error("restored retry must not create a new payment");
            const auto action = params[1].get_str();
            if (action == "retry_same") {
                if (retry_error) throw std::runtime_error("PAYMASTER_INVALID_CAPACITY_DGB_CHAINSTATE");
                if (params[0].find_value("request_id").get_str() != "00000000-0000-4000-8000-000000000001")
                    throw std::runtime_error("retry changed the durable request");
                completed = ++exact_retries == 2;
            }
            return completed ? PaymasterSessionView("CONFIRMED", "final_transaction", "MEMPOOL") :
                               PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
        });
    paymaster->setPaymasterSessionForTesting(
        QStringLiteral("PENDING_PROVIDER"), QStringLiteral("user_psbt"), true,
        QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, QStringLiteral("USER_SIGNED"));
    // Restoring and observing alone never grant authority to resubmit.
    QVERIFY(QMetaObject::invokeMethod(paymaster, "pollPaymasterSession", Qt::DirectConnection));
    QCOMPARE(exact_retries, 0);
    QVERIFY(QMetaObject::invokeMethod(paymaster, "retryPaymasterSession", Qt::DirectConnection));
    QCOMPARE(exact_retries, 1);
    QCOMPARE(history_changed.count(), 0);
    QVERIFY(QMetaObject::invokeMethod(paymaster, "pollPaymasterSession", Qt::DirectConnection));
    QCOMPARE(exact_retries, 2);
    QVERIFY(completed);
    QVERIFY2(history_changed.count() == 1, qPrintable(action_warning));
    QVERIFY(QMetaObject::invokeMethod(paymaster, "pollPaymasterSession", Qt::DirectConnection));
    QCOMPARE(exact_retries, 2);
    QCOMPARE(history_changed.count(), 1); // Re-observation does not trigger another refresh.

    completed = false;
    exact_retries = 0;
    paymaster->setPaymasterSessionForTesting("PENDING_PROVIDER", "user_psbt", true,
        "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx", 3.25, "USER_SIGNED");
    QVERIFY(QMetaObject::invokeMethod(paymaster, "retryPaymasterSession", Qt::DirectConnection));
    QCOMPARE(exact_retries, 1);
    paymaster->setPrivacy(true);
    paymaster->setPrivacy(false);
    QVERIFY(QMetaObject::invokeMethod(paymaster, "pollPaymasterSession", Qt::DirectConnection));
    QCOMPARE(exact_retries, 1);
    retry_error = true;
    QVERIFY(QMetaObject::invokeMethod(paymaster, "retryPaymasterSession", Qt::DirectConnection));
    QVERIFY(action_warning.contains("may already have completed"));
    QVERIFY(action_warning.contains("PAYMASTER_INVALID_CAPACITY_DGB_CHAINSTATE"));
    retry_error = false;
    QVERIFY(QMetaObject::invokeMethod(paymaster, "pollPaymasterSession", Qt::DirectConnection));
    QCOMPARE(exact_retries, 1);

    // Recovery messages use the same surface in both application themes.
    const QString original_stylesheet = qApp->styleSheet();
    for (const auto* theme : {"dark", "light"}) {
        QFile css(QString(":/css/") + theme);
        QVERIFY(css.open(QIODevice::ReadOnly));
        const QString stylesheet = QString::fromUtf8(css.readAll());
        qApp->setStyleSheet(stylesheet);
        send_widget.setStyleSheet(stylesheet);
        send_widget.ensurePolished();
        QMessageBox message(QMessageBox::Warning, "Exact retry paused",
            "The existing transfer could not be reconciled yet. It may already have completed.",
            QMessageBox::Ok, &send_widget);
        message.ensurePolished();
        message.show();
        QVERIFY(QTest::qWaitForWindowExposed(&message));
        QCOMPARE(message.palette().color(QPalette::Window),
                 QColor(QString::fromLatin1(theme) == "dark" ? "#0b2419" : "#eef9f2"));
        const QString capture = qEnvironmentVariable("DIGIBYTE_PAYMASTER_RETRY_SCREENSHOT");
        if (!capture.isEmpty()) {
            message.show();
            QVERIFY(QTest::qWaitForWindowExposed(&message));
            QVERIFY(message.grab().save(capture + "-" + theme + ".png"));
        }
    }
    qApp->setStyleSheet(original_stylesheet);

}

void PaymasterWidgetTests::paymasterClientRestartCreatedSessionWithoutRecipientIsReadOnly()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-recipientless-restart");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    QStringList commands;
    QStringList resolve_actions;
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            commands.push_back(QString::fromStdString(command));
            if (command == "listdigidollarsendsessions") {
                UniValue listed{UniValue::VOBJ};
                listed.pushKV("active_only", true);
                listed.pushKV("count", 1);
                listed.pushKV("next_cursor", UniValue{UniValue::VNULL});
                UniValue sessions{UniValue::VARR};
                UniValue session{UniValue::VOBJ};
                session.pushKV(
                    "request_id",
                    "00000000-0000-4000-8000-000000000001");
                session.pushKV("session_id", std::string(64, '1'));
                session.pushKV("session_state", "CREATED");
                sessions.push_back(std::move(session));
                listed.pushKV("sessions", std::move(sessions));
                return listed;
            }
            if (command == "resolvepaymastersession") {
                resolve_actions.push_back(
                    QString::fromStdString(params[1].get_str()));
                return PaymasterSessionView(
                    "CREATED", "none", "", /*include_recipient=*/false);
            }
            throw std::runtime_error("unexpected Paymaster RPC");
        });

    send_widget.setWalletModel(mini_gui.walletModel.get());

    QLabel* transfer = send_widget.findChild<QLabel*>(
        QStringLiteral("paymasterSessionTransfer"));
    QPushButton* primary = send_widget.findChild<QPushButton*>(
        QStringLiteral("paymasterSessionPrimaryAction"));
    QPushButton* abandon = send_widget.findChild<QPushButton*>(
        QStringLiteral("abandonUnsignedPaymasterSession"));
    QVERIFY(transfer && primary && abandon);
    QVERIFY(transfer->text().contains(
        QStringLiteral("not yet available"), Qt::CaseInsensitive));
    QCOMPARE(primary->text(), QStringLiteral("Check current status"));
    QVERIFY(primary->isEnabled());
    QVERIFY(!abandon->isHidden());
    QVERIFY(!commands.contains(QStringLiteral("senddigidollar")));

    primary->click();
    QCOMPARE(resolve_actions,
             QStringList({QStringLiteral("refresh"),
                          QStringLiteral("refresh")}));
    QVERIFY(!commands.contains(QStringLiteral("senddigidollar")));
}

void PaymasterWidgetTests::paymasterClientRecipientlessCancellation_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* outcome : {"cancel", "lost_response", "already_closed",
                                "not_final", "attention", "signed", "attempt",
                                "reserved", "txid", "pending", "actions", "missing_count",
                                "core_unproven"}) {
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
    }
}

void PaymasterWidgetTests::paymasterClientRecipientlessCancellation()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-paymaster-recipientless-cancel");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    auto* client = send_widget.findChild<PaymasterSendWidget*>();
    QVERIFY(client);

    bool closed{false};
    int confirmations{0};
    QStringList warnings;
    QStringList actions;
    send_widget.setDialogHandlerForTesting(
        [&](QMessageBox::Icon icon, const QString&, const QString& message,
            QMessageBox::StandardButtons, QMessageBox::StandardButton) {
            if (icon == QMessageBox::Question) {
                ++confirmations;
                return QMessageBox::Yes;
            }
            warnings.push_back(message);
            return QMessageBox::Ok;
        });
    client->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
            if (command == "listdigidollarsendsessions") {
                UniValue listed{UniValue::VOBJ};
                listed.pushKV("active_only", true);
                listed.pushKV("count", 0);
                listed.pushKV("sessions", UniValue{UniValue::VARR});
                return listed;
            }
            if (command != "resolvepaymastersession") {
                throw std::runtime_error("Cancellation must never prepare or sign another payment");
            }
            const auto action = QString::fromStdString(params[1].get_str());
            actions.push_back(action);
            if (action == QStringLiteral("abandon_unsigned")) {
                closed = true;
                if (outcome == QStringLiteral("lost_response")) {
                    throw std::runtime_error("Cancellation response was lost");
                }
            } else if (action != QStringLiteral("refresh")) {
                throw std::runtime_error("Unexpected session mutation");
            }
            if (!closed) return PaymasterSessionView("CREATED", "none", "", false);

            // Match Core's post-abandon snapshot, including the absence of an
            // attempt, recipient and any reserved inputs. FAILED alone is not
            // proof that another transfer can safely be composed. Only Core's
            // unsigned_closed proves it; every other row keeps that token and
            // checks that a contradicting field still vetoes closure.
            UniValue result = PaymasterSessionView("FAILED", "none", "", false);
            result.pushKV("requires_attention", false);
            result.pushKV("unsigned_closed", outcome != QStringLiteral("core_unproven"));
            UniValue session = result.find_value("session");
            session.pushKV("provider_attempts", 0);
            session.pushKV("reserved_user_inputs", UniValue{UniValue::VARR});
            if (outcome == QStringLiteral("not_final")) session.pushKV("final", false);
            if (outcome == QStringLiteral("attention")) result.pushKV("requires_attention", true);
            if (outcome == QStringLiteral("signed") || outcome == QStringLiteral("attempt")) {
                UniValue attempt{UniValue::VOBJ};
                attempt.pushKV("attempt_state", outcome == QStringLiteral("signed") ? "USER_SIGNED" : "REJECTED");
                result.pushKV("attempt", std::move(attempt));
                if (outcome == QStringLiteral("signed")) result.pushKV("artifact", "user_psbt");
            }
            if (outcome == QStringLiteral("reserved")) {
                UniValue inputs{UniValue::VARR};
                inputs.push_back(std::string(64, 'a') + ":0");
                session.pushKV("reserved_user_inputs", std::move(inputs));
            }
            if (outcome == QStringLiteral("txid")) session.pushKV("txid", std::string(64, 'e'));
            if (outcome == QStringLiteral("pending")) session.pushKV("pending_phase", "USER_SIGNATURE_SENT");
            if (outcome == QStringLiteral("actions")) {
                UniValue unexpected{UniValue::VARR};
                unexpected.push_back("refresh");
                unexpected.push_back("resume");
                result.pushKV("allowed_actions", std::move(unexpected));
            }
            if (outcome == QStringLiteral("missing_count")) session.pushKV("provider_attempts", UniValue{});
            result.pushKV("session", std::move(session));
            return result;
        });
    send_widget.setWalletModel(mini_gui.walletModel.get());
    client->setPaymasterSessionForTesting(
        QStringLiteral("CREATED"), QStringLiteral("none"), true, QString{}, 0.0,
        QString{}, QString{}, {QStringLiteral("refresh"), QStringLiteral("abandon_unsigned")}, true);
    auto* primary = send_widget.findChild<QPushButton*>(QStringLiteral("paymasterSessionPrimaryAction"));
    auto* abandon = send_widget.findChild<QPushButton*>(QStringLiteral("abandonUnsignedPaymasterSession"));
    auto* address = send_widget.findChild<QLineEdit*>(QStringLiteral("addressEdit"));
    auto* amount = send_widget.findChild<QLineEdit*>(QStringLiteral("amountEdit"));
    QVERIFY(primary && abandon && address && amount);
    primary->click();
    QVERIFY(warnings.isEmpty());
    QVERIFY(address->isReadOnly());

    if (outcome == QStringLiteral("cancel") || outcome == QStringLiteral("lost_response")) {
        abandon->click();
        QCOMPARE(confirmations, 1);
        QCOMPARE(actions.count(QStringLiteral("abandon_unsigned")), 1);
        if (outcome == QStringLiteral("lost_response")) {
            QCOMPARE(warnings.size(), 1);
            warnings.clear();
            QVERIFY(address->isReadOnly());
            // The next read-only refresh must recover the successful Core
            // cancellation without repeating it or signing another payment.
            primary->click();
            QCOMPARE(primary->text(), QStringLiteral("Start a new transfer"));
            primary->click();
            // New-transfer closure rechecks Core through a queued observation.
            // Wait for that operation, then keep the editability assertions below.
            QTRY_VERIFY_WITH_TIMEOUT(client->m_send.view().requestId.isEmpty(), 5000);
        }
    } else {
        closed = true;
        if (outcome == QStringLiteral("already_closed")) {
            // Cancellation completed elsewhere before the preflight refresh.
            abandon->click();
            QCOMPARE(confirmations, 0);
            QVERIFY(!address->isReadOnly());
        } else {
            primary->click();
            QCOMPARE(warnings.size(), 1);
            QVERIFY(warnings.front().contains(QStringLiteral("incomplete or inconsistent")));
            QVERIFY(primary->text() != QStringLiteral("Start a new transfer"));
            QVERIFY(address->isReadOnly());
            QVERIFY(amount->isReadOnly());
            QCOMPARE(actions.count(QStringLiteral("abandon_unsigned")), 0);
            return;
        }
        QCOMPARE(actions.count(QStringLiteral("abandon_unsigned")), 0);
    }
    QVERIFY(warnings.isEmpty());
    QVERIFY(!address->isReadOnly());
    QVERIFY(!amount->isReadOnly());
    const int requests_before_typing = actions.size();
    address->clear();
    QTest::keyClicks(address, "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    QCOMPARE(address->text(), QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"));
    QCOMPARE(actions.size(), requests_before_typing);
}

void PaymasterWidgetTests::paymasterClientMultipleRestartSessionsRequireSelection()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-multiple-restart");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    QStringList commands;
    QStringList resolve_actions;
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            commands.push_back(QString::fromStdString(command));
            if (command == "listdigidollarsendsessions") {
                UniValue listed{UniValue::VOBJ};
                listed.pushKV("active_only", true);
                if (params[0].find_value("cursor").isNull()) {
                    listed.pushKV("count", 0);
                    listed.pushKV("next_cursor", "00000000-0000-4000-8000-000000000000");
                    listed.pushKV("sessions", UniValue{UniValue::VARR});
                    return listed;
                }
                if (params[0].find_value("cursor").get_str() != "00000000-0000-4000-8000-000000000000")
                    throw std::runtime_error("unexpected session page cursor");
                listed.pushKV("count", 2);
                listed.pushKV("next_cursor", UniValue{UniValue::VNULL});
                UniValue sessions{UniValue::VARR};
                for (int index = 1; index <= 2; ++index) {
                    UniValue session{UniValue::VOBJ};
                    session.pushKV(
                        "request_id",
                        index == 1
                            ? "00000000-0000-4000-8000-000000000001"
                            : "00000000-0000-4000-8000-000000000002");
                    session.pushKV("session_id",
                                   std::string(64, index == 1 ? '1' : '2'));
                    session.pushKV("session_state",
                                   index == 1 ? "CREATED" : "INPUTS_RESERVED");
                    session.pushKV("requested_amount_cents", 300 + index);
                    sessions.push_back(std::move(session));
                }
                listed.pushKV("sessions", std::move(sessions));
                return listed;
            }
            if (command == "resolvepaymastersession") {
                resolve_actions.push_back(
                    QString::fromStdString(params[1].get_str()));
                return PaymasterSessionView(
                    "CREATED", "none", "", /*include_recipient=*/false);
            }
            throw std::runtime_error(
                "persisted-session selection must not sign or recover");
        });

    send_widget.setWalletModel(mini_gui.walletModel.get());

    QFrame* chooser = send_widget.findChild<QFrame*>(
        QStringLiteral("persistedPaymasterSessionsFrame"));
    QComboBox* sessions = send_widget.findChild<QComboBox*>(
        QStringLiteral("persistedPaymasterSessions"));
    QPushButton* review = send_widget.findChild<QPushButton*>(
        QStringLiteral("loadPersistedPaymasterSession"));
    QVERIFY(chooser && sessions && review);
    QVERIFY(!chooser->isHidden());
    QCOMPARE(sessions->count(), 2);
    QCOMPARE(commands, QStringList({QStringLiteral("listdigidollarsendsessions"),
                                   QStringLiteral("listdigidollarsendsessions")}));
    QVERIFY(resolve_actions.isEmpty());

    // Selecting a persisted item performs exactly one read-only refresh. It
    // never resumes preparation, unlocks, signs, broadcasts or recovers.
    review->click();
    QCOMPARE(resolve_actions, QStringList{QStringLiteral("refresh")});
    QCOMPARE(commands,
             QStringList({QStringLiteral("listdigidollarsendsessions"),
                          QStringLiteral("listdigidollarsendsessions"),
                          QStringLiteral("resolvepaymastersession")}));
}

void PaymasterWidgetTests::paymasterClientRecoveryExpiryIsFailClosed()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-recovery-expiry");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    bool inconsistent_expiry{false};
    std::string signed_phase;
    QString warning;
    send_widget.setDialogHandlerForTesting(
        [&](QMessageBox::Icon, const QString&, const QString& message,
            QMessageBox::StandardButtons, QMessageBox::StandardButton) {
            warning = message;
            return QMessageBox::Ok;
        });
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue&) {
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            if (command == "listdigidollarsendsessions") {
                UniValue listed{UniValue::VOBJ};
                listed.pushKV("active_only", true);
                listed.pushKV("count", 0);
                listed.pushKV("next_cursor", UniValue{UniValue::VNULL});
                listed.pushKV("sessions", UniValue{UniValue::VARR});
                return listed;
            }
            if (command == "resolvepaymastersession") {
                auto result = PaymasterSessionView(
                    "FAILED", "alternative_recovery", "CONFLICTED",
                    /*include_recipient=*/true,
                    /*recovery_expires_at=*/1,
                    /*recovery_expired=*/!inconsistent_expiry);
                if (!signed_phase.empty()) {
                    auto recovery = result.find_value("recovery");
                    recovery.pushKV("phase", signed_phase);
                    result.pushKV("recovery", recovery);
                }
                return result;
            }
            throw std::runtime_error("unexpected Paymaster RPC");
        });
    send_widget.setWalletModel(mini_gui.walletModel.get());
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterSessionForTesting(
        QStringLiteral("FAILED"), QStringLiteral("alternative_recovery"),
        true,
        QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, QStringLiteral("CONFLICTED"), QStringLiteral("NONE"),
        {QStringLiteral("refresh"), QStringLiteral("recover"),
         QStringLiteral("cancel_to_self")}, true);

    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterSessionState", Qt::DirectConnection));
    QPushButton* primary = send_widget.findChild<QPushButton*>(
        QStringLiteral("paymasterSessionPrimaryAction"));
    QPushButton* recover = send_widget.findChild<QPushButton*>(
        QStringLiteral("recoverPaymasterSession"));
    QVERIFY(primary && recover);
    QCOMPARE(primary->text(), QStringLiteral("Check current status"));
    QVERIFY(recover->isHidden());

    inconsistent_expiry = true;
    warning.clear();
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterSessionState", Qt::DirectConnection));
    QVERIFY(warning.isEmpty());
    QCOMPARE(primary->text(), QStringLiteral("Check current status"));
    QVERIFY(recover->isHidden());

    for (const auto* phase : {"user_signed", "final_committed"}) {
        signed_phase = phase;
        warning.clear();
        QVERIFY(QMetaObject::invokeMethod(
            send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterSessionState", Qt::DirectConnection));
        QVERIFY(warning.isEmpty());
        QCOMPARE(primary->text(), QStringLiteral("Cancel payment and return funds…"));
        QVERIFY(primary->isEnabled());
    }
    inconsistent_expiry = false; // Persisted cleanup cannot erase signed authority.
    warning.clear();
    QVERIFY(QMetaObject::invokeMethod(send_widget.findChild<PaymasterSendWidget*>(),
        "refreshPaymasterSessionState", Qt::DirectConnection));
    QVERIFY(warning.contains(QStringLiteral("inconsistent recovery expiry"), Qt::CaseInsensitive));

}

void PaymasterWidgetTests::paymasterClientDelayedCallbackIgnoresWalletClose()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-delayed-callback");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    const auto initial_rpc = [](const std::string& command,
                                const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") {
            return PaymasterClientSafetyStatus();
        }
        if (command == "listdigidollarsendsessions") {
            UniValue listed{UniValue::VOBJ};
            listed.pushKV("active_only", true);
            listed.pushKV("count", 0);
            listed.pushKV("next_cursor", UniValue{UniValue::VNULL});
            listed.pushKV("sessions", UniValue{UniValue::VARR});
            return listed;
        }
        throw std::runtime_error("unexpected Paymaster RPC");
    };

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(initial_rpc);
    send_widget.setWalletModel(mini_gui.walletModel.get());
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterSessionForTesting(
        QStringLiteral("INPUTS_RESERVED"), QStringLiteral("none"), true,
        QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, QStringLiteral("CANDIDATE"), QStringLiteral("NONE"),
        {QStringLiteral("refresh")}, true);
    WalletModel::RpcCallback delayed_callback;
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterAsyncRpcExecutorForTesting(
        [&](const std::string&, const UniValue&,
            WalletModel::RpcCallback callback) {
            delayed_callback = std::move(callback);
        });
    QVERIFY(QMetaObject::invokeMethod(
        send_widget.findChild<PaymasterSendWidget*>(), "refreshPaymasterSessionState", Qt::DirectConnection));
    QVERIFY(static_cast<bool>(delayed_callback));

    QLabel* state = send_widget.findChild<QLabel*>(
        QStringLiteral("paymasterSessionState"));
    QVERIFY(state != nullptr);
    send_widget.setWalletModel(nullptr);
    QCOMPARE(state->text(), QStringLiteral("No active session"));
    delayed_callback(
        PaymasterSessionView("INPUTS_RESERVED", "none", "CANDIDATE"),
        QString{});
    QCOMPARE(state->text(), QStringLiteral("No active session"));

    auto* destroyed_widget = new DigiDollarSendWidget(
        mini_gui.platformStyle.get());
    destroyed_widget->findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(initial_rpc);
    destroyed_widget->setWalletModel(mini_gui.walletModel.get());
    destroyed_widget->findChild<PaymasterSendWidget*>()->setPaymasterSessionForTesting(
        QStringLiteral("INPUTS_RESERVED"), QStringLiteral("none"), true,
        QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, QStringLiteral("CANDIDATE"), QStringLiteral("NONE"),
        {QStringLiteral("refresh")}, true);
    WalletModel::RpcCallback destroyed_callback;
    destroyed_widget->findChild<PaymasterSendWidget*>()->setPaymasterAsyncRpcExecutorForTesting(
        [&](const std::string&, const UniValue&,
            WalletModel::RpcCallback callback) {
            destroyed_callback = std::move(callback);
        });
    QVERIFY(QMetaObject::invokeMethod(
        destroyed_widget->findChild<PaymasterSendWidget*>(), "refreshPaymasterSessionState",
        Qt::DirectConnection));
    QVERIFY(static_cast<bool>(destroyed_callback));
    QPointer<DigiDollarSendWidget> destroyed_guard{destroyed_widget};
    delete destroyed_widget;
    QVERIFY(destroyed_guard.isNull());
    destroyed_callback(
        PaymasterSessionView("INPUTS_RESERVED", "none", "CANDIDATE"),
        QString{});
}

void PaymasterWidgetTests::paymasterClientUnlockLeaseSurvivesWalletModelClose()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-unlock-model-close");
    const SecureString passphrase{"qt-paymaster-unlock-model-close"};
    QVERIFY(wallet->EncryptWallet(passphrase));
    QVERIFY(wallet->IsLocked());

    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);
    bool unlock_succeeded{false};
    QObject::connect(mini_gui.walletModel.get(), &WalletModel::requireUnlock,
                     [&] {
                         unlock_succeeded =
                             mini_gui.walletModel->setWalletLocked(
                                 false, passphrase);
                     });

    std::shared_ptr<WalletModel::UnlockContext> unlock =
        PaymasterQt::RequestUnlock(*mini_gui.walletModel);
    QVERIFY(unlock_succeeded);
    QVERIFY(unlock->isValid());
    QVERIFY(!wallet->IsLocked());

    // The asynchronous lease owns the wallet interface directly. Destroying
    // the GUI model first must neither dereference it later nor leave the
    // encrypted wallet unlocked when the callback finally releases its lease.
    mini_gui.walletModel.reset();
    unlock.reset();
    QVERIFY(wallet->IsLocked());
}

void PaymasterWidgetTests::paymasterSigningWaitKeepsGuiResponsive()
{
    TestChain100Setup test;
    if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-paymaster-signing-wait");
    loader->registerRpcs();
    auto& context = *loader->context();
    struct Cleanup {
        wallet::WalletContext& context;
        const std::shared_ptr<wallet::CWallet>& wallet;
        ~Cleanup() { RemoveWallet(context, wallet, std::nullopt); }
    } cleanup{context, wallet};
    const SecureString passphrase{"qt-paymaster-signing-wait"};
    QVERIFY(wallet->EncryptWallet(passphrase));
    QVERIFY(wallet->Unlock(passphrase));
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    AddWallet(context, wallet);

    std::promise<void> held, release;
    auto ready = held.get_future();
    auto release_signal = release.get_future();
    bool timed_out{false};
    std::thread holder([&] {
        LOCK(wallet->cs_wallet);
        held.set_value();
        timed_out = release_signal.wait_for(std::chrono::milliseconds(500)) == std::future_status::timeout;
    });
    ready.wait();
    QElapsedTimer elapsed;
    elapsed.start();
    bool completed{false};
    QString error;
    PaymasterQt::ExecuteSigningRpcAsync(*gui.walletModel, "getwalletinfo", UniValue{UniValue::VARR}, [] { return true; },
        [&](UniValue result, QString failure) {
            completed = true;
            error = failure;
            if (failure.isEmpty()) QCOMPARE(result.find_value("walletname").get_str(), wallet->GetName());
        });
    QCoreApplication::processEvents();
    const bool completed_while_locked = completed;
    const auto duration = elapsed.elapsed();
    release.set_value();
    holder.join();
    QVERIFY(!completed_while_locked);
    QVERIFY2(!timed_out, qPrintable(QStringLiteral("Signing preflight blocked Qt for %1 ms").arg(duration)));
    qInfo("Paymaster signing preflight returned in %lld ms with cs_wallet held", duration);
    QTRY_VERIFY(completed);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!wallet->IsLocked()); // Do not relock a wallet that was already unlocked.

    QString outcome;
    bool current{true};
    int prompts{0};
    QObject::connect(gui.walletModel.get(), &WalletModel::requireUnlock, [&] {
        ++prompts;
        QCOMPARE(QThread::currentThread(), QCoreApplication::instance()->thread());
        if (outcome == "cancel") return;
        QVERIFY(wallet->Unlock(passphrase));
        if (outcome == "switch") current = false;
        if (outcome == "close") gui.walletModel.reset();
    });
    for (const QString& next : {QStringLiteral("success"), QStringLiteral("rpc_error"), QStringLiteral("cancel"), QStringLiteral("switch"), QStringLiteral("close")}) {
        outcome = next;
        QVERIFY(wallet->Lock());
        current = true;
        completed = false;
        const int before = prompts;
        PaymasterQt::ExecuteSigningRpcAsync(*gui.walletModel, outcome == "rpc_error" ? "unknown-paymaster-test-rpc" : "getwalletinfo",
            UniValue{UniValue::VARR}, [&] { return current; },
            [&](UniValue, QString failure) {
                QVERIFY(wallet->IsLocked()); // Relock precedes delivery, including errors.
                error = failure;
                completed = true;
            });
        QTRY_COMPARE(prompts, before + 1);
        if (outcome == "switch" || outcome == "close") {
            QTRY_VERIFY(wallet->IsLocked());
            QVERIFY(!completed);
        } else {
            QTRY_VERIFY(completed);
            if (outcome == "success") QVERIFY2(error.isEmpty(), qPrintable(error));
            if (outcome == "rpc_error") QVERIFY(!error.isEmpty());
            if (outcome == "cancel") QCOMPARE(error, QStringLiteral("PAYMASTER_WALLET_UNLOCK_CANCELLED"));
        }
    }
}

void PaymasterWidgetTests::paymasterClientDatabaseReadErrorIsActionable()
{
    TestChain100Setup test;
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(
        m_node, test, "qt-paymaster-client-database-error");
    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);

    DigiDollarSendWidget send_widget(mini_gui.platformStyle.get());
    QString title;
    QString message;
    QStringList actions;
    send_widget.setDialogHandlerForTesting(
        [&](QMessageBox::Icon, const QString& dialog_title,
            const QString& dialog_message, QMessageBox::StandardButtons,
            QMessageBox::StandardButton) {
            title = dialog_title;
            message = dialog_message;
            return QMessageBox::Ok;
        });
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasterclientsafetystatus") {
                return PaymasterClientSafetyStatus();
            }
            if (command == "resolvepaymastersession") {
                actions.push_back(QString::fromStdString(params[1].get_str()));
                return PaymasterSessionView(
                    "AWAITING_USER_SIGNATURE", "none", "QUOTED");
            }
            if (command == "senddigidollar") {
                throw std::runtime_error("PAYMASTER_SESSION_DATABASE_READ");
            }
            throw std::runtime_error("unexpected Paymaster RPC");
        });
    send_widget.setWalletModel(mini_gui.walletModel.get());
    send_widget.findChild<PaymasterSendWidget*>()->setPaymasterSessionForTesting(
        QStringLiteral("AWAITING_USER_SIGNATURE"), QStringLiteral("none"),
        true, QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"),
        3.25, QStringLiteral("QUOTED"), QString{},
        {QStringLiteral("refresh"), QStringLiteral("resume")}, true);

    QPushButton* primary = send_widget.findChild<QPushButton*>(
        QStringLiteral("paymasterSessionPrimaryAction"));
    QVERIFY(primary != nullptr);
    primary->click();

    QVERIFY(title.isEmpty());
    QVERIFY(message.isEmpty()); // No modal chain for a failed live attempt.
    auto* notice = send_widget.findChild<QLabel*>("paymasterTransferNotice");
    QVERIFY(notice && !notice->isHidden());
    QVERIFY(notice->text().contains("Wallet data could not be read reliably"));
    QVERIFY(notice->text().contains("reservations and authorizations remain protected"));
    QVERIFY(notice->text().contains("Preserve the wallet backup and debug log"));
    QVERIFY(!notice->text().contains("No payment was sent"));
    QVERIFY(!notice->text().contains("Wallet synchronization status"));
    QVERIFY(send_widget.findChild<QLineEdit*>("addressEdit")->isReadOnly());
    QCOMPARE(actions, (QStringList{"refresh", "refresh"}));
    QCOMPARE(primary->text(), QStringLiteral("Check current status"));
    primary->click();
    QCOMPARE(actions, (QStringList{"refresh", "refresh", "refresh"}));
    send_widget.setPrivacy(true);
    QVERIFY(notice->isHidden());
}

void PaymasterWidgetTests::paymasterClientControlsAreAccessible()
{
    std::unique_ptr<const PlatformStyle> platform_style(
        PlatformStyle::instantiate("other"));
    DigiDollarSendWidget send_widget(platform_style.get());
    QTableWidget* table = send_widget.findChild<QTableWidget*>(
        QStringLiteral("paymasterOffers"));
    QLabel* status = send_widget.findChild<QLabel*>(
        QStringLiteral("paymasterOffersStatus"));
    QPushButton* refresh = send_widget.findChild<QPushButton*>(
        QStringLiteral("refreshPaymasterOffers"));
    QSpinBox* fee_cap = send_widget.findChild<QSpinBox*>(
        QStringLiteral("paymasterFeeCap"));
    QSpinBox* attempts = send_widget.findChild<QSpinBox*>(
        QStringLiteral("paymasterMaximumAttempts"));
    QComboBox* privacy = send_widget.findChild<QComboBox*>(
        QStringLiteral("paymasterPrivacy"));
    QComboBox* selection = send_widget.findChild<QComboBox*>(
        QStringLiteral("paymasterSelection"));
    QVERIFY(table && status && refresh && fee_cap && attempts && privacy && selection);

    QCOMPARE(table->selectionMode(), QAbstractItemView::NoSelection);
    QCOMPARE(table->focusPolicy(), Qt::StrongFocus);
    QVERIFY(table->alternatingRowColors());
    QVERIFY(table->verticalHeader()->isHidden());
    QCOMPARE(table->horizontalHeader()->objectName(),
             QStringLiteral("paymasterOffersHeader"));
    QVERIFY(!table->accessibleName().isEmpty());
    QVERIFY(!table->accessibleDescription().isEmpty());
    QCOMPARE(status->accessibleDescription(), status->text());
    QVERIFY(!refresh->accessibleDescription().isEmpty());
    QVERIFY(!fee_cap->accessibleName().isEmpty());
    QVERIFY(!attempts->accessibleName().isEmpty());
    QVERIFY(!privacy->accessibleName().isEmpty());
    QVERIFY(!selection->accessibleName().isEmpty());
    QCOMPARE(table->horizontalHeaderItem(0)->text(), QStringLiteral("Provider"));
    QCOMPARE(table->horizontalHeaderItem(5)->text(), QStringLiteral("Announcement expires"));

    QAccessibleInterface* interface = QAccessible::queryAccessibleInterface(table);
    QVERIFY(interface != nullptr);
    QCOMPARE(interface->role(), QAccessible::Table);

    table->setRowCount(2);
    table->setItem(0, 0, new QTableWidgetItem(QStringLiteral("Provider A")));
    table->setItem(1, 0, new QTableWidgetItem(QStringLiteral("Provider B")));
    send_widget.resize(1200, 900);
    send_widget.show();
    QFrame* advanced = send_widget.findChild<QFrame*>(
        QStringLiteral("advancedPaymasterSettings"));
    QVERIFY(advanced != nullptr);
    advanced->show();
    table->show();
    QCoreApplication::processEvents();
    table->setCurrentCell(0, 0);
    QTest::keyClick(table, Qt::Key_Down);
    QCOMPARE(table->currentRow(), 1);
}

void PaymasterWidgetTests::paymasterOfferTableRendersGreenTheme()
{
    struct RenderStats {
        bool stylesheet_loaded{false};
        bool table_visible{false};
        int total_pixels{0};
        int green_pixels{0};
        int blue_pixels{0};
    };

    const QString original_stylesheet = qApp->styleSheet();
    const QPalette original_palette = qApp->palette();
    const auto render_theme = [](const QString& resource) {
        RenderStats stats;
        QFile file(resource);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return stats;
        stats.stylesheet_loaded = true;
        qApp->setStyleSheet(QString::fromUtf8(file.readAll()));

        std::unique_ptr<const PlatformStyle> platform_style(
            PlatformStyle::instantiate("other"));
        DigiDollarSendWidget send_widget(platform_style.get());
        QRadioButton* paymaster = send_widget.findChild<QRadioButton*>(
            QStringLiteral("feeFundingPaymaster"));
        QPushButton* advanced_toggle = send_widget.findChild<QPushButton*>(
            QStringLiteral("advancedPaymasterSettingsToggle"));
        QTableWidget* table = send_widget.findChild<QTableWidget*>(
            QStringLiteral("paymasterOffers"));
        if (!paymaster || !advanced_toggle || !table) return stats;
        paymaster->setChecked(true);
        advanced_toggle->setChecked(true);
        table->setRowCount(1);
        table->setItem(0, 0, new QTableWidgetItem(QStringLiteral("Provider")));
        send_widget.resize(1500, 1200);
        send_widget.show();
        table->resize(1200, 160);
        QCoreApplication::processEvents();
        QTest::qWait(25);
        stats.table_visible = table->isVisibleTo(&send_widget);

        QHeaderView* horizontal_header = table->horizontalHeader();
        const QImage header = horizontal_header->grab().toImage()
                                  .convertToFormat(QImage::Format_RGB32);
        // The minimal Qt platform can leave an unpainted viewport strip after
        // the last section. Restrict the sample to the actual header sections
        // so that the window size does not dilute their rendered colour.
        const int painted_width = std::min(header.width(), horizontal_header->length());
        for (int y = 1; y + 1 < header.height(); ++y) {
            for (int x = 1; x + 1 < painted_width; ++x) {
                const QColor color = QColor::fromRgb(header.pixel(x, y));
                ++stats.total_pixels;
                if (color.green() > color.red() + 20 &&
                    color.green() > color.blue() + 10) {
                    ++stats.green_pixels;
                }
                if (color.blue() > color.green() + 30) {
                    ++stats.blue_pixels;
                }
            }
        }
        return stats;
    };

    const RenderStats light = render_theme(QStringLiteral(":/css/light"));
    const RenderStats dark = render_theme(QStringLiteral(":/css/dark"));
    qApp->setStyleSheet(original_stylesheet);
    qApp->setPalette(original_palette);
    QCoreApplication::processEvents();

    const auto require_green_header = [](const RenderStats& stats,
                                         const QString& theme) {
        QVERIFY2(stats.stylesheet_loaded,
                 qPrintable(QStringLiteral("could not load %1 stylesheet resource").arg(theme)));
        QVERIFY2(stats.table_visible,
                 qPrintable(QStringLiteral("Paymaster offer table was not visible under %1").arg(theme)));
        QVERIFY(stats.total_pixels > 0);
        QVERIFY2(stats.green_pixels * 100 >= stats.total_pixels * 40,
                 qPrintable(QStringLiteral(
                     "%1 rendered Paymaster header is not predominantly green (%2/%3 green, %4 blue pixels)")
                                .arg(theme)
                                .arg(stats.green_pixels)
                                .arg(stats.total_pixels)
                                .arg(stats.blue_pixels)));
        QVERIFY2(stats.blue_pixels * 100 < stats.total_pixels * 5,
                 qPrintable(QStringLiteral(
                     "%1 rendered Paymaster header leaked the DGB blue palette (%2/%3 blue pixels)")
                                .arg(theme)
                                .arg(stats.blue_pixels)
                                .arg(stats.total_pixels)));
    };
    require_green_header(light, QStringLiteral("light"));
    require_green_header(dark, QStringLiteral("dark"));
}

void PaymasterWidgetTests::paymasterGuidedSetupRendersConsistentTheme()
{
    struct RenderStats {
        bool wizard_opened{false};
        bool expected_local_theme{false};
        bool scroll_visible{false};
        bool surfaces_use_qss{false};
        bool native_fill_disabled{false};
        bool offer_layout{false};
        bool reserve_layout{false};
        bool refill_independent_of_safety{false};
        int total_pixels{0};
        int dark_pixels{0};
        int light_pixels{0};
    };

    const QString original_stylesheet = qApp->styleSheet();
    const QPalette original_palette = qApp->palette();
    qApp->setStyleSheet(QString{});

    const auto render_theme = [&](const QColor& window, const QColor& text,
                                  const QString& expected_background) {
        RenderStats stats;
        QPalette palette = original_palette;
        palette.setColor(QPalette::Window, window);
        palette.setColor(QPalette::WindowText, text);
        palette.setColor(QPalette::Base, window);
        palette.setColor(QPalette::Text, text);
        qApp->setPalette(palette);

        std::unique_ptr<const PlatformStyle> platform_style(
            PlatformStyle::instantiate("other"));
        DigiDollarTab tab(platform_style.get());
        QPushButton* guided_setup = tab.findChild<QPushButton*>(
            QStringLiteral("paymasterChooseGuidedSetup"));
        if (!guided_setup) return stats;

        QTimer::singleShot(0, [&] {
            auto* wizard = qobject_cast<QWizard*>(QApplication::activeModalWidget());
            if (!wizard || wizard->objectName() != QLatin1String("PaymasterSetupWizard")) {
                wizard = nullptr;
                for (QWidget* widget : QApplication::topLevelWidgets()) {
                    auto* candidate = qobject_cast<QWizard*>(widget);
                    if (candidate &&
                        candidate->objectName() == QLatin1String("PaymasterSetupWizard")) {
                        wizard = candidate;
                        break;
                    }
                }
            }
            if (!wizard) return;

            stats.wizard_opened = true;
            stats.expected_local_theme = wizard->styleSheet().contains(
                expected_background, Qt::CaseInsensitive);
            QScrollArea* scroll = wizard->findChild<QScrollArea*>(
                QStringLiteral("paymasterSetupRequirementsScroll"));
            QWidget* contents = wizard->findChild<QWidget*>(
                QStringLiteral("paymasterSetupRequirementsContent"));
            QFrame* wallet_card = wizard->findChild<QFrame*>(
                QStringLiteral("paymasterSetupWalletCard"));
            if (scroll && contents && wallet_card) {
                QCoreApplication::processEvents();
                stats.scroll_visible = scroll->isVisibleTo(wizard);
                stats.surfaces_use_qss =
                    scroll->testAttribute(Qt::WA_StyledBackground) &&
                    scroll->viewport()->testAttribute(Qt::WA_StyledBackground) &&
                    contents->testAttribute(Qt::WA_StyledBackground);
                stats.native_fill_disabled =
                    !scroll->viewport()->autoFillBackground() &&
                    !contents->autoFillBackground();

                const QImage image = scroll->viewport()->grab().toImage()
                                         .convertToFormat(QImage::Format_RGB32);
                for (int y = 1; y + 1 < image.height(); ++y) {
                    for (int x = 1; x + 1 < image.width(); ++x) {
                        const QColor color = QColor::fromRgb(image.pixel(x, y));
                        ++stats.total_pixels;
                        if (color.lightness() < 100) ++stats.dark_pixels;
                        if (color.lightness() > 210) ++stats.light_pixels;
                    }
                }
            }
            auto* offer = wizard->findChild<QScrollArea*>("paymasterSetupOfferScroll");
            for (const int id : wizard->pageIds()) {
                if (wizard->page(id)->objectName() == QLatin1String("paymasterSetupOfferPage")) {
                    wizard->setStartId(id);
                    wizard->restart();
                    break;
                }
            }
            QCoreApplication::processEvents();
            stats.offer_layout = offer && offer->isVisibleTo(wizard) && offer->widgetResizable() &&
                !offer->widget()->autoFillBackground() && !offer->viewport()->autoFillBackground() &&
                offer->horizontalScrollBar()->maximum() == 0 &&
                offer->widget()->palette().color(QPalette::Window) == QColor(expected_background);
            const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_SETUP_SCREENSHOT");
            if (!screenshot.isEmpty()) wizard->grab().save(screenshot + "-" + expected_background.mid(1) + ".png");
            auto* reserve_preset = wizard->findChild<QComboBox*>("paymasterSetupReservePreset");
            auto* manual = wizard->findChild<QWidget*>("paymasterSetupManualReserveTargets");
            auto* refill_fee = wizard->findChild<QLineEdit*>("paymasterSetupCustomMaintenancePerTransaction");
            auto* safety_profile = wizard->findChild<QComboBox*>("paymasterSetupSafetyProfile");
            auto* liquidity_scroll = wizard->findChild<QScrollArea*>("paymasterSetupLiquidityScroll");
            if (reserve_preset && manual && refill_fee && safety_profile && liquidity_scroll) {
                reserve_preset->setCurrentIndex(reserve_preset->findData(3));
                safety_profile->setCurrentIndex(safety_profile->findData(QStringLiteral("conservative")));
                stats.refill_independent_of_safety = refill_fee->text() == QLatin1String("0.75000000");
                for (int id : wizard->pageIds()) {
                    if (wizard->page(id)->objectName() == QLatin1String("paymasterSetupLiquidityPage")) {
                        wizard->setStartId(id);
                        wizard->restart();
                        break;
                    }
                }
                QCoreApplication::processEvents();
                stats.reserve_layout = reserve_preset->isVisibleTo(wizard) && !manual->isVisibleTo(wizard) &&
                    refill_fee->isVisibleTo(wizard) && liquidity_scroll->horizontalScrollBar()->maximum() == 0;
                if (!screenshot.isEmpty()) wizard->grab().save(screenshot + "-reserves-" + expected_background.mid(1) + ".png");
            }
            wizard->reject();
        });
        guided_setup->click();
        return stats;
    };

    const RenderStats dark = render_theme(
        QColor(QStringLiteral("#0b2419")), QColor(QStringLiteral("#ffffff")),
        QStringLiteral("#0b2419"));
    const RenderStats light = render_theme(
        QColor(QStringLiteral("#ffffff")), QColor(QStringLiteral("#123f2b")),
        QStringLiteral("#eef9f2"));

    qApp->setStyleSheet(original_stylesheet);
    qApp->setPalette(original_palette);
    QCoreApplication::processEvents();

    const auto require_common_contract = [](const RenderStats& stats,
                                            const QString& theme) {
        QVERIFY2(stats.wizard_opened,
                 qPrintable(QStringLiteral("Paymaster setup wizard did not open under %1").arg(theme)));
        QVERIFY2(stats.expected_local_theme,
                 qPrintable(QStringLiteral("Paymaster setup wizard selected the wrong %1 theme").arg(theme)));
        QVERIFY2(stats.scroll_visible,
                 qPrintable(QStringLiteral("Paymaster setup content was not visible under %1").arg(theme)));
        QVERIFY2(stats.surfaces_use_qss,
                 qPrintable(QStringLiteral("Paymaster setup surfaces bypassed QSS under %1").arg(theme)));
        QVERIFY2(stats.native_fill_disabled,
                 qPrintable(QStringLiteral("Paymaster setup leaked a native background under %1").arg(theme)));
        QVERIFY(stats.total_pixels > 0);
        QVERIFY2(stats.offer_layout, qPrintable(theme));
        QVERIFY2(stats.reserve_layout, qPrintable(theme));
        QVERIFY2(stats.refill_independent_of_safety, qPrintable(theme));
    };
    require_common_contract(dark, QStringLiteral("dark"));
    require_common_contract(light, QStringLiteral("light"));

    QVERIFY2(dark.dark_pixels * 100 >= dark.total_pixels * 60,
             qPrintable(QStringLiteral(
                 "dark Paymaster setup surface was not predominantly dark (%1/%2 dark, %3 light pixels)")
                            .arg(dark.dark_pixels)
                            .arg(dark.total_pixels)
                            .arg(dark.light_pixels)));
    QVERIFY2(dark.light_pixels * 100 < dark.total_pixels * 25,
             qPrintable(QStringLiteral(
                 "dark Paymaster setup leaked a large light surface (%1/%2 light pixels)")
                            .arg(dark.light_pixels)
                            .arg(dark.total_pixels)));
    QVERIFY2(light.light_pixels * 100 >= light.total_pixels * 60,
             qPrintable(QStringLiteral(
                 "light Paymaster setup surface was not predominantly light (%1/%2 light, %3 dark pixels)")
                            .arg(light.light_pixels)
                            .arg(light.total_pixels)
                            .arg(light.dark_pixels)));
}

void PaymasterWidgetTests::paymasterGuidedSetupBoundsSafetyAndRetriesFailedStep_data()
{
    QTest::addColumn<bool>("deferred_funding");
    QTest::addColumn<bool>("encrypted_start");
    QTest::addColumn<QString>("wallet_change_stage");
    QTest::newRow("already-funded") << false << false << QString{};
    QTest::newRow("disabled-provider-accepted-pending") << true << false << QString{};
    QTest::newRow("encrypted-start") << true << true << QString{};
    QTest::newRow("lost-successful-safety-reply") << false << false << QStringLiteral("lost-safety");
    QTest::newRow("wallet-change-open-wizard") << false << false << QStringLiteral("open");
    QTest::newRow("wallet-change-pending-preview") << false << false << QStringLiteral("preview");
    QTest::newRow("privacy-pending-read-success") << false << false << QStringLiteral("privacy-read-success");
    QTest::newRow("privacy-pending-read-error") << false << false << QStringLiteral("privacy-read-error");
    QTest::newRow("privacy-started-mutation-success") << false << false << QStringLiteral("privacy-mutation-success");
    QTest::newRow("privacy-started-mutation-error") << false << false << QStringLiteral("privacy-mutation-error");
    QTest::newRow("wallet-change-pending-read-success") << false << false << QStringLiteral("wallet-read-success");
    QTest::newRow("wallet-change-pending-read-error") << false << false << QStringLiteral("wallet-read-error");
    QTest::newRow("wallet-change-started-mutation-success") << false << false << QStringLiteral("wallet-mutation-success");
    QTest::newRow("wallet-change-started-mutation-error") << false << false << QStringLiteral("wallet-mutation-error");
}

void PaymasterWidgetTests::paymasterGuidedSetupBoundsSafetyAndRetriesFailedStep()
{
    QFETCH(bool, deferred_funding);
    QFETCH(bool, encrypted_start);
    QFETCH(QString, wallet_change_stage);
    int operating_unlocks{0}, reviewed_starts{0};
    bool operating_default_seen{false};
    bool missing_funding = deferred_funding;
    UniValue setup_preparation;
    QVERIFY(setup_preparation.read(R"({"asset":"dd_carrier","kind":"preparation","state":"pending_creation",
        "error":"PAYMASTER_POOL_WAITING_FUNDS","required_output_cents":600,"confirmed_available_cents":100,
        "capital_shortfall_cents":500,"pending_cents":500,"confirmed_available_satoshis":5000000,
        "maximum_fee_satoshis":20000000})"));
    int pool_approvals{0};
    bool funding_approved_while_disabled{false};
    TestChain100Setup test;
    for (int i = 0; i < 5; ++i) {
        test.CreateAndProcessBlock({},
            GetScriptForRawPubKey(test.coinbaseKey.GetPubKey()));
    }
    auto wallet_loader = interfaces::MakeWalletLoader(
        *test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = wallet_loader.get();
    m_node.setContext(&test.m_node);
    const std::shared_ptr<wallet::CWallet>& wallet =
        SetupDescriptorsWallet(m_node, test, "qt-paymaster-guided-retry");

    DigiDollarMiniGUI mini_gui(m_node);
    mini_gui.initModelForWallet(m_node, wallet);
    DigiDollarTab tab(mini_gui.platformStyle.get());

    int operating_policy_attempts{0};
    int safety_attempts{0};
    UniValue advertised_policy;
    UniValue last_preview_policy;
    UniValue safety_policy;
    UniValue liquidity_policy;
    QList<UniValue> safety_payloads;
    QList<bool> enabled_requests;
    QStringList setup_write_order;
    bool fail_safety_snapshot{true};
    bool malformed_safety_snapshot{false};
    bool malformed_liquidity_snapshot{false};
    bool rpc_settings_present{false};
    bool rpc_enabled{false};
    bool rpc_running{false};
    bool rpc_ready{false};
    bool malformed_provider_snapshot{false};
    int mutation_rpc_calls{0};
    std::string rpc_operation_mode{"automatic"};
    bool rpc_autostart{false};
    const auto suggested_liquidity_policy = [] {
        UniValue policy{UniValue::VOBJ};
        policy.pushKV("automatic_replenishment", true);
        policy.pushKV("paid_maintenance_approved", false);
        policy.pushKV("target_admission_dgb", 3);
        policy.pushKV("target_operational_dgb", 1);
        policy.pushKV("target_admission_carriers", 0);
        policy.pushKV("target_operational_carriers", 0);
        policy.pushKV(
            "maximum_maintenance_fee_per_transaction_satoshis", 20000000);
        policy.pushKV(
            "maximum_maintenance_fee_per_hour_satoshis", 200000000);
        policy.pushKV(
            "maximum_maintenance_fee_per_day_satoshis", 1000000000);
        return policy;
    };
    const auto setup_rpc =
        [&](const std::string& command, const UniValue& params) {
            if (command == "startpaymaster" ||
                command == "setpaymasterenabled" ||
                (command == "preparepaymasterpool" && params[0].find_value("execute").isTrue()) ||
                command == "rebalancepaymasterpool") {
                ++mutation_rpc_calls;
            }
            if (command == "getpaymasterinfo" || command == "getpaymasteroperatorinfo") {
                UniValue result{UniValue::VOBJ};
                result.pushKV("wallet_eligible", true);
                result.pushKV("settings_present", rpc_settings_present);
                result.pushKV("provider_id",
                              "1111111111111111111111111111111111111111111111111111111111111111");
                result.pushKV("enabled", rpc_enabled);
                result.pushKV("running", rpc_running);
                result.pushKV("ready", rpc_ready);
                result.pushKV("wallet_locked", false);
                result.pushKV("pool_ready", !missing_funding);
                result.pushKV("operation_mode", rpc_operation_mode);
                if (malformed_provider_snapshot) {
                    result.pushKV("autostart", "not-a-boolean");
                } else {
                    result.pushKV("autostart", rpc_autostart);
                }
                result.pushKV("service_state",
                              rpc_running ? "active" : "stopped");
                UniValue service_queue{UniValue::VOBJ};
                service_queue.pushKV("waiting_requests", 0);
                service_queue.pushKV("waiting_submits", 0);
                result.pushKV("service_queue", std::move(service_queue));
                UniValue pool{UniValue::VOBJ};
                pool.pushKV("entries", 0);
                pool.pushKV("reserved", 0);
                pool.pushKV("admission_dgb", 0);
                pool.pushKV("admission_carriers", 0);
                pool.pushKV("operational_dgb", 0);
                pool.pushKV("operational_carriers", 0);
                pool.pushKV("complete_operational_slots", 0);
                result.pushKV("pool", std::move(pool));
                result.pushKV("readiness_errors", UniValue{UniValue::VARR});
                if (advertised_policy.isObject()) {
                    result.pushKV("policy", advertised_policy);
                }
                if (command == "getpaymasteroperatorinfo") {
                    UniValue aggregate{UniValue::VOBJ}, safety{UniValue::VOBJ};
                    aggregate.pushKV("schema_version", 1);
                    aggregate.pushKV("network", "regtest");
                    aggregate.pushKV("wallet", "qt-paymaster-guided-retry");
                    aggregate.pushKV("wallet_generation", "fixture-load");
                    if (fail_safety_snapshot) throw std::runtime_error("injected safety snapshot unavailable");
                    auto liquidity = PaymasterLiquidityStatus(missing_funding ? "replenishing_liquidity" : "ready",
                        liquidity_policy.isObject(), true, missing_funding ? 1 : 0);
                    liquidity.pushKV("policy", malformed_liquidity_snapshot ? UniValue{UniValue::VOBJ} :
                        liquidity_policy.isObject() ? liquidity_policy : suggested_liquidity_policy());
                    result.pushKV("liquidity", liquidity);
                    UniValue preparation{UniValue::VARR};
                    if (missing_funding && pool_approvals > 0) preparation.push_back(setup_preparation);
                    result.pushKV("preparation", preparation);
                    result.pushKV("active_operations", preparation);
                    aggregate.pushKV("unlocked_until", 0);
                    aggregate.pushKV("encrypted", encrypted_start);
                    aggregate.pushKV("observed_at", QDateTime::currentSecsSinceEpoch());
                    UniValue diagnostic, diagnostics{UniValue::VARR};
                    diagnostic.read(R"({"code":"PAYMASTER_LOCAL_READY","state":"ready","action":"start","area":"service"})");
                    diagnostics.push_back(diagnostic);
                    aggregate.pushKV("diagnostics", diagnostics);
                    aggregate.pushKV("provider", result);
                    safety.pushKV("configured", malformed_safety_snapshot || safety_policy.isObject());
                    if (malformed_safety_snapshot || safety_policy.isObject()) safety.pushKV("policy", malformed_safety_snapshot ? UniValue{UniValue::VOBJ} : safety_policy);
                    UniValue usage;
                    usage.read(R"({"reserved_network_fee_satoshis":0,"spent_network_fee_last_hour_satoshis":0,"spent_network_fee_last_day_satoshis":0,"active_quotes":0,"completed_last_hour":0,"completed_last_day":0,"can_accept_minimum_quote":true,"errors":[]})");
                    for (const auto* name : {"user_paid", "public_sponsored", "restricted_sponsored"}) safety.pushKV(name, usage);
                    aggregate.pushKV("safety", safety);
                    return aggregate;
                }
                return result;
            }
            if (command == "getpaymasterliquiditystatus") {
                UniValue result{UniValue::VOBJ};
                if (malformed_liquidity_snapshot) {
                    result.pushKV("policy_configured", true);
                    result.pushKV(
                        "targets_satisfy_provider_policy", true);
                    result.pushKV("policy", UniValue{UniValue::VOBJ});
                    return result;
                }
                const bool configured = liquidity_policy.isObject();
                const UniValue policy = configured
                    ? liquidity_policy
                    : suggested_liquidity_policy();
                result.pushKV("policy_configured", configured);
                result.pushKV("policy", policy);
                result.pushKV("targets_satisfy_provider_policy", true);
                result.pushKV(
                    "maintenance_state",
                    configured ? "ready"
                               : "waiting_for_maintenance_approval");
                const auto add_slot = [&](const char* name,
                                          const char* target_name) {
                    const int target =
                        policy.find_value(target_name).getInt<int>();
                    result.pushKV(
                        name,
                        PaymasterLiquiditySlotStatus(
                            target, 0, 0, target));
                };
                add_slot("admission_dgb", "target_admission_dgb");
                add_slot("operational_dgb", "target_operational_dgb");
                add_slot("admission_carriers",
                         "target_admission_carriers");
                add_slot("operational_carriers",
                         "target_operational_carriers");
                result.pushKV("maintenance_fee_reserved_satoshis", 0);
                result.pushKV("maintenance_fee_planned_satoshis", 0);
                result.pushKV("maintenance_fee_broadcast_satoshis", 0);
                result.pushKV(
                    "maintenance_fee_spent_last_hour_satoshis", 0);
                result.pushKV(
                    "maintenance_fee_spent_last_day_satoshis", 0);
                result.pushKV("carrier_base_cents", 0);
                result.pushKV("carrier_withdrawable_excess_cents", 0);
                result.pushKV("readiness_errors", UniValue{UniValue::VARR});
                return result;
            }
            if (command == "getpaymasterpoolinfo") {
                UniValue result{UniValue::VOBJ};
                result.pushKV("pool", UniValue{UniValue::VARR});
                return result;
            }
            if (command == "getpaymastersafetystatus") {
                if (fail_safety_snapshot) {
                    throw std::runtime_error("injected safety snapshot unavailable");
                }
                UniValue result{UniValue::VOBJ};
                if (malformed_safety_snapshot) {
                    result.pushKV("configured", true);
                    result.pushKV("policy", UniValue{UniValue::VOBJ});
                    return result;
                }
                const bool configured = safety_policy.isObject();
                result.pushKV("configured", configured);
                if (configured) result.pushKV("policy", safety_policy);
                return result;
            }
            if (command == "getpaymasterclientsafetystatus") {
                UniValue result{UniValue::VOBJ};
                result.pushKV("configured", false);
                return result;
            }
            if (command == "walletpassphrase") {
                if (params[1].getInt<int64_t>() != 0 || !params[2].isTrue()) throw std::runtime_error("Expected continuous operating unlock");
                ++operating_unlocks;
                return UniValue{};
            }
            if (command == "startpaymaster") {
                if (operating_unlocks != 1 || !params[0].find_value("wait_for_readiness").isTrue()) throw std::runtime_error("Expected operating unlock before reviewed start");
                ++reviewed_starts;
                UniValue result{UniValue::VOBJ};
                result.pushKV("start_requested", true);
                result.pushKV("running", false);
                return result;
            }
            if (command == "stoppaymaster") {
                if (!params[0].find_value("persistent").isTrue() || !params[0].find_value("pause_setup").isTrue()) throw std::runtime_error("Expected persistent setup pause");
                setup_write_order.push_back(QString::fromStdString(command));
                rpc_enabled = false;
                rpc_autostart = false;
                rpc_running = false;
                UniValue result{UniValue::VOBJ};
                result.pushKV("running", false);
                return result;
            }
            if (command == "setpaymasterpolicy") {
                ++operating_policy_attempts;
                setup_write_order.push_back(QString::fromStdString(command));
                advertised_policy = params[0];
                UniValue result = params[0];
                result.pushKV(
                    "policy_hash",
                    "3333333333333333333333333333333333333333333333333333333333333333");
                return result;
            }
            if (command == "setpaymastersafetypolicy") {
                ++safety_attempts;
                setup_write_order.push_back(QString::fromStdString(command));
                safety_payloads.push_back(params[0]);
                if (safety_attempts == 1) {
                    // The write succeeded but its reply was lost. A retry must
                    // observe these saved values without issuing it again.
                    if (wallet_change_stage == QLatin1String("lost-safety")) safety_policy = params[0];
                    throw std::runtime_error("injected safety retry");
                }
                safety_policy = params[0];
                UniValue result = params[0];
                result.pushKV("updated_at", safety_attempts);
                return result;
            }
            if (command == "setpaymasterenabled") {
                setup_write_order.push_back(QString::fromStdString(command));
                enabled_requests.push_back(params[0].get_bool());
                rpc_settings_present = true;
                rpc_enabled = params[0].get_bool();
                if (!rpc_enabled) rpc_running = false;
                UniValue result{UniValue::VOBJ};
                result.pushKV("enabled", params[0].get_bool());
                return result;
            }
            if (command == "setpaymasterliquiditypolicy") {
                setup_write_order.push_back(QString::fromStdString(command));
                liquidity_policy = params[0];
                UniValue result = params[0];
                result.pushKV("updated_at", 1234);
                return result;
            }
            if (command == "setpaymasterruntimesettings") {
                setup_write_order.push_back(QString::fromStdString(command));
                rpc_operation_mode =
                    params[0].find_value("operation_mode").get_str();
                rpc_autostart = params[0].find_value("autostart").get_bool();
                return params[0];
            }
            if (command == "preparepaymasterpool") {
                if (params[0].find_value("preview_policy").isObject()) last_preview_policy = params[0].find_value("preview_policy");
                UniValue result{UniValue::VOBJ};
                result.pushKV("preview_only", params[0].find_value("preview_policy").isObject());
                result.pushKV("accepted", params[0].find_value("execute").isTrue());
                result.pushKV("cancelled", false);
                result.pushKV("preparation", UniValue{UniValue::VARR});
                result.pushKV("maximum_fee_satoshis", 20000000);
                result.pushKV("maximum_total_fee_satoshis", 20000000);
                result.pushKV("executed", false);
                result.pushKV(
                    "plan_id",
                    "4444444444444444444444444444444444444444444444444444444444444444");
                result.pushKV("admission_dgb_slots",
                              params[0].find_value(
                                  "admission_dgb_slots").getInt<int>());
                result.pushKV("operational_dgb_slots",
                              params[0].find_value(
                                  "operational_dgb_slots").getInt<int>());
                result.pushKV("admission_carrier_slots",
                              params[0].find_value(
                                  "admission_carrier_slots").getInt<int>());
                result.pushKV("operational_carrier_slots",
                              params[0].find_value(
                                  "operational_carrier_slots").getInt<int>());
                if (params[0].find_value("execute").isTrue()) {
                    ++pool_approvals;
                    funding_approved_while_disabled = !rpc_enabled && !rpc_running;
                }
                result.pushKV("missing_admission_dgb_slots", missing_funding ? 1 : 0);
                result.pushKV("missing_operational_dgb_slots", 0);
                result.pushKV("missing_admission_carrier_slots", 0);
                result.pushKV("missing_operational_carrier_slots", 0);
                result.pushKV("admission_dgb_satoshis_each", 10000000);
                result.pushKV("operational_dgb_satoshis_each", 10000000);
                result.pushKV("carrier_cents_each", 100);
                result.pushKV("total_output_satoshis", 0);
                result.pushKV("total_carrier_cents", 0);
                return result;
            }
            throw std::runtime_error("injected unrelated status unavailable");
        };
    tab.setPaymasterRpcExecutorForTesting(setup_rpc);
    tab.setWalletModel(mini_gui.walletModel.get());
    tab.setClientModel(mini_gui.clientModel.get());

    QPushButton* guided_setup = tab.findChild<QPushButton*>(
        QStringLiteral("paymasterChooseGuidedSetup"));
    QVERIFY(guided_setup != nullptr);

    QLabel* provider_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterProviderStatus"));
    QVERIFY(provider_status != nullptr);
    guided_setup->click();
    QVERIFY(provider_status->text().contains(QStringLiteral(
        "complete, exactly representable safety and liquidity snapshots")));
    QCOMPARE(operating_policy_attempts, 0);
    QCOMPARE(safety_attempts, 0);

    fail_safety_snapshot = false;
    malformed_safety_snapshot = true;
    tab.setWalletModel(mini_gui.walletModel.get());
    guided_setup->click();
    QVERIFY(provider_status->text().contains(QStringLiteral(
        "complete, exactly representable safety and liquidity snapshots")));
    QCOMPARE(operating_policy_attempts, 0);
    QCOMPARE(safety_attempts, 0);

    malformed_safety_snapshot = false;
    malformed_liquidity_snapshot = true;
    tab.setWalletModel(mini_gui.walletModel.get());
    guided_setup->click();
    QVERIFY(provider_status->text().contains(QStringLiteral(
        "complete, exactly representable safety and liquidity snapshots")));
    QCOMPARE(operating_policy_attempts, 0);
    QCOMPARE(safety_attempts, 0);

    malformed_liquidity_snapshot = false;
    malformed_provider_snapshot = true;
    tab.setWalletModel(mini_gui.walletModel.get());
    guided_setup->click();
    QVERIFY(provider_status->text().contains(QStringLiteral(
        "complete, exactly representable safety and liquidity snapshots")));
    QCOMPARE(operating_policy_attempts, 0);
    QCOMPARE(safety_attempts, 0);

    malformed_provider_snapshot = false;
    tab.setWalletModel(mini_gui.walletModel.get());

    if (wallet_change_stage.startsWith(QLatin1String("privacy-")) ||
        wallet_change_stage.startsWith(QLatin1String("wallet-"))) {
        auto* panel = static_cast<DigiDollarPaymasterWidget*>(
            tab.findChild<QWidget*>(QStringLiteral("paymasterWidget")));
        QVERIFY(panel);
        const bool pending_mutation = wallet_change_stage.contains(QLatin1String("mutation"));
        const bool failed_reply = wallet_change_stage.endsWith(QLatin1String("error"));
        const bool switch_wallet = wallet_change_stage.startsWith(QLatin1String("wallet-"));
        QPointer<QWizard> wizard_guard;
        DigiDollarPaymasterWidget::RpcCallback late_reply;
        UniValue reply;
        bool execution_pending{false};
        bool unexpected_rpc{false};
        int calls{0};
        QTimer::singleShot(0, &tab, [&] {
            auto* wizard = qobject_cast<QWizard*>(QApplication::activeModalWidget());
            QVERIFY(wizard);
            wizard_guard = wizard;
            auto* confirmation = wizard->findChild<QCheckBox*>("paymasterSetupWalletConfirmation");
            auto* approval = wizard->findChild<QCheckBox*>("paymasterSetupMaintenanceApproval");
            auto* review = wizard->findChild<QWizardPage*>("paymasterSetupReviewPage");
            auto* progress = wizard->findChild<QWizardPage*>("paymasterSetupProgressPage");
            QVERIFY(confirmation && approval && review && progress);
            confirmation->setChecked(true);
            for (int page_guard{0}; wizard->currentPage() != review && page_guard < 10; ++page_guard) wizard->next();
            QCOMPARE(wizard->currentPage(), review);
            approval->setChecked(true);
            QVERIFY(review->isComplete());
            panel->setAsyncRpcExecutorForTesting(
                [&](const std::string& command, const UniValue& params, DigiDollarPaymasterWidget::RpcCallback callback) {
                    ++calls;
                    if (pending_mutation && command == "getpaymasteroperatorinfo" && !late_reply) {
                        callback(setup_rpc(command, params), {});
                        return;
                    }
                    const std::string expected = pending_mutation ? "setpaymasterpolicy" : "getpaymasteroperatorinfo";
                    if (late_reply || command != expected) {
                        unexpected_rpc = true;
                        return;
                    }
                    // Execute the mock operation before delaying its receipt.
                    // Privacy must not undo or repeat this durable step.
                    reply = setup_rpc(command, params);
                    late_reply = std::move(callback);
                });
            wizard->next();
            execution_pending = wizard->currentPage() == progress && bool(late_reply);
            if (switch_wallet) tab.setWalletModel(nullptr);
            else panel->setPrivacy(true);
            QVERIFY(!wizard->isVisible());
        });
        guided_setup->click();
        QVERIFY(execution_pending);
        QVERIFY(wizard_guard.isNull());
        QVERIFY(!unexpected_rpc);
        QVERIFY(late_reply);
        QCOMPARE(operating_policy_attempts, pending_mutation ? 1 : 0);
        const auto writes_before_reply = setup_write_order;
        const int calls_before_reply = calls;
        auto callback = std::move(late_reply);
        callback(failed_reply ? UniValue{} : reply,
                 failed_reply ? QStringLiteral("injected delayed setup failure") : QString{});
        QCoreApplication::processEvents();
        QCOMPARE(calls, calls_before_reply);
        QCOMPARE(setup_write_order, writes_before_reply);
        QCOMPARE(safety_attempts, 0);
        QCOMPARE(pool_approvals, 0);
        // The panel must leave its busy state after discarding the dead UI
        // continuation and permit an ordinary authoritative refresh again.
        int refreshed{0};
        panel->setAsyncRpcExecutorForTesting({});
        panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasteroperatorinfo") ++refreshed;
            return setup_rpc(command, params);
        });
        if (switch_wallet) tab.setWalletModel(mini_gui.walletModel.get());
        else panel->setPrivacy(false);
        QVERIFY(refreshed > 0);
        QCOMPARE(setup_write_order, writes_before_reply);
        return;
    }

    // The lost-safety row exercises the full saved-write/retry assertions below;
    // only the two explicit wallet-change rows belong to this early-return path.
    if (wallet_change_stage == QLatin1String("open") || wallet_change_stage == QLatin1String("preview")) {
        auto* panel = static_cast<DigiDollarPaymasterWidget*>(
            tab.findChild<QWidget*>(QStringLiteral("paymasterWidget")));
        QVERIFY(panel);
        QPointer<QWizard> wizard_guard;
        DigiDollarPaymasterWidget::RpcCallback late_preview;
        UniValue preview_reply;
        int preview_requests{0};
        bool unexpected_rpc{false};
        bool wizard_closed{false};
        bool preview_was_pending{false};
        bool stale_preview_ignored{false};
        QTimer::singleShot(0, &tab, [&] {
            auto* wizard = qobject_cast<QWizard*>(QApplication::activeModalWidget());
            if (!wizard || wizard->objectName() != QLatin1String("PaymasterSetupWizard")) return;
            wizard_guard = wizard;
            auto* review_page = wizard->findChild<QWizardPage*>("paymasterSetupReviewPage");
            auto* preview_status = wizard->findChild<QLabel*>("paymasterSetupLiquidityPreviewStatus");
            if (wallet_change_stage == QLatin1String("preview")) {
                auto* wallet_confirmation = wizard->findChild<QCheckBox*>("paymasterSetupWalletConfirmation");
                auto* approval = wizard->findChild<QCheckBox*>("paymasterSetupMaintenanceApproval");
                if (!wallet_confirmation || !approval || !review_page || !preview_status) {
                    wizard->reject();
                    return;
                }
                panel->setAsyncRpcExecutorForTesting(
                    [&](const std::string& command, const UniValue& params, DigiDollarPaymasterWidget::RpcCallback callback) {
                        if (command != "preparepaymasterpool" ||
                            !params[0].find_value("preview_policy").isObject() ||
                            params[0].find_value("execute").isTrue() || late_preview) {
                            unexpected_rpc = true;
                            return;
                        }
                        ++preview_requests;
                        preview_reply = setup_rpc(command, params);
                        late_preview = std::move(callback);
                    });
                wallet_confirmation->setChecked(true);
                for (int page_guard{0}; wizard->currentPage() != review_page && page_guard < 10; ++page_guard) {
                    wizard->next();
                }
                approval->setChecked(true);
                preview_was_pending = wizard->currentPage() == review_page &&
                    late_preview && !review_page->isComplete();
            }
            // Leave and reselect the same model: the old generation must stay
            // invalid even when the WalletModel pointer becomes equal again.
            tab.setWalletModel(nullptr);
            wizard_closed = !wizard->isVisible();
            panel->setAsyncRpcExecutorForTesting({});
            tab.setWalletModel(mini_gui.walletModel.get());
            if (late_preview) {
                const QString old_preview_text = preview_status->text();
                const QString current_wallet_status = provider_status->text();
                // The modal stack and page still exist here. QPointer lifetime
                // checks alone cannot protect this old-wallet continuation.
                late_preview(preview_reply, {});
                stale_preview_ignored = preview_status->text() == old_preview_text &&
                    !review_page->isComplete() && provider_status->text() == current_wallet_status;
            }
            wizard->reject();
        });
        guided_setup->click();
        QVERIFY(wizard_closed);
        QVERIFY(wizard_guard.isNull());
        QVERIFY(!unexpected_rpc);
        QCOMPARE(preview_requests, wallet_change_stage == QLatin1String("preview") ? 1 : 0);
        if (wallet_change_stage == QLatin1String("preview")) {
            QVERIFY(preview_was_pending);
            QVERIFY(stale_preview_ignored);
        }
        QVERIFY(guided_setup->isEnabled());
        QCOMPARE(mutation_rpc_calls, 0);
        QCOMPARE(operating_policy_attempts, 0);
        QCOMPARE(safety_attempts, 0);
        QCOMPARE(operating_unlocks, 0);
        QCOMPARE(reviewed_starts, 0);
        QCOMPARE(pool_approvals, 0);
        QVERIFY(setup_write_order.isEmpty());
        QVERIFY(safety_payloads.isEmpty());
        QVERIFY(enabled_requests.isEmpty());
        QVERIFY(advertised_policy.isNull());
        QVERIFY(safety_policy.isNull());
        QVERIFY(liquidity_policy.isNull());
        return;
    }

    // Model the unconfigured status that previously replaced the UI's 3/1
    // carrier preset with zeroes before the wizard was opened.
    UniValue unconfigured_liquidity_policy{UniValue::VOBJ};
    unconfigured_liquidity_policy.pushKV("automatic_replenishment", true);
    unconfigured_liquidity_policy.pushKV("paid_maintenance_approved", false);
    unconfigured_liquidity_policy.pushKV("target_admission_dgb", 3);
    unconfigured_liquidity_policy.pushKV("target_operational_dgb", 1);
    unconfigured_liquidity_policy.pushKV("target_admission_carriers", 0);
    unconfigured_liquidity_policy.pushKV("target_operational_carriers", 0);
    unconfigured_liquidity_policy.pushKV(
        "maximum_maintenance_fee_per_transaction_satoshis", 20000000);
    unconfigured_liquidity_policy.pushKV(
        "maximum_maintenance_fee_per_hour_satoshis", 200000000);
    unconfigured_liquidity_policy.pushKV(
        "maximum_maintenance_fee_per_day_satoshis", 1000000000);
    UniValue unconfigured_liquidity = PaymasterLiquidityStatus("ready", false, true, 0);
    unconfigured_liquidity.pushKV("policy_configured", false);
    unconfigured_liquidity.pushKV(
        "targets_satisfy_provider_policy", true);
    unconfigured_liquidity.pushKV("policy",
                                  unconfigured_liquidity_policy);
    tab.setPaymasterLiquidityStatusForTesting(unconfigured_liquidity);
    QSpinBox* configured_admission_carriers = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterAdmissionCarrierSlots"));
    QSpinBox* configured_operational_carriers = tab.findChild<QSpinBox*>(
        QStringLiteral("paymasterOperationalCarrierSlots"));
    QVERIFY(configured_admission_carriers != nullptr);
    QVERIFY(configured_operational_carriers != nullptr);
    QCOMPARE(configured_admission_carriers->value(), 0);
    QCOMPARE(configured_operational_carriers->value(), 0);

    bool review_cancelled_without_writes{false};
    bool seven_numbered_pages{false};
    bool current_backup_guidance{false};
    bool no_unused_legacy_budget{false};
    QTimer::singleShot(0, [&] {
        auto* wizard = qobject_cast<QWizard*>(QApplication::activeModalWidget());
        if (!wizard || wizard->objectName() != QLatin1String("PaymasterSetupWizard")) {
            return;
        }
        QCheckBox* wallet_confirmation = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupWalletConfirmation"));
        if (!wallet_confirmation) {
            wizard->reject();
            return;
        }
        seven_numbered_pages = wizard->pageIds().size() == 7;
        int step{0};
        for (const int id : wizard->pageIds())
            seven_numbered_pages &= wizard->page(id)->title().startsWith(
                QStringLiteral("Step %1 of 7").arg(++step));
        wallet_confirmation->setChecked(true);
        int page_guard{0};
        while (wizard->currentPage() &&
               wizard->currentPage()->objectName() !=
                   QLatin1String("paymasterSetupReviewPage") &&
               page_guard++ < 10) {
            wizard->next();
        }
        review_cancelled_without_writes = wizard->currentPage() &&
            wizard->currentPage()->objectName() ==
                QLatin1String("paymasterSetupReviewPage");
        if (auto* review = wizard->findChild<QLabel*>("paymasterSetupReview")) {
            no_unused_legacy_budget = !review->text().contains(QStringLiteral("Inactive legacy sponsorship")) &&
                !review->text().contains(QStringLiteral("Restricted sponsored"));
        }
        if (auto* help = wizard->findChild<QLabel*>("paymasterSetupBackupHelp")) {
            current_backup_guidance = help->text().contains(QStringLiteral("paymaster-checkpoints")) &&
                help->text().contains(QStringLiteral("only one host")) &&
                help->text().contains(QStringLiteral("reserve preparation has completed"));
        }
        wizard->reject();
    });
    guided_setup->click();
    QVERIFY2(review_cancelled_without_writes, qPrintable(provider_status->text()));
    QVERIFY(seven_numbered_pages);
    QVERIFY(current_backup_guidance);
    QVERIFY(no_unused_legacy_budget);
    QCOMPARE(operating_policy_attempts, 0);
    QCOMPARE(safety_attempts, 0);
    QVERIFY(liquidity_policy.isNull());

    bool wizard_opened{false};
    bool user_paid_defaults_ready{false};
    bool recommended_default{false};
    bool identity_name_validation_ready{false};
    bool sponsored_policy_defaults_remove_carrier_targets{false};
    bool profile_keeps_network_fee{false};
    bool approval_invalidated_by_custom_limit{false};
    bool maintenance_start_copy_consistent{false};
    bool safety_page_visited{false};
    bool compact_pages_scroll{false};
    bool first_failure_visible{false};
    bool durable_phase_is_close_only{false};
    bool retry_feedback_visible{false};
    bool retry_completed{false};
    bool funding_confirmation_seen{false};
    QString completion_text;
    bool funding_details_current{false}, funding_refresh_read_only{false}, funding_refresh_failure_cleared{false};
    bool funding_ready_updated{false}, autostart_editable{false};
    QTimer::singleShot(0, [&] {
        auto* wizard = qobject_cast<QWizard*>(QApplication::activeModalWidget());
        if (!wizard || wizard->objectName() != QLatin1String("PaymasterSetupWizard")) {
            return;
        }
        wizard_opened = true;
        auto* selected_autostart = wizard->findChild<QCheckBox*>("paymasterSetupAutostart");
        QVERIFY(selected_autostart);
        autostart_editable = selected_autostart->isEnabled();
        selected_autostart->setChecked(true);

        QCheckBox* wallet_confirmation = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupWalletConfirmation"));
        QCheckBox* user_paid = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupUserPaid"));
        QCheckBox* sponsored = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupSponsored"));
        QComboBox* sponsorship_scope = wizard->findChild<QComboBox*>(
            QStringLiteral("paymasterSetupSponsorshipScope"));
        QLineEdit* display_name = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupDisplayName"));
        QDoubleSpinBox* service_fee = wizard->findChild<QDoubleSpinBox*>(
            QStringLiteral("paymasterSetupServiceFeePercent"));
        QSpinBox* minimum_payment = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupMinimumPayment"));
        QSpinBox* network_fee = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupNetworkFee"));
        QComboBox* safety_profile = wizard->findChild<QComboBox*>(
            QStringLiteral("paymasterSetupSafetyProfile"));
        QLineEdit* custom_per_transaction = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomPerTransaction"));
        QLineEdit* custom_reserved = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomReserved"));
        QLineEdit* custom_per_hour = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomPerHour"));
        QLineEdit* custom_per_day = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomPerDay"));
        QSpinBox* custom_completed_per_hour = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupCustomCompletedPerHour"));
        QSpinBox* custom_completed_per_day = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupCustomCompletedPerDay"));
        QSpinBox* custom_quotes_total = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupCustomMaxActiveQuotesTotal"));
        QSpinBox* custom_quotes_per_netgroup = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupCustomMaxActiveQuotesPerNetgroup"));
        QSpinBox* custom_quotes_per_recipient = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupCustomMaxActiveQuotesPerRecipient"));
        QSpinBox* custom_requests_per_netgroup = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupCustomMaxQuoteRequestsPerNetgroupMinute"));
        QLineEdit* custom_maintenance_per_transaction = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomMaintenancePerTransaction"));
        QLineEdit* custom_maintenance_per_hour = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomMaintenancePerHour"));
        QLineEdit* custom_maintenance_per_day = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomMaintenancePerDay"));
        QSpinBox* admission_dgb = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupAdmissionDgbSlots"));
        QSpinBox* operational_dgb = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupOperationalDgbSlots"));
        QSpinBox* admission_carriers = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupAdmissionCarrierSlots"));
        QSpinBox* operational_carriers = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupOperationalCarrierSlots"));
        QPushButton* restore_funding_defaults = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestoreFundingDefaults"));
        QPushButton* restore_policy_defaults = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestorePolicyDefaults"));
        QCheckBox* maintenance_confirmation = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupMaintenanceApproval"));
        QPushButton* retry = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRetry"));
        QLabel* result = wizard->findChild<QLabel*>(
            QStringLiteral("paymasterSetupProgressResult"));
        auto* progress_page = wizard->findChild<QWizardPage*>(
            QStringLiteral("paymasterSetupProgressPage"));
        auto* safety_scroll = wizard->findChild<QScrollArea*>(
            QStringLiteral("paymasterSetupSafetyScroll"));
        auto* liquidity_scroll = wizard->findChild<QScrollArea*>(
            QStringLiteral("paymasterSetupLiquidityScroll"));
        auto* review_scroll = wizard->findChild<QScrollArea*>(
            QStringLiteral("paymasterSetupReviewScroll"));
        auto* progress_scroll = wizard->findChild<QScrollArea*>(
            QStringLiteral("paymasterSetupProgressScroll"));
        if (!wallet_confirmation || !user_paid || !sponsored ||
            !sponsorship_scope || !display_name || !service_fee ||
            !minimum_payment || !network_fee ||
            !safety_profile || !custom_per_transaction ||
            !custom_reserved || !custom_per_hour ||
            !custom_per_day || !custom_completed_per_hour ||
            !custom_completed_per_day || !custom_quotes_total ||
            !custom_quotes_per_netgroup || !custom_quotes_per_recipient ||
            !custom_requests_per_netgroup ||
            !custom_maintenance_per_transaction ||
            !custom_maintenance_per_hour || !custom_maintenance_per_day ||
            !admission_dgb || !operational_dgb ||
            !admission_carriers || !operational_carriers ||
            !restore_funding_defaults || !restore_policy_defaults ||
            !maintenance_confirmation || !retry || !result || !progress_page ||
            !safety_scroll || !liquidity_scroll || !review_scroll ||
            !progress_scroll) {
            wizard->reject();
            return;
        }
        wizard->resize(560, 440);
        compact_pages_scroll = safety_scroll->widgetResizable() &&
            liquidity_scroll->widgetResizable() &&
            review_scroll->widgetResizable() &&
            progress_scroll->widgetResizable() &&
            safety_scroll->horizontalScrollBarPolicy() ==
                Qt::ScrollBarAlwaysOff &&
            liquidity_scroll->horizontalScrollBarPolicy() ==
                Qt::ScrollBarAlwaysOff &&
            review_scroll->horizontalScrollBarPolicy() ==
                Qt::ScrollBarAlwaysOff &&
            progress_scroll->horizontalScrollBarPolicy() ==
                Qt::ScrollBarAlwaysOff;

        user_paid_defaults_ready = user_paid->isChecked() &&
            !sponsored->isChecked() && admission_dgb->value() >= 3 &&
            operational_dgb->value() >= 1 && admission_carriers->value() >= 3 &&
            operational_carriers->value() >= 1;
        recommended_default = safety_profile->currentData().toString() ==
            QLatin1String("recommended");

        const QString valid_display_name(32, QLatin1Char('A'));
        display_name->setText(valid_display_name);
        const bool valid_name_accepted = display_name->hasAcceptableInput() &&
            display_name->maxLength() == 32;
        display_name->setText(QStringLiteral("invalid/name"));
        const bool slash_rejected = !display_name->hasAcceptableInput();
        display_name->setText(QStringLiteral("invalid@name"));
        const bool at_rejected = !display_name->hasAcceptableInput();
        display_name->setText(QString::fromUtf8("N\xC3\xA4me"));
        const bool unicode_rejected = !display_name->hasAcceptableInput();
        display_name->clear();
        identity_name_validation_ready = valid_name_accepted &&
            slash_rejected && at_rejected && unicode_rejected;

        user_paid->setChecked(false);
        sponsored->setChecked(true);
        QCOMPARE(sponsorship_scope->count(), 1);
        QCOMPARE(sponsorship_scope->findData(QStringLiteral("restricted")), -1);
        restore_policy_defaults->click();
        sponsored_policy_defaults_remove_carrier_targets =
            !user_paid->isChecked() &&
            sponsored->isChecked() && !service_fee->isEnabled() &&
            service_fee->value() == 0.0 && minimum_payment->minimum() == 100 &&
            admission_carriers->value() == 0 &&
            operational_carriers->value() == 0 && !admission_carriers->isEnabled() && !operational_carriers->isEnabled();
        restore_funding_defaults->click();
        restore_policy_defaults->click();

        wallet_confirmation->setChecked(true);
        user_paid->setChecked(true);
        sponsored->setChecked(false);
        // Safety profiles constrain aggregate/request exposure, not the
        // operator's independently chosen ceiling for one valid transfer.
        network_fee->setValue(30000000);
        const bool fee_before_profile_change =
            network_fee->value() == 30000000;
        safety_profile->setCurrentIndex(
            safety_profile->findData(QStringLiteral("custom")));
        profile_keeps_network_fee = fee_before_profile_change &&
            network_fee->value() == 30000000;
        custom_per_transaction->setText(QStringLiteral("0.30000000"));
        custom_reserved->setText(QStringLiteral("0.40000000"));
        custom_per_hour->setText(QStringLiteral("90071992.54740993"));
        custom_per_day->setText(QStringLiteral("21000000000.00000000"));
        custom_completed_per_hour->setValue(7);
        custom_completed_per_day->setValue(30);
        custom_quotes_total->setValue(20);
        custom_quotes_per_netgroup->setValue(5);
        custom_quotes_per_recipient->setValue(3);
        custom_requests_per_netgroup->setValue(12);
        custom_maintenance_per_transaction->setText(QStringLiteral("0.15000000"));
        custom_maintenance_per_hour->setText(QStringLiteral("0.50000000"));
        custom_maintenance_per_day->setText(QStringLiteral("2.00000000"));

        int page_guard{0};
        while (wizard->currentPage() &&
               wizard->currentPage()->objectName() !=
                   QLatin1String("paymasterSetupReviewPage") &&
               page_guard++ < 10) {
            if (wizard->currentPage()->objectName() ==
                QLatin1String("paymasterSetupSafetyPage")) {
                safety_page_visited = true;
            }
            wizard->next();
        }
        if (!wizard->currentPage() ||
            wizard->currentPage()->objectName() !=
                QLatin1String("paymasterSetupReviewPage")) {
            wizard->reject();
            return;
        }
        maintenance_start_copy_consistent =
            maintenance_confirmation->text().contains(
                QStringLiteral("approval alone does not start"),
                Qt::CaseInsensitive) &&
            !maintenance_confirmation->text().contains(
                QStringLiteral("until I start it separately"),
                Qt::CaseInsensitive);
        maintenance_confirmation->setChecked(true);
        custom_maintenance_per_day->setText(QStringLiteral("2.10000000"));
        approval_invalidated_by_custom_limit =
            !maintenance_confirmation->isChecked();
        custom_maintenance_per_day->setText(QStringLiteral("2.00000000"));
        maintenance_confirmation->setChecked(true);

        auto* start_when_ready = wizard->findChild<QCheckBox*>("paymasterSetupStartWhenReady");
        QVERIFY(start_when_ready);
        start_when_ready->setChecked(encrypted_start);
        wizard->next();

        first_failure_visible =
            wizard->currentPage() == progress_page && retry->isVisible() &&
            result->text().contains(QStringLiteral("injected safety retry"));
        durable_phase_is_close_only =
            wizard->buttonText(QWizard::CancelButton) == QStringLiteral("Close");
        retry->click();
        retry_feedback_visible = !retry->isEnabled() &&
            result->text().contains(QStringLiteral("Retrying"));
        QTimer::singleShot(0, [&funding_confirmation_seen] {
            if (auto* message = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                funding_confirmation_seen = true;
                message->reject();
            }
        });
        QCoreApplication::processEvents();
        completion_text = result->text();
        retry_completed = progress_page->isComplete() && !retry->isVisible();
        auto* funding = wizard->findChild<QLabel*>("paymasterSetupFundingStatus");
        auto* refresh = wizard->findChild<QPushButton*>("paymasterSetupRefreshStatus");
        QVERIFY(funding);
        QVERIFY(refresh);
        if (deferred_funding) {
            funding_details_current = funding->text().contains("Required capital: 6.00 DD") &&
                funding->text().contains("missing capital: 5.00 DD") &&
                funding->text().contains("Incoming funds may cover") &&
                funding->text().contains("0.05000000 DGB");
            const int prior_mutations = mutation_rpc_calls;
            setup_preparation.pushKV("confirmed_available_cents", 600);
            setup_preparation.pushKV("capital_shortfall_cents", 0);
            auto* status_timer = wizard->findChild<QTimer*>("paymasterSetupStatusTimer");
            QVERIFY(status_timer && status_timer->isActive());
            QCOMPARE(status_timer->interval(), 5000);
            QVERIFY(QMetaObject::invokeMethod(status_timer, "timeout", Qt::DirectConnection));
            funding_details_current &= funding->text().contains("missing capital: 0.00 DD") &&
                funding->text().contains("Reserve capital is covered");
            setup_preparation.pushKV("confirmed_available_cents", "unknown");
            refresh->click();
            funding_details_current &= funding->text().contains("funding amounts are unavailable") &&
                !funding->text().contains("missing capital: 0.00 DD");
            setup_preparation.pushKV("confirmed_available_cents", 600);
            setup_preparation.pushKV("state", "pending_confirmation");
            setup_preparation.pushKV("error", "PAYMASTER_POOL_WAITING_CONFIRMATION");
            setup_preparation.pushKV("confirmations", 0);
            setup_preparation.pushKV("required_confirmations", 1);
            refresh->click();
            funding_details_current &= funding->text().contains("saved transaction is waiting") &&
                !funding->text().contains("Required capital:");
            fail_safety_snapshot = true;
            refresh->click();
            funding_refresh_failure_cleared = funding->text().contains("could not be refreshed") &&
                !funding->text().contains("capital is covered");
            fail_safety_snapshot = false;
            missing_funding = false;
            rpc_ready = true;
            refresh->click();
            funding_ready_updated = !funding->text().contains("missing capital") &&
                (funding->text().contains("Reserves are ready") || funding->text().contains("locally ready"));
            funding_refresh_read_only = mutation_rpc_calls == prior_mutations;
            missing_funding = true;
            rpc_ready = false;
        }
        wizard->reject();
    });
    QTimer operating_answer;
    connect(&operating_answer, &QTimer::timeout, &tab, [&] {
        if (auto* dialog = tab.findChild<QDialog*>("paymasterOperatingUnlockDialog"); dialog && dialog->isVisible()) {
            auto* mode = dialog->findChild<QComboBox*>("paymasterOperatingUnlockMode");
            operating_default_seen = mode && mode->currentIndex() == 0;
            dialog->accept();
        } else if (auto* password = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            password->setTextValue(QStringLiteral("test passphrase"));
            password->accept();
        }
    });
    operating_answer.start(10);
    guided_setup->click();
    operating_answer.stop();

    QCOMPARE(operating_default_seen, encrypted_start);
    QCOMPARE(operating_unlocks, encrypted_start ? 1 : 0);
    QCOMPARE(reviewed_starts, encrypted_start ? 1 : 0);
    QVERIFY(wizard_opened);
    QVERIFY(user_paid_defaults_ready);
    QVERIFY(recommended_default);
    QVERIFY(identity_name_validation_ready);
    QVERIFY(sponsored_policy_defaults_remove_carrier_targets);
    QVERIFY(profile_keeps_network_fee);
    QVERIFY(approval_invalidated_by_custom_limit);
    QVERIFY(maintenance_start_copy_consistent);
    QVERIFY(safety_page_visited);
    QVERIFY(compact_pages_scroll);
    QVERIFY(first_failure_visible);
    QVERIFY(durable_phase_is_close_only);
    QVERIFY(retry_feedback_visible);
    QVERIFY2(retry_completed, qPrintable(completion_text));
    QVERIFY(!funding_confirmation_seen);
    QVERIFY(completion_text.contains(QStringLiteral("Configuration saved")));
    QVERIFY(completion_text.contains(QStringLiteral("saved autostart")));
    QVERIFY(autostart_editable);
    QVERIFY(rpc_autostart);
    if (deferred_funding) {
        QVERIFY(funding_details_current);
        QVERIFY(funding_refresh_read_only);
        QVERIFY(funding_refresh_failure_cleared);
        QVERIFY(funding_ready_updated);
    }
    QCOMPARE(operating_policy_attempts, 1);
    QCOMPARE(safety_attempts, wallet_change_stage == QLatin1String("lost-safety") ? 1 : 2);
    QCOMPARE(enabled_requests, QList<bool>{true});
    QCOMPARE(pool_approvals, deferred_funding ? 1 : 0);
    if (deferred_funding) QVERIFY(funding_approved_while_disabled);
    missing_funding = false;

    // A complete status may enable provider and funding actions. Any later
    // malformed provider snapshot must revoke all of them immediately and a
    // click on the now-disabled controls must not reach a mutation RPC.
    rpc_ready = true;
    tab.setWalletModel(mini_gui.walletModel.get());
    const QStringList fail_closed_actions{
        QStringLiteral("paymasterPreviewPoolPreparation"),
        QStringLiteral("paymasterPreviewPoolRetirement"),
    };
    for (const QString& object_name : fail_closed_actions) {
        QPushButton* action = tab.findChild<QPushButton*>(object_name);
        QVERIFY2(action != nullptr, qPrintable(object_name));
        QVERIFY2(action->isEnabled(),
                 qPrintable(QStringLiteral("Expected a valid snapshot to enable %1")
                                .arg(object_name)));
    }
    malformed_provider_snapshot = true;
    tab.setWalletModel(mini_gui.walletModel.get());
    const int mutation_calls_before_disabled_clicks = mutation_rpc_calls;
    for (const QString& object_name : fail_closed_actions) {
        QPushButton* action = tab.findChild<QPushButton*>(object_name);
        QVERIFY2(action != nullptr, qPrintable(object_name));
        QVERIFY2(!action->isEnabled(),
                 qPrintable(QStringLiteral("Malformed status left %1 enabled")
                                .arg(object_name)));
        action->click();
    }
    QCOMPARE(mutation_rpc_calls, mutation_calls_before_disabled_clicks);
    malformed_provider_snapshot = false;
    rpc_ready = false;
    tab.setWalletModel(mini_gui.walletModel.get());

    const qint64 advertised_fee = advertised_policy.find_value(
        "maximum_network_fee_dgb_satoshis").getInt<qint64>();
    const UniValue& user_paid_safety = safety_policy.find_value("user_paid");
    const qint64 safety_fee = user_paid_safety.find_value(
        "maximum_network_fee_per_transaction_satoshis").getInt<qint64>();
    QCOMPARE(advertised_fee, 30000000);
    QCOMPARE(safety_fee, advertised_fee);
    QCOMPARE(user_paid_safety.find_value(
        "maximum_reserved_network_fee_satoshis").getInt<qint64>(), 40000000);
    QCOMPARE(user_paid_safety.find_value(
        "maximum_network_fee_per_hour_satoshis").getInt<qint64>(),
        9007199254740993LL);
    QCOMPARE(user_paid_safety.find_value(
        "maximum_network_fee_per_day_satoshis").getInt<qint64>(),
        2100000000000000000LL);
    QCOMPARE(user_paid_safety.find_value("maximum_completed_per_hour").getInt<int>(), 7);
    QCOMPARE(user_paid_safety.find_value("maximum_completed_per_day").getInt<int>(), 30);
    QCOMPARE(safety_policy.find_value(
        "maximum_active_quotes_total").getInt<int>(), 20);
    QCOMPARE(safety_policy.find_value(
        "maximum_active_quotes_per_netgroup").getInt<int>(), 5);
    QCOMPARE(safety_policy.find_value(
        "maximum_active_quotes_per_recipient").getInt<int>(), 3);
    QCOMPARE(safety_policy.find_value(
        "maximum_quote_requests_per_netgroup_per_minute").getInt<int>(), 12);
    QCOMPARE(liquidity_policy.find_value("target_admission_dgb").getInt<int>(), 3);
    QCOMPARE(liquidity_policy.find_value("target_operational_dgb").getInt<int>(), 1);
    QCOMPARE(liquidity_policy.find_value("target_admission_carriers").getInt<int>(), 3);
    QCOMPARE(liquidity_policy.find_value("target_operational_carriers").getInt<int>(), 1);
    QVERIFY(liquidity_policy.find_value("automatic_replenishment").get_bool());
    QVERIFY(liquidity_policy.find_value("paid_maintenance_approved").get_bool());
    QCOMPARE(liquidity_policy.find_value(
        "maximum_maintenance_fee_per_transaction_satoshis").getInt<qint64>(), 15000000);
    QCOMPARE(liquidity_policy.find_value(
        "maximum_maintenance_fee_per_hour_satoshis").getInt<qint64>(), 50000000);
    QCOMPARE(liquidity_policy.find_value(
        "maximum_maintenance_fee_per_day_satoshis").getInt<qint64>(), 200000000);

    UniValue disabled_existing{UniValue::VOBJ};
    disabled_existing.pushKV("wallet_eligible", true);
    disabled_existing.pushKV("settings_present", true);
    disabled_existing.pushKV("enabled", false);
    disabled_existing.pushKV("running", false);
    disabled_existing.pushKV("ready", false);
    disabled_existing.pushKV("wallet_locked", false);
    disabled_existing.pushKV("has_identity", true);
    disabled_existing.pushKV("has_policy", true);
    disabled_existing.pushKV("has_safety_policy", true);
    disabled_existing.pushKV("operation_mode", "automatic");
    disabled_existing.pushKV("autostart", false);
    disabled_existing.pushKV("readiness_errors", UniValue{UniValue::VARR});
    tab.setPaymasterReadinessStatusForTesting(disabled_existing);

    bool reopened_existing_custom_values{false};
    bool restore_default_actions_available{false};
    bool safety_restore_keeps_refill_limits{false};
    QTimer::singleShot(0, [&] {
        auto* wizard = qobject_cast<QWizard*>(QApplication::activeModalWidget());
        if (!wizard || wizard->objectName() != QLatin1String("PaymasterSetupWizard")) {
            return;
        }
        auto* profile = wizard->findChild<QComboBox*>(
            QStringLiteral("paymasterSetupSafetyProfile"));
        auto* reopened_network_fee = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupNetworkFee"));
        auto* reopened_reserved = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomReserved"));
        auto* reopened_per_hour = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomPerHour"));
        auto* reopened_per_day = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomPerDay"));
        auto* reopened_quotes_total = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupCustomMaxActiveQuotesTotal"));
        auto* reopened_maintenance_day = wizard->findChild<QLineEdit*>(
            QStringLiteral("paymasterSetupCustomMaintenancePerDay"));
        auto* reopened_automatic = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupAutomaticReplenishment"));
        auto* reopened_operation_mode = wizard->findChild<QComboBox*>(
            QStringLiteral("paymasterSetupOperationMode"));
        auto* reopened_autostart = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupAutostart"));
        auto* reopened_provider_enabled = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupProviderEnabled"));
        auto* restore_identity = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestoreIdentityDefaults"));
        auto* restore_funding = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestoreFundingDefaults"));
        auto* restore_policy = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestorePolicyDefaults"));
        auto* restore_safety = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestoreSafetyDefaults"));
        auto* restore_liquidity = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestoreLiquidityDefaults"));
        if (!profile || !reopened_network_fee || !reopened_reserved ||
            !reopened_per_hour || !reopened_per_day || !reopened_quotes_total ||
            !reopened_maintenance_day || !reopened_automatic ||
            !reopened_operation_mode || !reopened_autostart ||
            !reopened_provider_enabled ||
            !restore_identity || !restore_funding || !restore_policy ||
            !restore_safety || !restore_liquidity) {
            wizard->reject();
            return;
        }
        reopened_existing_custom_values =
            profile->currentData().toString() == QLatin1String("custom") &&
            reopened_network_fee->value() == 30000000 &&
            reopened_reserved->text() == QLatin1String("0.40000000") &&
            reopened_per_hour->text() ==
                QLatin1String("90071992.54740993") &&
            reopened_per_day->text() ==
                QLatin1String("21000000000.00000000") &&
            reopened_quotes_total->value() == 20 &&
            reopened_maintenance_day->text() == QLatin1String("2.00000000") &&
            reopened_automatic->isChecked() &&
            reopened_operation_mode->currentData().toString() ==
                QLatin1String("automatic") &&
            !reopened_autostart->isChecked() &&
            !reopened_provider_enabled->isChecked();

        restore_identity->click();
        restore_funding->click();
        restore_policy->click();
        restore_safety->click();
        safety_restore_keeps_refill_limits = reopened_maintenance_day->text() == QLatin1String("2.00000000");
        restore_liquidity->click();
        restore_default_actions_available =
            profile->currentData().toString() == QLatin1String("recommended") &&
            reopened_network_fee->value() == 20000000 &&
            reopened_quotes_total->value() == 16 &&
            reopened_provider_enabled->isChecked();
        wizard->reject();
    });
    guided_setup->click();
    QVERIFY(reopened_existing_custom_values);
    QVERIFY(safety_restore_keeps_refill_limits);
    QVERIFY(restore_default_actions_available);

    setup_write_order.clear();
    rpc_settings_present = true;
    rpc_enabled = true;
    UniValue enabled_existing{UniValue::VOBJ};
    enabled_existing.pushKV("wallet_eligible", true);
    enabled_existing.pushKV("settings_present", true);
    enabled_existing.pushKV("enabled", true);
    enabled_existing.pushKV("running", false);
    enabled_existing.pushKV("ready", false);
    enabled_existing.pushKV("wallet_locked", false);
    enabled_existing.pushKV("has_identity", true);
    enabled_existing.pushKV("has_policy", true);
    enabled_existing.pushKV("has_safety_policy", true);
    enabled_existing.pushKV("operation_mode", "automatic");
    enabled_existing.pushKV("autostart", true);
    enabled_existing.pushKV("readiness_errors", UniValue{UniValue::VARR});
    tab.setPaymasterReadinessStatusForTesting(enabled_existing);

    bool reconfiguration_completed{false};
    bool sponsored_carrier_targets_cleared{false};
    bool disabled_target_retained{false};
    QTimer::singleShot(0, [&] {
        auto* wizard = qobject_cast<QWizard*>(
            QApplication::activeModalWidget());
        if (!wizard || wizard->objectName() !=
                QLatin1String("PaymasterSetupWizard")) {
            return;
        }
        auto* wallet_confirmation = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupWalletConfirmation"));
        auto* user_paid = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupUserPaid"));
        auto* sponsored = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupSponsored"));
        auto* scope = wizard->findChild<QComboBox*>(
            QStringLiteral("paymasterSetupSponsorshipScope"));
        auto* fee = wizard->findChild<QDoubleSpinBox*>(
            QStringLiteral("paymasterSetupServiceFeePercent"));
        auto* minimum = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupMinimumPayment"));
        auto* network_fee = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupNetworkFee"));
        auto* admission_carriers = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupAdmissionCarrierSlots"));
        auto* operational_carriers = wizard->findChild<QSpinBox*>(
            QStringLiteral("paymasterSetupOperationalCarrierSlots"));
        auto* provider_enabled = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupProviderEnabled"));
        auto* autostart = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupAutostart"));
        auto* restore_policy = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestorePolicyDefaults"));
        auto* restore_safety = wizard->findChild<QPushButton*>(
            QStringLiteral("paymasterSetupRestoreSafetyDefaults"));
        auto* approval = wizard->findChild<QCheckBox*>(
            QStringLiteral("paymasterSetupMaintenanceApproval"));
        auto* progress_page = wizard->findChild<QWizardPage*>(
            QStringLiteral("paymasterSetupProgressPage"));
        if (!wallet_confirmation || !user_paid || !sponsored || !scope ||
            !fee || !minimum || !network_fee || !admission_carriers ||
            !operational_carriers || !provider_enabled || !autostart ||
            !restore_policy || !restore_safety || !approval ||
            !progress_page) {
            wizard->reject();
            return;
        }

        wallet_confirmation->setChecked(true);
        user_paid->setChecked(false);
        sponsored->setChecked(true);
        scope->setCurrentIndex(scope->findData(QStringLiteral("public")));
        restore_policy->click();
        network_fee->setValue(10000000);
        restore_safety->click();
        provider_enabled->setChecked(false);
        autostart->setChecked(true);
        sponsored_carrier_targets_cleared = admission_carriers->value() == 0 &&
            operational_carriers->value() == 0;
        disabled_target_retained = !provider_enabled->isChecked();

        int page_guard{0};
        while (wizard->currentPage() &&
               wizard->currentPage()->objectName() !=
                   QLatin1String("paymasterSetupReviewPage") &&
               page_guard++ < 10) {
            wizard->next();
        }
        if (!wizard->currentPage() ||
            wizard->currentPage()->objectName() !=
                QLatin1String("paymasterSetupReviewPage")) {
            wizard->reject();
            return;
        }
        approval->setChecked(true);
        wizard->next();
        QCoreApplication::processEvents();
        reconfiguration_completed = progress_page->isComplete();
        wizard->reject();
    });
    guided_setup->click();

    QVERIFY(reconfiguration_completed);
    QVERIFY(sponsored_carrier_targets_cleared);
    QVERIFY(disabled_target_retained);
    QCOMPARE(operating_policy_attempts, 2);
    QCOMPARE(safety_attempts, wallet_change_stage == QLatin1String("lost-safety") ? 3 : 4);
    QCOMPARE(enabled_requests, QList<bool>({true, false}));
    QCOMPARE(setup_write_order, QStringList({
                                    QStringLiteral("stoppaymaster"),
                                    QStringLiteral("setpaymastersafetypolicy"),
                                    QStringLiteral("setpaymasterpolicy"),
                                    QStringLiteral("setpaymastersafetypolicy"),
                                    // Targets with refill paused, then the
                                    // approved refill after finite funding.
                                    QStringLiteral("setpaymasterliquiditypolicy"),
                                    QStringLiteral("setpaymasterliquiditypolicy"),
                                    QStringLiteral("setpaymasterruntimesettings"),
                                    QStringLiteral("setpaymasterenabled"),
                                }));
    QCOMPARE(advertised_policy.find_value("sponsorship_scope").get_str(),
             std::string{"public"});
    QCOMPARE(advertised_policy.find_value("fee_rate_bps").getInt<int>(), 0);
    QCOMPARE(advertised_policy.find_value(
                 "maximum_user_paid_service_fee_cents").getInt<int64_t>(),
             int64_t{0});
    QCOMPARE(advertised_policy.find_value(
        "maximum_network_fee_dgb_satoshis").getInt<qint64>(), 10000000);
    const UniValue& final_models =
        advertised_policy.find_value("funding_models");
    QCOMPARE(final_models.size(), 1U);
    QCOMPARE(final_models[0].get_str(), std::string{"sponsored"});
    const UniValue& bridge = safety_payloads.at(wallet_change_stage == QLatin1String("lost-safety") ? 1 : 2);
    QCOMPARE(bridge.find_value("user_paid").find_value(
        "maximum_network_fee_per_transaction_satoshis").getInt<qint64>(),
        10000000);
    QCOMPARE(bridge.find_value("public_sponsored").find_value(
        "maximum_network_fee_per_transaction_satoshis").getInt<qint64>(),
        10000000);
    // Core also validates inactive classes against the new advertised ceiling.
    // The review shows the reduced per-transfer ceiling; aggregate limits stay saved.
    QCOMPARE(safety_policy.find_value("user_paid").find_value(
        "maximum_network_fee_per_transaction_satoshis").getInt<qint64>(),
        10000000);
    QCOMPARE(safety_policy.find_value("public_sponsored").find_value(
        "maximum_network_fee_per_transaction_satoshis").getInt<qint64>(),
        10000000);

    // An out-of-range QSpinBox value remains the exact policy in both preview
    // and execution. It must never be silently replaced by the display limit.
    advertised_policy.pushKV("maximum_network_fee_dgb_satoshis", int64_t{3000000000});
    rpc_autostart = true;
    auto* refresh_setup = tab.findChild<QPushButton*>("paymasterOverviewRefresh");
    QVERIFY(refresh_setup);
    refresh_setup->click();
    bool retained_large_policy{false};
    bool restored_autostart_matches{false};
    QTimer::singleShot(0, [&] {
        auto* wizard = qobject_cast<QWizard*>(QApplication::activeModalWidget());
        if (!wizard) return;
        auto* wallet_confirmation = wizard->findChild<QCheckBox*>("paymasterSetupWalletConfirmation");
        auto* approval = wizard->findChild<QCheckBox*>("paymasterSetupMaintenanceApproval");
        auto* restore_liquidity = wizard->findChild<QPushButton*>("paymasterSetupRestoreLiquidityDefaults");
        auto* autostart = wizard->findChild<QCheckBox*>("paymasterSetupAutostart");
        auto* enabled = wizard->findChild<QCheckBox*>("paymasterSetupProviderEnabled");
        auto* progress = wizard->findChild<QWizardPage*>("paymasterSetupProgressPage");
        if (!wallet_confirmation || !approval || !restore_liquidity || !autostart || !enabled || !progress) { wizard->reject(); return; }
        wallet_confirmation->setChecked(true);
        restore_liquidity->click();
        restored_autostart_matches = autostart->isChecked() == rpc_autostart;
        autostart->setChecked(false);
        enabled->setChecked(false);
        for (int i = 0; i < 10 && wizard->currentPage()->objectName() != QLatin1String("paymasterSetupReviewPage"); ++i) wizard->next();
        if (last_preview_policy.find_value("maximum_network_fee_dgb_satoshis").getInt<int64_t>() == 3000000000) {
            approval->setChecked(true);
            wizard->next();
            QCoreApplication::processEvents();
            retained_large_policy = progress->isComplete() && advertised_policy.find_value("maximum_network_fee_dgb_satoshis").getInt<int64_t>() == 3000000000;
        }
        wizard->reject();
    });
    guided_setup->click();
    QVERIFY(restored_autostart_matches);
    QVERIFY(retained_large_policy);
    QVERIFY(!rpc_autostart);

    UniValue disabled_with_autostart{UniValue::VOBJ};
    disabled_with_autostart.pushKV("wallet_eligible", true);
    disabled_with_autostart.pushKV("settings_present", true);
    disabled_with_autostart.pushKV("enabled", false);
    disabled_with_autostart.pushKV("running", false);
    disabled_with_autostart.pushKV("ready", false);
    disabled_with_autostart.pushKV("wallet_locked", false);
    disabled_with_autostart.pushKV("has_identity", true);
    disabled_with_autostart.pushKV("has_policy", true);
    disabled_with_autostart.pushKV("has_safety_policy", true);
    disabled_with_autostart.pushKV("operation_mode", "automatic");
    disabled_with_autostart.pushKV("autostart", true);
    disabled_with_autostart.pushKV("service_state", "stopped");
    disabled_with_autostart.pushKV("readiness_errors",
                                   UniValue{UniValue::VARR});
    tab.setPaymasterReadinessStatusForTesting(disabled_with_autostart);
    QLabel* runtime_status = tab.findChild<QLabel*>(
        QStringLiteral("paymasterActivityRuntimeStatus"));
    QVERIFY(runtime_status != nullptr);
    QVERIFY(runtime_status->text().contains(
        QStringLiteral("configuration is disabled"), Qt::CaseInsensitive));
    QVERIFY(!runtime_status->text().contains(
        QStringLiteral("will start it"), Qt::CaseInsensitive));
}


void PaymasterWidgetTests::paymasterPoolPreparationStoredFeeDiagnostics()
{
    using namespace DigiDollar::Paymaster;
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-pool-fee-diagnostics");
    CKey key;
    key.MakeNewKey(true);
    ProviderMaintenanceOutput output;
    output.asset = PoolAsset::DD_CARRIER;
    output.purpose = PoolPurpose::OPERATIONAL;
    output.script_pub_key = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    output.carrier_value = DDCents{100};
    ProviderMaintenanceRecord record;
    record.kind = ProviderMaintenanceKind::PREPARE_CARRIER;
    record.operation_id = uint256S("a1");
    record.plan_id = uint256S("a2");
    record.preparation_authorization = uint256S("a3");
    record.preparation_request = uint256S("a4");
    record.maximum_fee = DGBSatoshis{20000000};
    record.created_at = record.updated_at = 1000;
    record.outputs = {output};
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    const std::vector<std::string> errors{
        "PAYMASTER_POOL_FEE_LIMIT",
        "PAYMASTER_POOL_FEE_LIMIT: estimated fee 0.25 DGB exceeds approved setup limit 0.20 DGB",
        "PAYMASTER_POOL_FEE_ESTIMATE_EXCEEDED: signed fee 0.15 DGB exceeds planned fee 0.1 DGB; approved setup limit 0.20 DGB",
        "PAYMASTER_POOL_FEE_INVALID",
        "PAYMASTER_POOL_WAITING_FUNDS: insufficient DD"};
    LOCK(wallet->cs_wallet);
    wallet::WalletBatch batch{wallet->GetDatabase()};
    for (const auto& error : errors) {
        record.preparation_error = error;
        ProviderMaintenanceLedger ledger;
        ledger.records = {record};
        QVERIFY(batch.WritePaymasterMaintenanceLedger(ledger));
        const auto records = wallet::paymaster_rpc::internal::PoolPreparationToJSON(*wallet);
        QCOMPARE(records.size(), size_t{1});
        const auto& step = records[0];
        const bool fee_detail = error.rfind("PAYMASTER_POOL_FEE_", 0) == 0 && error.find(':') != std::string::npos;
        QCOMPARE(step.find_value("error").get_str(), fee_detail ? error.substr(0, error.find(':')) : error);
        QCOMPARE(step.find_value("diagnostic").isStr(), fee_detail);
        QCOMPARE(step.find_value("state").get_str(), std::string{"pending_creation"});
        QCOMPARE(step.find_value("maximum_fee_satoshis").getInt<int64_t>(), int64_t{20000000});
        QCOMPARE(step.find_value("required_output_cents").getInt<int64_t>(), int64_t{100});
        QCOMPARE(step.find_value("required_output_satoshis").getInt<int64_t>(), int64_t{0});
        QVERIFY(step.find_value("confirmed_available_satoshis").isNum());
        if (wallet->GetDDWallet()) {
            QCOMPARE(step.find_value("confirmed_available_cents").getInt<int64_t>(), int64_t{0});
            QCOMPARE(step.find_value("capital_shortfall_cents").getInt<int64_t>(), int64_t{100});
        }
        QVERIFY(step.find_value("txid").isNull());
        if (fee_detail) {
            auto pool = PaymasterLiquidityPoolStatus();
            pool.pushKV("preparation", records);
            panel->setLiquidityPoolForTesting(pool);
            QVERIFY(panel->findChild<QLabel*>("paymasterPoolPreparationStatus")->text().contains(QString::fromStdString(step.find_value("diagnostic").get_str())));
        }
        ProviderMaintenanceLedger after;
        QVERIFY(batch.ReadPaymasterMaintenanceLedger(after));
        QCOMPARE(after.records[0].preparation_error, error);
        QCOMPARE(after.records[0].maximum_fee.value, int64_t{20000000});
        QVERIFY(after.records[0].transaction_id.IsNull());
    }
}

void PaymasterWidgetTests::paymasterPoolPreparationDiagnostics_data()
{
    QTest::addColumn<QString>("state");
    QTest::addColumn<QString>("error");
    QTest::addColumn<QString>("expected_action");
    QTest::addColumn<QString>("expected_text");
    QTest::newRow("fee_limit") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_FEE_LIMIT") << QStringLiteral("review_liquidity") << QStringLiteral("0.20000000 DGB");
    QTest::newRow("invalid_fee") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_FEE_INVALID") << QStringLiteral("inspect_error") << QStringLiteral("Raising the approved setup limit does not resolve");
    QTest::newRow("estimate_exceeded") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_FEE_ESTIMATE_EXCEEDED") << QStringLiteral("inspect_error") << QStringLiteral("Raising the approved setup limit does not resolve");
    QTest::newRow("funding") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_WAITING_FUNDS: insufficient DD") << QStringLiteral("review_liquidity") << QStringLiteral("Current funding amounts are unavailable");
    QTest::newRow("funding_dd") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_WAITING_FUNDS: old error") << QStringLiteral("review_liquidity") << QStringLiteral("missing capital: 3.00 DD");
    QTest::newRow("funding_both") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_WAITING_FUNDS: old error") << QStringLiteral("review_liquidity") << QStringLiteral("missing capital: 1.43060000 DGB");
    QTest::newRow("funding_pending") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_WAITING_FUNDS: old error") << QStringLiteral("review_liquidity") << QStringLiteral("mine a block to confirm incoming");
    QTest::newRow("funding_received") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_WAITING_FUNDS: old error") << QStringLiteral("review_liquidity") << QStringLiteral("Reserve capital is covered");
    QTest::newRow("funding_invalid") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_WAITING_FUNDS: old error") << QStringLiteral("review_liquidity") << QStringLiteral("Current funding amounts are unavailable");
    QTest::newRow("funding_unknown") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_WAITING_FUNDS: old error") << QStringLiteral("review_liquidity") << QStringLiteral("Current funding amounts are unavailable");
    QTest::newRow("parent_confirmation") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_WAITING_CONFIRMATION") << QStringLiteral("wait") << QStringLiteral("funding inputs to confirm");
    QTest::newRow("saved_transaction") << QStringLiteral("pending_confirmation") << QStringLiteral("PAYMASTER_POOL_WAITING_CONFIRMATION") << QStringLiteral("wait") << QStringLiteral("saved transaction is waiting");
    QTest::newRow("queued") << QStringLiteral("pending_creation") << QStringLiteral("") << QStringLiteral("wait") << QStringLiteral("30 seconds");
    QTest::newRow("policy_changed") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_POOL_POLICY_CHANGED") << QStringLiteral("review_liquidity") << QStringLiteral("policy changed");
    QTest::newRow("locked") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_WALLET_LOCKED") << QStringLiteral("unlock") << QStringLiteral("wallet unlock");
    QTest::newRow("disabled") << QStringLiteral("pending_creation") << QStringLiteral("PAYMASTER_PROVIDER_DISABLED") << QStringLiteral("review_liquidity") << QStringLiteral("configuration is disabled");
    QTest::newRow("conflict") << QStringLiteral("conflict") << QStringLiteral("PAYMASTER_POOL_TRANSACTION_CONFLICT") << QStringLiteral("inspect_error") << QStringLiteral("has a conflict");
    QTest::newRow("unknown") << QStringLiteral("pending_creation") << QStringLiteral("FUTURE_POOL_ERROR") << QStringLiteral("inspect_error") << QStringLiteral("diagnostic review");
    QTest::newRow("unknown_state") << QStringLiteral("future_state") << QStringLiteral("") << QStringLiteral("inspect_error") << QStringLiteral("diagnostic review");
}

void PaymasterWidgetTests::paymasterPoolPreparationDiagnostics()
{
    QFETCH(QString, state);
    QFETCH(QString, error);
    QFETCH(QString, expected_action);
    QFETCH(QString, expected_text);
    UniValue step{UniValue::VOBJ};
    step.pushKV("plan_id", std::string(64, 'a'));
    step.pushKV("operation_id", std::string(64, 'b'));
    step.pushKV("kind", "preparation");
    step.pushKV("state", state.toStdString());
    step.pushKV("error", error.toStdString());
    step.pushKV("asset", "dd_carrier");
    step.pushKV("maximum_fee_satoshis", 20000000);
    const QString test_case = QString::fromLatin1(QTest::currentDataTag());
    if (test_case.startsWith(QLatin1String("funding_")) && test_case != QLatin1String("funding_unknown")) {
        step.pushKV("required_output_cents", 900);
        step.pushKV("confirmed_available_cents", test_case == QLatin1String("funding_received") ? 900 : 600);
        step.pushKV("capital_shortfall_cents", test_case == QLatin1String("funding_received") ? 0 :
            test_case == QLatin1String("funding_invalid") ? -1 : 300);
        step.pushKV("pending_cents", test_case == QLatin1String("funding_pending") ? 300 : 0);
        step.pushKV("confirmed_available_satoshis", 186940000);
    }
    if (state == QLatin1String("pending_confirmation")) step.pushKV("txid", std::string(64, 'b'));
    UniValue steps{UniValue::VARR};
    steps.push_back(step);
    if (test_case == QLatin1String("funding_both")) {
        UniValue dgb{UniValue::VOBJ};
        dgb.pushKV("plan_id", std::string(64, 'a'));
        dgb.pushKV("operation_id", std::string(64, 'c'));
        dgb.pushKV("kind", "preparation");
        dgb.pushKV("asset", "dgb");
        dgb.pushKV("state", "pending_creation");
        dgb.pushKV("error", "PAYMASTER_POOL_WAITING_DGB: Insufficient funds");
        dgb.pushKV("maximum_fee_satoshis", 50000000);
        dgb.pushKV("required_output_satoshis", 330000000);
        dgb.pushKV("confirmed_available_satoshis", 186940000);
        dgb.pushKV("available_including_unconfirmed_satoshis", 186940000);
        dgb.pushKV("capital_shortfall_satoshis", 143060000);
        steps.push_back(dgb);
    }
    UniValue snapshot;
    QVERIFY(snapshot.read(R"({"schema_version":1,"unlocked_until":0,"provider":{"running":true,"ready":false,"enabled":true,"autostart":false,"wallet_locked":false,"service_state":"waiting_for_readiness","last_service_error":"PAYMASTER_POOL_PREPARATION_PENDING","readiness_errors":["PAYMASTER_OPERATIONAL_SLOT_MISSING"],"transport":{"listener_ready":true},"backup_status":{"required":true}}})"));
    UniValue provider = snapshot.find_value("provider");
    provider.pushKV("preparation", steps);
    if (test_case.startsWith(QLatin1String("funding_"))) {
        provider.pushKV("running", false);
        provider.pushKV("start_requested", true);
        provider.pushKV("active_operations", steps);
    }
    snapshot.pushKV("network", "regtest");
    snapshot.pushKV("provider", provider);
    const UniValue diagnostics = DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100);
    QCOMPARE(QString::fromStdString(diagnostics[0].find_value("action").get_str()), expected_action);
    snapshot.pushKV("diagnostics", diagnostics);

    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    int mutations{0};
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        if (method.rfind("get", 0) == 0) throw std::runtime_error("No follow-up snapshot in this fixture");
        ++mutations;
        return UniValue{UniValue::VOBJ};
    });
    panel->setMutationSnapshotsAvailableForTesting(true, true, true);
    auto pool = PaymasterLiquidityPoolStatus();
    pool.pushKV("preparation", steps);
    panel->setOperatorStatusForTesting(snapshot);
    panel->setLiquidityPoolForTesting(pool);
    panel->setOperatorStatusForTesting(snapshot);
    auto* details = panel->findChild<QLabel*>("paymasterPoolPreparationStatus");
    auto* cancel = panel->findChild<QPushButton*>("paymasterCancelPoolPreparation");
    auto* headline = panel->findChild<QLabel*>("paymasterOperatorHeadline");
    auto* hint = panel->findChild<QLabel*>("paymasterOperatorHint");
    QVERIFY(details && cancel && headline && hint);
    QVERIFY2(details->text().contains(expected_text), qPrintable(details->text()));
    if (expected_action == QLatin1String("wait") || expected_action == QLatin1String("review_liquidity")) {
        if (error == QLatin1String("PAYMASTER_POOL_FEE_LIMIT")) {
            QVERIFY(headline->text().contains("Setup fee"));
            QVERIFY(hint->text().contains("new plan"));
        } else {
            QVERIFY(headline->text().contains(QStringLiteral("Pool preparation")));
            QVERIFY2(hint->text().contains(expected_text), qPrintable(hint->text()));
            QVERIFY(!hint->text().contains(QStringLiteral("Last attempt diagnostic:")));
        }
    }
    QCOMPARE(!cancel->isHidden(), state == QLatin1String("pending_creation"));
    QCOMPARE(mutations, 0);
    if (test_case == QLatin1String("funding_unknown")) {
        QVERIFY(!hint->text().contains(QStringLiteral("confirmed available: 0")));
        QVERIFY(!hint->text().contains(QStringLiteral("Receive the missing")));
    }
    if (test_case == QLatin1String("funding_both")) {
        QVERIFY(hint->text().contains(QStringLiteral("missing capital: 3.00 DD")));
        QVERIFY(hint->text().contains(QStringLiteral("not an estimate")));
        QVERIFY(hint->text().contains(QStringLiteral("Automatic refill does not need to be enabled")));
        QVERIFY(!hint->text().contains(QStringLiteral("mine a block")));
        QVERIFY(headline->text().contains(QStringLiteral("Start requested")));
        const auto* task = panel->findChild<QLabel*>("paymasterTaskStatus");
        QVERIFY(task->text().contains(QStringLiteral("missing capital: 3.00 DD")));
        QVERIFY(task->text().contains(QStringLiteral("missing capital: 1.43060000 DGB")));
        auto* next = panel->findChild<QPushButton*>("paymasterContinueTask");
        QVERIFY(next && !next->isHidden());
        QVERIFY(next->text().contains(QStringLiteral("funding and next steps")));
        const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_FUNDING_SCREENSHOT");
        panel->setObjectName("paymasterWidget");
        for (const auto& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
            QFile css(QStringLiteral(":/css/") + theme);
            QVERIFY(css.open(QIODevice::ReadOnly));
            panel->setStyleSheet(QString::fromUtf8(css.readAll()));
            panel->findChild<QWidget*>("paymasterSetupChoice")->hide();
            panel->findChild<QWidget*>("paymasterConfiguredOverview")->show();
            panel->findChild<QGroupBox*>("paymasterOperatorCard")->show();
            for (const int width : {1400, 900}) {
                panel->resize(width, 1100);
                panel->show();
                QVERIFY(QTest::qWaitForWindowExposed(panel.get()));
                panel->findChild<QTimer*>("paymasterSetupStatusTimer")->stop();
                QCoreApplication::processEvents();
                QVERIFY(task->height() >= task->heightForWidth(task->width()));
                QVERIFY(hint->height() >= hint->heightForWidth(hint->width()));
                auto* page = panel->findChild<QScrollArea*>("paymasterOverviewPage");
                QCOMPARE(page->horizontalScrollBar()->maximum(), 0);
                if (!screenshot.isEmpty()) QVERIFY(panel->grab().save(screenshot + "-" + theme + "-" + QString::number(width) + ".png"));
            }
        }
        next->click();
        QCOMPARE(panel->findChild<QStackedWidget*>("paymasterSettingsPages")->currentWidget(),
            panel->findChild<QWidget*>("paymasterLiquidityPage"));
        QCOMPARE(mutations, 0);
    }
    panel->setPrivacy(true);
    QVERIFY(details->text().isEmpty());
    QVERIFY(cancel->isHidden());
}

void PaymasterWidgetTests::paymasterPoolPreparationCancellation_data()
{
    QTest::addColumn<QString>("decision");
    for (const char* outcome : {"approve", "decline", "privacy", "wallet_change", "signed_race"})
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
}

void PaymasterWidgetTests::paymasterPoolPreparationCancellation()
{
    QFETCH(QString, decision);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    UniValue step;
    QVERIFY(step.read(R"({"plan_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","asset":"dd_carrier","state":"pending_creation","error":"PAYMASTER_POOL_FEE_LIMIT","maximum_fee_satoshis":20000000})"));
    UniValue steps{UniValue::VARR};
    steps.push_back(step);
    auto pool = PaymasterLiquidityPoolStatus();
    pool.pushKV("preparation", steps);
    int cancels{0};
    int other_mutations{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command.rfind("get", 0) == 0) throw std::runtime_error("test follow-up unavailable");
        if (command != "preparepaymasterpool") {
            ++other_mutations;
            return UniValue{};
        }
        ++cancels;
        if (!params[0].find_value("cancel").isTrue() || !params[0].find_value("execute").isTrue() ||
            params[0].find_value("plan_id").get_str() != std::string(64, 'a') || params[0].size() != 7) ++other_mutations;
        UniValue result{UniValue::VOBJ};
        result.pushKV("plan_id", std::string(64, 'a'));
        result.pushKV("cancelled", decision != QLatin1String("signed_race"));
        UniValue returned{UniValue::VARR};
        if (decision == QLatin1String("signed_race")) {
            step.pushKV("state", "pending_confirmation");
            step.pushKV("txid", std::string(64, 'b'));
            returned.push_back(step);
        }
        result.pushKV("preparation", returned);
        return result;
    });
    panel->setMutationSnapshotsAvailableForTesting(true, true, true);
    panel->setLiquidityPoolForTesting(pool);
    auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    for (int i = 0; i < tabs->count(); ++i)
        tabs->widget(i)->setEnabled(true);
    auto* cancel = panel->findChild<QPushButton*>("paymasterCancelPoolPreparation");
    QVERIFY(cancel && cancel->isEnabled());
    QTimer answer;
    connect(&answer, &QTimer::timeout, panel.get(), [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!box) return;
        answer.stop();
        if (decision == QLatin1String("privacy"))
            panel->setPrivacy(true);
        else {
            if (decision == QLatin1String("wallet_change")) panel->setWalletModel(nullptr);
            box->done(decision == QLatin1String("decline") ? QMessageBox::No : QMessageBox::Yes);
        }
    });
    answer.start(5);
    cancel->click();
    QCOMPARE(cancels, decision == QLatin1String("approve") || decision == QLatin1String("signed_race") ? 1 : 0);
    QCOMPARE(other_mutations, 0);
    if (cancels) {
        QVERIFY(cancel->isHidden());
        auto* output = panel->findChild<QPlainTextEdit*>("paymasterLiquidityResult");
        QVERIFY(output);
        QVERIFY(output->toPlainText().contains(decision == QLatin1String("signed_race") ? QStringLiteral("not confirmed") : QStringLiteral("cancelled")));
    }
}

void PaymasterWidgetTests::paymasterMaintenanceCancellation_data()
{
    QTest::addColumn<QString>("decision");
    for (const char* outcome : {"approve", "decline", "privacy", "wallet_change", "signed_race", "bad_preview", "bad_receipt", "wrong_ids"})
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
}

void PaymasterWidgetTests::paymasterMaintenanceCancellation()
{
    QFETCH(QString, decision);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    UniValue snapshot;
    QVERIFY(snapshot.read(R"({"provider":{"enabled":false,"pool_ready":false,"start_requested":false,
        "liquidity":{"policy":{"automatic_replenishment":false}},
        "active_operations":[{"operation_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "kind":"maintenance","asset":"dd_carrier","state":"pending_creation"}]},"diagnostics":[]})"));
    UniValue ids;
    QVERIFY(ids.read(R"(["aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"] )"));
    int previews{0}, executions{0}, other_mutations{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command.rfind("get", 0) == 0) throw std::runtime_error("test follow-up unavailable");
        if (command != "cancelpaymastermaintenance") { ++other_mutations; return UniValue{}; }
        const bool execute = params[0].find_value("execute").isTrue();
        if (params[0].find_value("operation_ids").write() != ids.write()) ++other_mutations;
        if (execute) {
            ++executions;
            if (params[0].find_value("plan_id").get_str() != std::string(64, 'b')) ++other_mutations;
            if (decision == QLatin1String("signed_race")) throw std::runtime_error("PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
        } else ++previews;
        UniValue result{UniValue::VOBJ};
        result.pushKV("executed", execute && decision != QLatin1String("bad_receipt"));
        result.pushKV("automatic_refill_disabled", execute);
        result.pushKV("plan_id", decision == QLatin1String("bad_preview") ? "invalid" : std::string(64, 'b'));
        result.pushKV("operation_ids", decision == QLatin1String("wrong_ids") ? UniValue{UniValue::VARR} : ids);
        result.pushKV("released_fee_budget_satoshis", 75000000);
        return result;
    });
    panel->setMutationSnapshotsAvailableForTesting(true, true, true);
    panel->setOperatorStatusForTesting(snapshot);
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    for (int i = 0; i < pages->count(); ++i) pages->widget(i)->setEnabled(true);
    auto* cancel = panel->findChild<QPushButton*>("paymasterCancelMaintenance");
    QVERIFY(cancel && !cancel->isHidden() && cancel->isEnabled());
    auto* title = panel->findChild<QLabel*>("paymasterTaskStatus");
    QVERIFY(title && title->text().startsWith("Refill DD reserves"));
    QTimer answer;
    connect(&answer, &QTimer::timeout, panel.get(), [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!box) return;
        answer.stop();
        QVERIFY(box->text().contains("Automatic refill will be turned off"));
        QVERIFY(!cancel->isEnabled());
        if (decision == QLatin1String("privacy")) panel->setPrivacy(true);
        else {
            if (decision == QLatin1String("wallet_change")) panel->setWalletModel(nullptr);
            box->done(decision == QLatin1String("decline") ? QMessageBox::No : QMessageBox::Yes);
        }
    });
    answer.start(5);
    cancel->click();
    answer.stop();
    QCOMPARE(previews, 1);
    const bool approved = decision == QLatin1String("approve") || decision == QLatin1String("signed_race") || decision == QLatin1String("bad_receipt");
    QCOMPARE(executions, approved ? 1 : 0);
    QCOMPARE(other_mutations, 0);
    if (decision == QLatin1String("approve")) {
        QVERIFY(cancel->isHidden());
        QVERIFY(title->text().contains("cancelled; automatic refill is off"));
    } else if (decision == QLatin1String("bad_receipt")) QVERIFY(title->text().contains("not confirmed"));
}

void PaymasterWidgetTests::paymasterSavedTaskTitles()
{
    using Phase = PaymasterOperationController::Phase;
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    for (const auto& example : std::vector<std::tuple<const char*, const char*, const char*>>{
             {"maintenance", "dgb", "Refill DGB reserves"}, {"maintenance", "dd_carrier", "Refill DD reserves"},
             {"preparation", "dgb", "Prepare DGB reserves"}, {"preparation", "dd_carrier", "Prepare DD reserves"},
             {"withdrawal", "dd_carrier", "Withdraw earnings"}}) {
        UniValue snapshot;
        QVERIFY(snapshot.read(R"({"provider":{"enabled":false,"pool_ready":false,"start_requested":false,"active_operations":[]},"diagnostics":[]})"));
        UniValue item{UniValue::VOBJ}, operations{UniValue::VARR};
        item.pushKV("kind", std::get<0>(example));
        item.pushKV("asset", std::get<1>(example));
        item.pushKV("state", "pending_creation");
        item.pushKV("operation_id", std::string(64, 'a'));
        operations.push_back(item);
        auto provider = snapshot.find_value("provider");
        provider.pushKV("active_operations", operations);
        snapshot.pushKV("provider", provider);
        PaymasterOperationController controller;
        QVERIFY(controller.begin(QStringLiteral("Release excess DGB"), 0));
        controller.fail(QStringLiteral("PAYMASTER_PROVIDER_DISABLED"));
        QVERIFY(controller.observe(snapshot, 0, 100));
        QVERIFY(controller.title.isEmpty()); // Previous action must not label saved work.
        panel->setOperatorStatusForTesting(snapshot);
        auto* title = panel->findChild<QLabel*>("paymasterTaskStatus");
        QVERIFY(title && title->text().startsWith(QString::fromLatin1(std::get<2>(example))));
        auto* cancel = panel->findChild<QPushButton*>("paymasterCancelMaintenance");
        QCOMPARE(cancel->isHidden(), std::string(std::get<0>(example)) == "withdrawal");
        // A signed sibling is never included in cancellation.
        item.pushKV("txid", std::string(64, 'c'));
        item.pushKV("state", "pending_confirmation");
        operations = UniValue{UniValue::VARR}; operations.push_back(item);
        provider.pushKV("active_operations", operations); snapshot.pushKV("provider", provider);
        panel->setOperatorStatusForTesting(snapshot);
        QVERIFY(cancel->isHidden());
        // Cancelling all work must clear the card even with no usable reserves.
        provider.pushKV("active_operations", UniValue{UniValue::VARR}); snapshot.pushKV("provider", provider);
        QVERIFY(controller.observe(snapshot, 0, 101));
        QCOMPARE(controller.phase, Phase::Idle);
        QVERIFY(controller.error.isEmpty());
    }
}

void PaymasterWidgetTests::paymasterOperatorOverviewGuidesAndFailsClosed()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName(QStringLiteral("paymasterWidget"));
    panel->setRpcExecutorForTesting([](const std::string&, const UniValue&) { return UniValue{UniValue::VOBJ}; });
    auto* tabs = panel->findChild<QStackedWidget*>(QStringLiteral("paymasterOperatorPages"));
    auto* settings = panel->findChild<QStackedWidget*>(QStringLiteral("paymasterSettingsPages"));
    auto* headline = panel->findChild<QLabel*>(QStringLiteral("paymasterOperatorHeadline"));
    auto* hint = panel->findChild<QLabel*>(QStringLiteral("paymasterOperatorHint"));
    auto* connection = panel->findChild<QLabel*>(QStringLiteral("paymasterOperatorConnection"));
    auto* action = panel->findChild<QPushButton*>(QStringLiteral("paymasterOperatorNextAction"));
    auto* pause = panel->findChild<QPushButton*>(QStringLiteral("paymasterOperatorPause"));
    auto* card = panel->findChild<QGroupBox*>(QStringLiteral("paymasterOperatorCard"));
    QVERIFY(tabs && settings && headline && hint && connection && action && pause && card);
    QCOMPARE(tabs->count(), 4);
    QCOMPARE(settings->count(), 9);
    auto* details = panel->findChild<QWidget*>(QStringLiteral("paymasterTechnicalDetails"));
    QVERIFY(details);
    QVERIFY(details->isHidden());
    auto* details_toggle = panel->findChild<QPushButton*>("paymasterTechnicalDetailsToggle");
    QVERIFY(details_toggle);
    details_toggle->setChecked(true);
    QVERIFY(!details->isHidden());
    for (const char* removed : {"paymasterStartProvider", "paymasterStopProvider", "paymasterEnableProvider"}) {
        QVERIFY(!panel->findChild<QPushButton*>(removed));
    }
    QVERIFY(card->isAncestorOf(action));
    QVERIFY(card->isAncestorOf(pause));
    QCOMPARE(pause->text(), QStringLiteral("Pause provider…"));
    details_toggle->setChecked(false);
    auto snapshot = [](const char* code, const char* diagnostic_state, const char* next, bool running, bool ready, bool locked) {
        UniValue value;
        value.read(R"({"schema_version":1,"unlocked_until":0,"provider":{"running":false,"ready":true,"wallet_locked":false,"service_state":"stopped","transport":{"listener_ready":true},"backup_status":{"required":false}},"diagnostics":[]})");
        UniValue provider = value.find_value("provider");
        provider.pushKV("running", running);
        provider.pushKV("ready", ready);
        provider.pushKV("wallet_locked", locked);
        provider.pushKV("service_state", running ? "active" : "stopped");
        value.pushKV("provider", provider);
        UniValue diagnostic{UniValue::VOBJ};
        diagnostic.pushKV("code", code);
        diagnostic.pushKV("state", diagnostic_state);
        diagnostic.pushKV("action", next);
        diagnostic.pushKV("area", "budgets");
        UniValue diagnostics{UniValue::VARR};
        diagnostics.push_back(diagnostic);
        value.pushKV("diagnostics", diagnostics);
        return value;
    };
    const UniValue ready = snapshot("PAYMASTER_LOCAL_READY", "ready", "start", false, true, false);
    panel->setOperatorStatusForTesting(ready);
    QVERIFY(headline->text().contains(QStringLiteral("Ready to start")));
    QVERIFY(action->text().contains(QStringLiteral("Start provider")));
    QVERIFY(pause->isHidden());
    QVERIFY(connection->text().contains(QStringLiteral("no current measurement")));
    QVERIFY(!hint->text().contains(QStringLiteral("PAYMASTER_")));

    const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_UX_SCREENSHOT");
    for (const auto& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
        QFile stylesheet(QStringLiteral(":/css/") + theme);
        QVERIFY(stylesheet.open(QIODevice::ReadOnly));
        panel->setStyleSheet(QString::fromUtf8(stylesheet.readAll()));
        panel->findChild<QWidget*>(QStringLiteral("paymasterSetupChoice"))->hide();
        panel->findChild<QWidget*>(QStringLiteral("paymasterConfiguredOverview"))->show();
        card->show();
        panel->resize(1180, 900);
        panel->show();
        QCoreApplication::processEvents();
        const auto luminance = [](const QColor& color) {
            const auto channel = [](double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
            return 0.2126 * channel(color.redF()) + 0.7152 * channel(color.greenF()) + 0.0722 * channel(color.blueF());
        };
        const double background = luminance(card->palette().color(QPalette::Window));
        for (auto* text : {headline, hint, connection}) {
            const double foreground = luminance(text->palette().color(QPalette::WindowText));
            const double contrast = (std::max(background, foreground) + 0.05) / (std::min(background, foreground) + 0.05);
            QVERIFY2(contrast >= 4.5, qPrintable(theme + QStringLiteral(" operator text contrast: ") + text->objectName()));
        }
        if (!screenshot.isEmpty()) {
            QVERIFY(panel->grab().save(theme == QLatin1String("dark") ? screenshot : screenshot + QStringLiteral(".light.png")));
        }
    }

    panel->setOperatorStatusForTesting(snapshot("PAYMASTER_PROVIDER_DISABLED", "action_required", "enable", false, false, false));
    QCOMPARE(action->text(), QStringLiteral("Resume provider…"));

    // Core running is not evidence of active processing when the wallet is locked.
    panel->setOperatorStatusForTesting(snapshot("PAYMASTER_WALLET_LOCKED", "action_required", "unlock", true, false, true));
    QVERIFY(headline->text().contains(QStringLiteral("Waiting for wallet unlock")));
    QVERIFY(action->text().contains(QStringLiteral("Unlock wallet")));
    QVERIFY(!pause->isHidden());
    QVERIFY(card->property("statusKind").toString() != QLatin1String("ready"));

    for (int i = 0; i < tabs->count(); ++i)
        tabs->widget(i)->setEnabled(true);
    panel->setOperatorStatusForTesting(snapshot("PAYMASTER_SAFETY_LIMIT_EXHAUSTED", "action_required", "review_budget", true, false, false));
    action->click();
    QCOMPARE(tabs->currentWidget(), static_cast<QWidget*>(settings));
    QCOMPARE(settings->currentWidget()->objectName(), QStringLiteral("paymasterSafetyPolicyPage"));
    QVERIFY(hint->text().contains(QStringLiteral("never raised automatically")));

    tabs->setCurrentIndex(0);
    panel->setOperatorStatusForTesting(snapshot("FUTURE_STATUS", "unknown", "inspect_error", true, true, false));
    QVERIFY(!headline->text().contains(QStringLiteral("running")));
    QVERIFY(!hint->text().contains(QStringLiteral("FUTURE_STATUS")));
    action->click();
    QVERIFY(!details->isHidden());
    panel->setOperatorStatusForTesting(snapshot("FUTURE_READY", "ready", "start", false, true, false));
    QVERIFY(!action->text().contains(QStringLiteral("Start provider")));
    panel->setOperatorStatusForTesting(UniValue{UniValue::VOBJ});
    QVERIFY(headline->text().contains(QStringLiteral("unavailable")));
    QVERIFY(!action->text().contains(QStringLiteral("Start")));

    // Use actual Core diagnostics: reserved payment capacity and unconfirmed
    // successors are normal waits, not an unknown provider failure.
    int unexpected_mutations{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        if (command.rfind("get", 0) != 0 && command.rfind("list", 0) != 0) ++unexpected_mutations;
        return UniValue{UniValue::VOBJ};
    });
    auto* capital = panel->findChild<QLabel*>("paymasterOverviewLiquidityStatus");
    auto* capital_action = panel->findChild<QPushButton*>("paymasterOverviewLiquidityAction");
    QVERIFY(capital && capital_action);
    for (const bool reserved : {true, false}) {
        UniValue waiting = ready;
        auto provider = waiting.find_value("provider");
        provider.pushKV("running", true);
        provider.pushKV("ready", false);
        provider.pushKV("service_state", "waiting_for_liquidity_confirmation");
        provider.pushKV("last_service_error", "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING");
        UniValue errors{UniValue::VARR}, pool{UniValue::VOBJ};
        errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
        provider.pushKV("readiness_errors", errors);
        pool.pushKV("reserved", reserved ? 2 : 0);
        provider.pushKV("pool", pool);
        waiting.pushKV("provider", provider);
        waiting.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
        panel->setOperatorStatusForTesting(waiting);
        QCOMPARE(headline->text(), reserved ? QStringLiteral("Payment reserves in use") : QStringLiteral("Waiting for reserve confirmations"));
        QVERIFY(hint->text().contains(QStringLiteral("automatically")));
        QVERIFY(!action->text().contains(QStringLiteral("Start")));
        QCOMPARE(card->property("statusKind").toString(), QStringLiteral("waiting"));
        QVERIFY(capital->text().contains(reserved ? QStringLiteral("reserved for a payment") : QStringLiteral("blockchain confirmation")));
        QCOMPARE(capital_action->text(), QStringLiteral("View progress"));
        action->click();
        if (reserved) QVERIFY(tabs->currentWidget() != static_cast<QWidget*>(settings));
        else QCOMPARE(CurrentPaymasterPage(tabs)->objectName(), QStringLiteral("paymasterLiquidityPage"));

        // Unknown diagnostics take priority even with an expected service wait.
        errors.push_back("PAYMASTER_INVALID_MAINTENANCE_LEDGER");
        provider.pushKV("readiness_errors", errors);
        waiting.pushKV("provider", provider);
        waiting.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
        panel->setOperatorStatusForTesting(waiting);
        QCOMPARE(headline->text(), QStringLiteral("Status needs review"));
        QCOMPARE(action->text(), QStringLiteral("View diagnostics"));
    }
    QCOMPARE(unexpected_mutations, 0);

    // Expired unlock information cannot leave the prior start action visible.
    UniValue expired = ready;
    expired.pushKV("unlocked_until", int64_t{1});
    panel->setOperatorStatusForTesting(expired);
    QVERIFY(action->text().contains(QStringLiteral("Unlock wallet")));
    panel->setOperatorStatusForTesting(ready);
    panel->setPrivacy(true);
    QVERIFY(card->isHidden());
    QVERIFY(connection->text().isEmpty());
    QVERIFY(!action->isEnabled());
    QVERIFY(!action->toolTip().contains(QStringLiteral("Start")));
    panel->setPrivacy(false);
    QVERIFY(!action->text().contains(QStringLiteral("Start")));
}

void PaymasterWidgetTests::paymasterOperatingUnlock_data()
{
    QTest::addColumn<QString>("choice");
    for (const auto* choice : {"continuous", "timed", "cancel", "privacy", "wallet_change", "privacy_password", "wallet_password"})
        QTest::newRow(choice) << QString::fromLatin1(choice);
}
void PaymasterWidgetTests::paymasterOperatingUnlock()
{
    QFETCH(QString, choice);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    UniValue snapshot;
    QVERIFY(snapshot.read(R"({"schema_version":1,"encrypted":true,"unlocked_until":12345678900,"provider":{"running":false,"ready":true,"wallet_locked":false,"service_state":"stopped"},"diagnostics":[]})"));
    std::vector<UniValue> unlocks;
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "walletpassphrase") { unlocks.push_back(params); return UniValue{}; }
        if (command == "getpaymasteroperatorinfo") return snapshot;
        throw std::runtime_error("test follow-up unavailable");
    });
    auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    QVERIFY(tabs && settings);
    tabs->widget(tabs->indexOf(settings))->setEnabled(true);
    auto* button = panel->findChild<QPushButton*>("paymasterUnlockOperation");
    QVERIFY(button);
    QVERIFY(button->isEnabled());
    bool saw_default{false}, saw_password{false};
    QTimer answer;
    connect(&answer, &QTimer::timeout, panel.get(), [&] {
        if (auto* dialog = panel->findChild<QDialog*>("paymasterOperatingUnlockDialog"); dialog && dialog->isVisible()) {
            auto* mode = dialog->findChild<QComboBox*>("paymasterOperatingUnlockMode");
            auto* seconds = dialog->findChild<QSpinBox*>("paymasterOperatingUnlockSeconds");
            saw_default = mode && mode->currentIndex() == 0 && seconds && !seconds->isEnabled();
            if (choice == QLatin1String("timed")) { mode->setCurrentIndex(1); seconds->setValue(7200); }
            if (choice == QLatin1String("privacy")) panel->setPrivacy(true);
            if (choice == QLatin1String("wallet_change")) panel->setWalletModel(nullptr);
            dialog->done(choice == QLatin1String("cancel") ? QDialog::Rejected : QDialog::Accepted);
        } else if (auto* password = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            saw_password = true;
            if (choice == QLatin1String("privacy_password")) panel->setPrivacy(true);
            if (choice == QLatin1String("wallet_password")) panel->setWalletModel(nullptr);
            password->setTextValue(QStringLiteral("test passphrase"));
            password->accept();
        }
    });
    answer.start(10);
    button->click();
    answer.stop();
    QVERIFY(saw_default);
    const bool approved = choice == QLatin1String("continuous") || choice == QLatin1String("timed");
    QCOMPARE(saw_password, approved || choice == QLatin1String("privacy_password") || choice == QLatin1String("wallet_password"));
    QCOMPARE(unlocks.size(), approved ? size_t{1} : size_t{0});
    if (approved) {
        QCOMPARE(unlocks[0][0].get_str(), std::string{"test passphrase"});
        QCOMPARE(unlocks[0][1].getInt<int64_t>(), choice == QLatin1String("continuous") ? int64_t{0} : int64_t{7200});
        QCOMPARE(unlocks[0][2].get_bool(), choice == QLatin1String("continuous"));
    }
}

void PaymasterWidgetTests::paymasterClientFallbackContinues_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* value : {"continue", "restored_gross", "no_resume", "signed", "rpc_error"})
        QTest::newRow(value) << QString::fromLatin1(value);
}

void PaymasterWidgetTests::paymasterClientFallbackContinues()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-fallback-continuation");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    form.setDialogHandlerForTesting([](QMessageBox::Icon, const QString&, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) { return QMessageBox::Cancel; });
    QStringList actions;
    std::vector<UniValue> sends;
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "senddigidollar") {
            sends.push_back(params);
            return PaymasterSessionView("INPUTS_RESERVED", "none", "CANDIDATE");
        }
        if (command != "resolvepaymastersession") throw std::runtime_error("unexpected RPC");
        const auto action = params[1].get_str();
        actions.push_back(QString::fromStdString(action));
        if (action == "fallback" && outcome == QLatin1String("rpc_error")) throw std::runtime_error("PAYMASTER_FALLBACK_FAILED");
        auto result = PaymasterSessionView("INPUTS_RESERVED", "none", action == "fallback" ? "REJECTED" : "CANDIDATE");
        if (action == "fallback" && outcome == QLatin1String("no_resume")) {
            UniValue allowed{UniValue::VARR};
            allowed.push_back("refresh");
            allowed.push_back("abandon_unsigned");
            result.pushKV("allowed_actions", allowed);
        }
        if (outcome == QLatin1String("restored_gross")) {
            auto session = result.find_value("session");
            session.pushKV("requested_fee_mode", "auto");
            session.pushKV("privacy_profile", "high");
            session.pushKV("subtract_paymaster_fee_from_amount", true);
            session.pushKV("send_all_spendable_dd", true);
            auto order = session.find_value("resume_order");
            order.pushKV("fee_mode", "auto");
            order.pushKV("privacy", "high");
            order.pushKV("maximum_provider_attempts", 1);
            order.pushKV("subtract_paymaster_fee_from_amount", true);
            order.pushKV("send_all_spendable_dd", true);
            session.pushKV("resume_order", order);
            result.pushKV("session", session);
            auto attempt = result.find_value("attempt");
            attempt.pushKV("privacy_profile", "high");
            result.pushKV("attempt", attempt);
        }
        if (outcome == QLatin1String("signed")) return PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
        return result;
    });
    form.setWalletModel(gui.walletModel.get());
    client->setPaymasterSessionForTesting("INPUTS_RESERVED", "none", true,
                                          "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx", 3.25, "CANDIDATE");
    QVERIFY(QMetaObject::invokeMethod(client, "fallbackPaymasterSession", Qt::DirectConnection));
    if (outcome == QLatin1String("signed"))
        QCOMPARE(actions, QStringList{"refresh"});
    else
        QCOMPARE(actions, QStringList({"refresh", "fallback"}));
    if (outcome != QLatin1String("continue") && outcome != QLatin1String("restored_gross")) {
        QVERIFY(sends.empty());
        QVERIFY(!client->isBusy());
        return;
    }
    QCOMPARE(sends.size(), size_t{1});
    QCOMPARE(sends.front()[6].find_value("fee_mode").get_str(), outcome == QLatin1String("restored_gross") ? std::string{"auto"} : std::string{"paymaster"});
    if (outcome == QLatin1String("restored_gross")) {
        QVERIFY(sends.front()[6].find_value("subtract_paymaster_fee_from_amount").isTrue());
        QVERIFY(sends.front()[6].find_value("send_all_spendable_dd").isTrue());
        QCOMPARE(sends.front()[6].find_value("privacy").get_str(), std::string{"high"});
        QCOMPARE(sends.front()[6].find_value("maximum_provider_attempts").getInt<int>(), 1);
        form.setSelectedDigiDollarInputsForTesting({COutPoint{uint256::ONE, 99}});
        QVERIFY(!client->beginSweep());
        client->amountChanged(false);
        QCOMPARE(client->buildPaymasterSendParams(QStringLiteral("edited recipient"), 999).write(), sends.front().write());
    }
    QVERIFY(sends.front()[6].find_value("prepare_only").isTrue());
    QVERIFY(sends.front()[6].find_value("authorization_commitment").isNull());
    QCOMPARE(sends.front()[6].find_value("request_id").get_str(), std::string{"00000000-0000-4000-8000-000000000001"});
    QVERIFY(QMetaObject::invokeMethod(client, "pollPaymasterSession", Qt::DirectConnection));
    QCOMPARE(sends.size(), size_t{2});
    QCOMPARE(sends.front().write(), sends.back().write());
}

void PaymasterWidgetTests::paymasterClientSessionDiscoveryFailures_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* value : {"rpc_error", "reservation_conflict", "privacy_retry", "missing_fields", "count", "cursor", "bad_entry", "wallet_switch"})
        QTest::newRow(value) << QString::fromLatin1(value);
}

void PaymasterWidgetTests::paymasterClientSessionDiscoveryFailures()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-discovery-failure");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    int send_calls{0};
    int dialogs{0};
    QString dialog_message;
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString& title, const QString& message, QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        ++dialogs;
        if (title != QStringLiteral("Saved transfers unavailable")) ++send_calls;
        dialog_message = message;
        return QMessageBox::Ok;
    });
    WalletModel::RpcCallback listing;
    client->setPaymasterAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, WalletModel::RpcCallback callback) {
        if (command == "getpaymasterclientsafetystatus")
            callback(PaymasterClientSafetyStatus(), {});
        else if (command == "listdigidollarsendsessions")
            listing = std::move(callback);
        else {
            ++send_calls;
            callback({}, "unexpected mutation");
        }
    });
    form.setWalletModel(gui.walletModel.get());
    QVERIFY(bool(listing));
    QVERIFY(!client->isReady());
    auto* retry = form.findChild<QPushButton*>("loadPersistedPaymasterSession");
    auto* status = form.findChild<QLabel*>("persistedPaymasterSessionsStatus");
    auto* progress = form.findChild<QProgressBar*>("paymasterSessionDiscoveryProgress");
    auto* detail = form.findChild<QLabel*>("paymasterSessionDiscoveryError");
    QVERIFY(retry && status && progress && detail);
    QVERIFY(!progress->isHidden());
    QCOMPARE(progress->minimum(), 0);
    QCOMPARE(progress->maximum(), 0);
    QVERIFY(retry->text().contains("Loading"));
    QVERIFY(!retry->isEnabled());
    client->send("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx", 325);
    QCOMPARE(send_calls, 0);
    if (outcome == QLatin1String("wallet_switch")) {
        auto old = std::move(listing);
        form.setWalletModel(nullptr);
        form.setWalletModel(gui.walletModel.get());
        old(EmptyPaymasterSessionList(), {});
        QVERIFY(!client->isReady());
        auto current = std::move(listing);
        current(EmptyPaymasterSessionList(), {});
        QVERIFY(client->isReady());
        return;
    }
    auto result = EmptyPaymasterSessionList();
    if (outcome == QLatin1String("missing_fields")) result = UniValue{UniValue::VOBJ};
    if (outcome == QLatin1String("count")) result.pushKV("count", 1);
    if (outcome == QLatin1String("cursor")) result.pushKV("next_cursor", "more");
    if (outcome == QLatin1String("bad_entry")) {
        UniValue entries{UniValue::VARR};
        entries.push_back(UniValue{UniValue::VOBJ});
        result.pushKV("sessions", entries);
        result.pushKV("count", 1);
    }
    auto failed = std::move(listing);
    const QString rpc_error = outcome == QLatin1String("reservation_conflict") ? QStringLiteral("PAYMASTER_RESERVATION_SESSION_CONFLICT") :
                              (outcome == QLatin1String("rpc_error") || outcome == QLatin1String("privacy_retry")) ? QStringLiteral("PAYMASTER_SESSION_DATABASE_READ") : QString{};
    failed(result, rpc_error);
    QVERIFY(!client->isReady());
    QVERIFY(status->text().contains("could not be read"));
    QVERIFY(retry->isEnabled());
    QVERIFY(progress->isHidden());
    QVERIFY(!detail->isHidden());
    QCOMPARE(detail->textFormat(), Qt::PlainText);
    QCOMPARE(dialogs, 0); // Startup failure is inline only.
    if (!rpc_error.isEmpty()) QVERIFY(detail->text().contains(rpc_error));
    if (outcome == QLatin1String("reservation_conflict")) QVERIFY(detail->text().contains("Retrying the same data will not fix it"));
    retry->click();
    QVERIFY(bool(listing));
    QVERIFY(!progress->isHidden());
    QVERIFY(!retry->isEnabled());
    auto repeated_failure = std::move(listing);
    if (outcome == QLatin1String("privacy_retry")) client->setPrivacy(true);
    repeated_failure(result, rpc_error);
    if (outcome == QLatin1String("privacy_retry")) {
        QCOMPARE(dialogs, 0);
        QVERIFY(!detail->text().contains(rpc_error));
        QVERIFY(!retry->isEnabled());
        client->setPrivacy(false);
        QVERIFY(detail->text().contains(rpc_error));
    } else {
        QCOMPARE(dialogs, 1); // Even an immediate repeated failure is visible.
        QVERIFY(!dialog_message.isEmpty());
    }
    QVERIFY(!client->isReady());
    retry->click();
    QVERIFY(bool(listing));
    auto success = std::move(listing);
    success(EmptyPaymasterSessionList(), {});
    QVERIFY(client->isReady());
    QVERIFY(progress->isHidden());
    QVERIFY(detail->isHidden());
    QVERIFY(detail->text().isEmpty());
    QVERIFY(form.findChild<QFrame*>("persistedPaymasterSessionsFrame")->isHidden());
    QCOMPARE(send_calls, 0);
}

void PaymasterWidgetTests::paymasterClientReleasedInputsCanBeReservedAgain()
{
    using namespace DigiDollar::Paymaster;
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    loader->registerRpcs();
    if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-reused-session-inputs");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    auto& context = *m_node.walletLoader().context();
    AddWallet(context, wallet);
    struct Cleanup {
        wallet::WalletContext& context;
        const std::shared_ptr<wallet::CWallet>& wallet;
        ~Cleanup() { RemoveWallet(context, wallet, std::nullopt); }
    } cleanup{context, wallet};
    wallet::PaymasterStore store{*wallet};
    const std::string old_id{"00000000-0000-4000-8000-000000000001"};
    const std::string new_id{"00000000-0000-4000-8000-000000000002"};
    const std::string third_id{"00000000-0000-4000-8000-000000000003"};
    const COutPoint input{uint256::ONE, 0};
    const auto now = GetTime();
    PaymentSession old_session, new_session, third_session;
    std::string error;
    QVERIFY(store.CreateOrJoinSession(old_id, uint256::ONE, FeeMode::PAYMASTER, now, old_session, error) == wallet::CreatePaymasterSessionResult::CREATED);
    QVERIFY2(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, old_id, {{input, ReservationRole::USER_DD}}, FeeMode::PAYMASTER, now, error), error.c_str());
    QVERIFY2(store.AbandonUnsignedClientSession(old_id, now + 1, error), error.c_str());
    QVERIFY(store.GetSessionByRequestId(old_id, old_session));
    QVERIFY(old_session.state == SessionState::FAILED);
    QCOMPARE(old_session.user_inputs.size(), size_t{1}); // Historical binding is retained.
    QVERIFY(store.CreateOrJoinSession(new_id, uint256::ONE, FeeMode::PAYMASTER, now + 2, new_session, error) == wallet::CreatePaymasterSessionResult::CREATED);
    QVERIFY2(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, new_id, {{input, ReservationRole::USER_DD}}, FeeMode::PAYMASTER, now + 2, error), error.c_str());
    QVERIFY(store.GetSessionByRequestId(new_id, new_session));
    QVERIFY(store.CreateOrJoinSession(third_id, uint256::ONE, FeeMode::PAYMASTER, now + 2, third_session, error) == wallet::CreatePaymasterSessionResult::CREATED);

    QString rpc_error;
    UniValue listed;
    try {
        listed = gui.walletModel->executeRpc("listdigidollarsendsessions", UniValue{UniValue::VARR});
    } catch (const UniValue& failure) {
        rpc_error = QString::fromStdString(failure.write());
    }
    QVERIFY2(rpc_error.isEmpty(), qPrintable(rpc_error));
    QCOMPARE(listed.find_value("count").getInt<int>(), 2);
    QCOMPARE(listed.find_value("sessions")[0].find_value("request_id").get_str(), new_id);
    bool live{true};
    QVERIFY2(store.ClientSessionHasLiveReservations(old_session, live, error), error.c_str());
    QVERIFY(!live);
    QVERIFY2(store.ClientSessionHasLiveReservations(new_session, live, error), error.c_str());
    QVERIFY(live);

    // A failed state alone must not excuse signed/pending or broken history.
    auto unsafe_history = old_session;
    unsafe_history.state = SessionState::INPUTS_RESERVED;
    QVERIFY(!store.ClientSessionHasLiveReservations(unsafe_history, live, error));
    unsafe_history = old_session;
    unsafe_history.pending_phase = PendingPhase::PENDING_NETWORK;
    QVERIFY2(store.ClientSessionHasLiveReservations(unsafe_history, live, error), error.c_str());
    QVERIFY(!live);
    unsafe_history = old_session;
    unsafe_history.final_txid = uint256::ONE;
    QVERIFY(!store.ClientSessionHasLiveReservations(unsafe_history, live, error));
    unsafe_history = old_session;
    unsafe_history.attempt_ids.push_back(uint256::ONE); // Missing persisted attempt.
    QVERIFY(!store.ClientSessionHasLiveReservations(unsafe_history, live, error));
    {
        LOCK(wallet->cs_wallet);
        wallet::WalletBatch batch{wallet->GetDatabase()};
        InputReservation reservation;
        QVERIFY(batch.ReadPaymasterReservation(input, reservation));
        const auto original = reservation;
        reservation.request_id = old_id; // Partial identity match is corruption.
        QVERIFY(batch.WritePaymasterReservation(reservation));
        QVERIFY(!store.ClientSessionHasLiveReservations(old_session, live, error));
        QCOMPARE(error, std::string{"PAYMASTER_RESERVATION_SESSION_CONFLICT"});
        reservation = original;
        reservation.request_id = third_id;
        reservation.session_id = third_session.session_id; // This owner never reserved the input.
        QVERIFY(batch.WritePaymasterReservation(reservation));
        QVERIFY(!store.ClientSessionHasLiveReservations(old_session, live, error));
        reservation = original;
        reservation.role = ReservationRole::USER_DGB;
        QVERIFY(batch.WritePaymasterReservation(reservation));
        QVERIFY(!store.ClientSessionHasLiveReservations(old_session, live, error));
        reservation = original;
        reservation.request_id = old_id;
        reservation.session_id = old_session.session_id;
        reservation.authorization_may_exist = true;
        QVERIFY(batch.WritePaymasterReservation(reservation));
        QVERIFY(store.ClientSessionHasLiveReservations(old_session, live, error));
        QVERIFY(live); // Failed but still owned/possibly authorized must stay protected.
        QVERIFY(batch.WritePaymasterReservation(original));
        QVERIFY(wallet->IsLockedCoin(input));
    }

    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    QStringList commands;
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        commands.push_back(QString::fromStdString(command));
        return gui.walletModel->executeRpc(command, params);
    });
    form.setWalletModel(gui.walletModel.get());
    QVERIFY(client->sessionDiscoveryReady());
    QCOMPARE(form.findChild<QComboBox*>("persistedPaymasterSessions")->count(), 2);
    QCOMPARE(commands, QStringList{"listdigidollarsendsessions"}); // Discovery never releases or resumes.
    QVERIFY(store.GetSessionByRequestId(old_id, old_session));
    QVERIFY(old_session.state == SessionState::FAILED);
    QVERIFY(store.GetSessionByRequestId(new_id, new_session));
    QVERIFY(new_session.state == SessionState::INPUTS_RESERVED);
    // A terminal owner can retain its reservations until safe-depth/recovery
    // reconciliation. This must not turn the older unsigned history into a
    // conflict or let this read-only query release the newer owner's input.
    for (const auto state : {SessionState::CONFIRMED, SessionState::CANCELED_SAFE,
                             SessionState::CONFLICTED, SessionState::FAILED}) {
        new_session.state = state;
        {
            LOCK(wallet->cs_wallet);
            QVERIFY(wallet::WalletBatch{wallet->GetDatabase()}.WritePaymasterSession(new_session));
        }
        QVERIFY2(store.ClientSessionHasLiveReservations(old_session, live, error), error.c_str());
        QVERIFY(!live);
        QVERIFY2(store.ClientSessionHasLiveReservations(new_session, live, error), error.c_str());
        QVERIFY(live);
        const auto terminal_list = gui.walletModel->executeRpc("listdigidollarsendsessions", UniValue{UniValue::VARR});
        QCOMPARE(terminal_list.find_value("count").getInt<int>(),
                 state == SessionState::CONFIRMED || state == SessionState::CANCELED_SAFE ? 1 : 2);
        UniValue options{UniValue::VOBJ};
        options.pushKV("active_only", false);
        UniValue params{UniValue::VARR};
        params.push_back(options);
        const auto history = gui.walletModel->executeRpc("listdigidollarsendsessions", params);
        QCOMPARE(history.find_value("count").getInt<int>(), 3);
        LOCK(wallet->cs_wallet);
        InputReservation retained;
        QVERIFY(wallet::WalletBatch{wallet->GetDatabase()}.ReadPaymasterReservation(input, retained));
        QCOMPARE(retained.request_id, new_id);
        QVERIFY(retained.session_id == new_session.session_id);
        QVERIFY(wallet->IsLockedCoin(input));
    }
}

void PaymasterWidgetTests::paymasterClientUncreatedRequestReturnsToCompose_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* outcome : {"input_selection", "small_change", "legacy_input_error", "provider_unreachable", "exchange_incomplete", "announcement_expiring", "request_expired", "legacy_absence", "read_failure", "unsupported_version"}) {
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
    }
}

void PaymasterWidgetTests::paymasterClientUncreatedRequestReturnsToCompose()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    loader->registerRpcs();
    if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-core-uncreated");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    auto& context = *m_node.walletLoader().context();
    AddWallet(context, wallet);
    struct Cleanup {
        wallet::WalletContext& context;
        const std::shared_ptr<wallet::CWallet>& wallet;
        ~Cleanup() { RemoveWallet(context, wallet, std::nullopt); }
    } cleanup{context, wallet};
    auto& database = wallet::GetMockableDatabase(*wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    QStringList request_ids;
    QStringList actions;
    bool last_subtract_fee{false};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) -> UniValue {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "getpaymasteroffers") {
            if (!params[1].find_value("subtract_paymaster_fee_from_amount").isTrue()) return PaymasterPublicOffers();
            auto offer = PaymasterOffer("Provider", std::string(64, 'b'), "user_paid", 2,
                323, false, QDateTime::currentSecsSinceEpoch() + 600);
            offer.pushKV("subtract_paymaster_fee_from_amount", true);
            UniValue offers{UniValue::VARR};
            offers.push_back(offer);
            return offers;
        }
        if (command == "senddigidollar") {
            if (!params[6].find_value("prepare_only").isTrue() ||
                !params[6].find_value("authorization_commitment").isNull()) {
                throw std::runtime_error("unexpected signing authority");
            }
            request_ids.push_back(QString::fromStdString(params[6].find_value("request_id").get_str()));
            last_subtract_fee = params[6].find_value("subtract_paymaster_fee_from_amount").isTrue();
            if (outcome == QLatin1String("provider_unreachable")) throw std::runtime_error("PAYMASTER_PROXY_OR_ENDPOINT_UNREACHABLE");
            if (outcome == QLatin1String("exchange_incomplete")) throw std::runtime_error("PAYMASTER_DIRECT_CONNECTION_FAILED");
            if (outcome == QLatin1String("announcement_expiring")) throw std::runtime_error("PAYMASTER_ANNOUNCEMENT_EXPIRING");
            if (outcome == QLatin1String("request_expired")) throw std::runtime_error("PAYMASTER_QUOTE_REQUEST_EXPIRED");
            if (outcome == QLatin1String("legacy_input_error")) throw std::runtime_error("Insufficient confirmed DigiDollar inputs");
            if (outcome == QLatin1String("small_change")) throw std::runtime_error("PAYMASTER_DD_INPUT_SELECTION_FAILED: Selected DD input change is below minimum DigiDollar output. Change: 1 cents, Minimum: 100 cents");
            throw std::runtime_error("PAYMASTER_DD_INPUT_SELECTION_FAILED: Insufficient confirmed DD balance");
        }
        if (command == "resolvepaymastersession") {
            actions.push_back(QString::fromStdString(params[1].get_str()));
            if (outcome == QLatin1String("legacy_absence")) throw std::runtime_error("Paymaster session not found");
            if (outcome == QLatin1String("unsupported_version")) throw std::runtime_error("PAYMASTER_UNSUPPORTED_PERSISTED_VERSION");
            if (outcome == QLatin1String("read_failure")) database.m_pass = false;
        }
        try {
            UniValue result = gui.walletModel->executeRpc(command, params);
            database.m_pass = true;
            return result;
        } catch (...) {
            database.m_pass = true;
            throw;
        }
    });
    form.setWalletModel(gui.walletModel.get());
    QVERIFY(client->isReady());
    auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
    mode->setCurrentIndex(mode->findData("paymaster"));
    auto* address = form.findChild<QLineEdit*>("addressEdit");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    const QString recipient{"RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"};
    address->setText(recipient);
    amount->setText("3.25");
    form.setAvailableDigiDollarBalanceForTesting(1000);
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    QVERIFY(client->hasCurrentPaymasterOffer());
    const auto before = database.m_records;
    client->send(recipient, 325);
    QCOMPARE(request_ids.size(), 1);
    QCOMPARE(actions, QStringList{"refresh"});
    QVERIFY(!client->isBusy());
    QVERIFY(database.m_records == before);
    QCOMPARE(address->text(), recipient);
    QCOMPARE(amount->text(), QString{"3.25"});
    const bool protected_state = outcome == QLatin1String("legacy_absence") ||
                                 outcome == QLatin1String("read_failure") ||
                                 outcome == QLatin1String("unsupported_version");
    QCOMPARE(address->isReadOnly(), protected_state);
    QCOMPARE(amount->isReadOnly(), protected_state);
    const auto notice = form.findChild<QLabel*>("paymasterTransferNotice")->text();
    if (protected_state) {
        QVERIFY(notice.contains("saved status could not be verified"));
        QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterSessionState", Qt::DirectConnection));
        QCOMPARE(actions, (QStringList{"refresh", "refresh"}));
        QCOMPARE(request_ids.size(), 1);
    } else {
        QVERIFY(notice.contains("No Paymaster transfer was created"));
        if (outcome == QLatin1String("input_selection")) QVERIFY(notice.contains("Insufficient confirmed DD balance"));
        if (outcome == QLatin1String("announcement_expiring")) QVERIFY(notice.contains("refreshed offer"));
        if (outcome == QLatin1String("request_expired")) QVERIFY(notice.contains("expired"));
        if (outcome == QLatin1String("exchange_incomplete")) {
            QVERIFY(notice.contains("admission limit"));
            QVERIFY(!notice.contains("offline"));
        }
        if (outcome == QLatin1String("input_selection") || outcome == QLatin1String("small_change")) {
            QVERIFY(!last_subtract_fee);
            if (outcome == QLatin1String("small_change")) {
                QVERIFY(notice.contains("Change: 1 cents"));
                amount->setText("3.26");
                QVERIFY(form.findChild<QLabel*>("paymasterTransferNotice")->text().isEmpty());
                amount->setText("3.25");
            }
            form.findChild<QCheckBox*>("subtractPaymasterFeeFromAmount")->setChecked(true);
            QVERIFY(form.findChild<QLabel*>("paymasterTransferNotice")->text().isEmpty());
        }
        // Verified absence releases the request, but its old offer preview is
        // invalidated. A new UUID requires a current offer, even if inputs did
        // not change while recovering from the first preparation failure.
        QVERIFY(client->m_send.view().requestId.isEmpty());
        QVERIFY(!client->hasCurrentPaymasterOffer());
        client->send(recipient, 325);
        QCOMPARE(request_ids.size(), 1);
        QCOMPARE(actions, QStringList{"refresh"});
        QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
        QVERIFY(client->hasCurrentPaymasterOffer());
        client->send(recipient, 325);
        QCOMPARE(request_ids.size(), 2);
        if (outcome == QLatin1String("input_selection") || outcome == QLatin1String("small_change")) QVERIFY(last_subtract_fee);
        QVERIFY(request_ids[0] != request_ids[1]);
        QCOMPARE(actions, (QStringList{"refresh", "refresh"}));
        QVERIFY(database.m_records == before);
    }
}

void PaymasterWidgetTests::paymasterClientCoreCancellationRoundTrip_data()
{
    QTest::addColumn<bool>("lost_reply");
    QTest::addColumn<bool>("cancel_preparation");
    QTest::newRow("reopened") << false << false;
    QTest::newRow("lost-first-reply") << true << false;
    QTest::newRow("cancel-preparation-before-first-reply") << true << true;
}

void PaymasterWidgetTests::paymasterClientCoreCancellationRoundTrip()
{
    QFETCH(bool, lost_reply);
    QFETCH(bool, cancel_preparation);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    loader->registerRpcs();
    // This suite must also run alone, without RPCNestedTests ending warmup.
    if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-core-cancel");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    auto& context = *m_node.walletLoader().context();
    AddWallet(context, wallet);
    struct Cleanup {
        wallet::WalletContext& context;
        const std::shared_ptr<wallet::CWallet>& wallet;
        ~Cleanup() { RemoveWallet(context, wallet, std::nullopt); }
    } cleanup{context, wallet};
    wallet::PaymasterStore store{*wallet};
    DigiDollar::Paymaster::PaymentSession session;
    std::string error;
    if (!lost_reply) {
        QVERIFY(store.CreateOrJoinSession("00000000-0000-4000-8000-000000000001", uint256::ONE,
                                          DigiDollar::Paymaster::FeeMode::PAYMASTER, GetTime(), session, error) == wallet::CreatePaymasterSessionResult::CREATED);
    }
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    QStringList actions;
    QString rpc_error;
    form.setDialogHandlerForTesting([](QMessageBox::Icon, const QString&, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) { return QMessageBox::Yes; });
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "getpaymasteroffers") return PaymasterPublicOffers();
        if (command == "senddigidollar") {
            if (store.CreateOrJoinSession(params[6].find_value("request_id").get_str(), uint256::ONE,
                                          DigiDollar::Paymaster::FeeMode::PAYMASTER, GetTime(), session, error) != wallet::CreatePaymasterSessionResult::CREATED) {
                throw std::runtime_error(error);
            }
            if (cancel_preparation) client->requestPaymasterPreparationCancellation();
            throw std::runtime_error("reply lost after durable request creation");
        }
        if (command == "resolvepaymastersession") actions.push_back(QString::fromStdString(params[1].get_str()));
        try {
            return gui.walletModel->executeRpc(command, params);
        } catch (const UniValue& error) {
            rpc_error = QString::fromStdString(error.write());
            throw;
        } catch (const std::exception& error) {
            rpc_error = QString::fromUtf8(error.what());
            throw;
        }
    });
    wallet->EnsureDDWallet();
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 99), 1000);
    form.setWalletModel(gui.walletModel.get());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    QVERIFY2(client->isReady(), qPrintable(rpc_error));
    if (lost_reply) {
        auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
        mode->setCurrentIndex(mode->findData("paymaster"));
        form.findChild<QLineEdit*>("amountEdit")->setText("3.25");
        QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
        QVERIFY(client->hasCurrentPaymasterOffer());
        client->send("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx", 325);
    }
    if (lost_reply) {
        if (cancel_preparation) {
            // The explicit cancellation remains pending until the first RPC
            // returns, then uses fresh Core capabilities and reads back once.
            QCOMPARE(actions, (QStringList{"refresh", "abandon_unsigned", "refresh"}));
            QVERIFY(form.findChild<QLabel*>("paymasterTransferNotice")->text().contains("No payment was sent"));
        } else {
            // An unknown/lost response triggers observation only. The durable
            // request must survive until the user explicitly cancels it.
            QCOMPARE(actions, QStringList{"refresh"});
            QVERIFY(store.GetSessionByRequestId(session.request_id, session));
            QVERIFY(session.state != DigiDollar::Paymaster::SessionState::FAILED);
            QVERIFY(QMetaObject::invokeMethod(client, "abandonUnsignedPaymasterSession", Qt::DirectConnection));
        }
    } else {
        QCOMPARE(actions, QStringList{"refresh"});
        QVERIFY(QMetaObject::invokeMethod(client, "abandonUnsignedPaymasterSession", Qt::DirectConnection));
    }
    QVERIFY(actions.contains("abandon_unsigned"));
    QVERIFY(store.GetSessionByRequestId(session.request_id, session));
    QVERIFY(session.state == DigiDollar::Paymaster::SessionState::FAILED);
    QVERIFY(!client->isBusy());
    QVERIFY(!form.findChild<QLineEdit*>("addressEdit")->isReadOnly());
    QVERIFY(form.findChild<QLabel*>("paymasterSessionState")->text().contains("canceled"));
    QVERIFY(form.findChild<QLabel*>("paymasterTransferNotice")->text().contains("provider may keep its offer reservation until expiry"));
}

void PaymasterWidgetTests::paymasterManualSubmitConfirmation_data()
{
    QTest::addColumn<QString>("decision");
    for (const char* decision : {"approve", "decline", "wallet_change", "privacy", "stale", "paused"})
        QTest::newRow(decision) << QString::fromLatin1(decision);
}

void PaymasterWidgetTests::paymasterManualSubmitConfirmation()
{
    QFETCH(QString, decision);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    int submissions{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        if (command == "processpaymastersubmits") ++submissions;
        throw std::runtime_error("test response unavailable");
        return UniValue{};
    });
    panel->setMutationSnapshotsAvailableForTesting(true, true, true);
    UniValue running;
    QVERIFY(running.read(R"({"wallet_eligible":true,"enabled":true,"ready":true,"running":true,
        "wallet_locked":false,"operation_mode":"manual","service_state":"manual","readiness_errors":[]})"));
    panel->setReadinessStatusForTesting(running);
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    for (int i = 0; i < pages->count(); ++i) pages->widget(i)->setEnabled(true);
    auto* action = panel->findChild<QPushButton*>("paymasterProcessOneSubmit");
    QVERIFY(action);
    action->setEnabled(true);
    bool reviewed{false};
    QTimer::singleShot(0, panel.get(), [&] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        QVERIFY(dialog);
        reviewed = true;
        QVERIFY(!action->isEnabled());
        if (decision == "wallet_change") panel->setWalletModel(nullptr);
        else if (decision == "privacy") panel->setPrivacy(true);
        else if (decision == "stale") panel->setMutationSnapshotsAvailableForTesting(false, false, false);
        else if (decision == "paused") {
            running.pushKV("running", false);
            panel->setReadinessStatusForTesting(running);
        }
        dialog->done(decision == "decline" ? QMessageBox::Cancel : QMessageBox::Yes);
    });
    // The injected RPC error must not open a second modal warning.
    QTimer close_error;
    connect(&close_error, &QTimer::timeout, panel.get(), [] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
            if (box->icon() == QMessageBox::Warning) box->accept();
    });
    close_error.start(5);
    action->click();
    QVERIFY(reviewed);
    QCOMPARE(submissions, decision == "approve" ? 1 : 0);
}

void PaymasterWidgetTests::paymasterOperatorConfirmationWalletBinding_data()
{
    QTest::addColumn<bool>("pause");
    QTest::addColumn<bool>("settings");
    QTest::addColumn<QString>("decision");
    QTest::addColumn<QString>("prerequisite");
    for (bool pause : {false, true}) {
        for (bool settings : {false, true}) {
            for (const char* decision : {"approve", "cancel", "wallet", "privacy"}) {
                const QString name = QString(pause ? "pause_" : "start_") + (settings ? "settings_" : "overview_") + decision;
                QTest::newRow(qPrintable(name)) << pause << settings << QString::fromLatin1(decision) << QStringLiteral("ready");
                if (!pause) {
                    for (const char* prerequisite : {"budget", "reserves", "sync", "connection"})
                        QTest::newRow(qPrintable(name + "_" + prerequisite)) << pause << settings << QString::fromLatin1(decision) << QString::fromLatin1(prerequisite);
                }
            }
        }
    }
}

void PaymasterWidgetTests::paymasterOperatorConfirmationWalletBinding()
{
    QFETCH(bool, pause);
    QFETCH(bool, settings);
    QFETCH(QString, decision);
    QFETCH(QString, prerequisite);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    QTimer::singleShot(0, [] {
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) dialog->button(QMessageBox::Yes)->click();
    });
    panel->findChild<QPushButton*>("paymasterChooseExpertSetup")->click();
    QStringList mutations;
    std::vector<UniValue> stop_params;
    bool waiting_notice{false};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "stoppaymaster") {
            mutations << "stop";
            stop_params.push_back(params);
        }
        if (command == "setpaymasterenabled") {
            if (!params[0].isTrue()) throw std::runtime_error("Start must enable saved settings");
            mutations << "enable";
        }
        if (command == "startpaymaster") {
            if (!params[0].find_value("wait_for_readiness").isTrue()) throw std::runtime_error("Start must retain readiness checks");
            mutations << "start";
        }
        UniValue result{UniValue::VOBJ};
        result.pushKV("enabled", true);
        result.pushKV("running", false);
        if (command == "startpaymaster" && prerequisite != "ready") {
            result.pushKV("ready", false);
            result.pushKV("start_requested", true);
            result.pushKV("operation_mode", "automatic");
            result.pushKV("service_state", "waiting_for_readiness");
            QTimer::singleShot(0, panel.get(), [&] {
                auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                QVERIFY(dialog);
                const auto icon = dialog->icon();
                const auto text = dialog->text();
                waiting_notice = true;
                dialog->accept();
                QCOMPARE(icon, QMessageBox::Information);
                QVERIFY(text.contains("accepted the start request"));
                QVERIFY(text.contains("Pause or Stop cancels"));
            });
        }
        return result;
    });
    UniValue snapshot;
    QVERIFY(snapshot.read(R"({"schema_version":1,"unlocked_until":0,"provider":{"running":false,"ready":true,"wallet_locked":false,"service_state":"stopped","transport":{"listener_ready":true},"backup_status":{"required":false}},"diagnostics":[{"code":"PAYMASTER_LOCAL_READY","state":"ready","action":"start","area":"service"}]})"));
    if (settings) {
        auto provider = snapshot.find_value("provider");
        provider.pushKV("provider_id", std::string(64, 'a'));
        snapshot.pushKV("provider", provider);
    }
    if (pause) {
        auto provider = snapshot.find_value("provider");
        provider.pushKV("running", true);
        provider.pushKV("enabled", true);
        provider.pushKV("autostart", true);
        provider.pushKV("service_state", "active");
        snapshot.pushKV("provider", provider);
    }
    if (prerequisite != "ready") {
        auto provider = snapshot.find_value("provider");
        provider.pushKV("provider_id", std::string(64, 'a'));
        provider.pushKV("enabled", false);
        provider.pushKV("start_requested", false);
        provider.pushKV("autostart", false);
        provider.pushKV("ready", false);
        provider.pushKV("settings_present", true);
        UniValue policy{UniValue::VOBJ};
        policy.pushKV("maximum_network_fee_dgb_satoshis", 50000000);
        provider.pushKV("policy", policy);
        UniValue errors{UniValue::VARR};
        errors.push_back(prerequisite == "budget" ? "PAYMASTER_SAFETY_LIMIT_EXHAUSTED" :
            prerequisite == "reserves" ? "PAYMASTER_OPERATIONAL_SLOT_MISSING" :
            prerequisite == "sync" ? "PAYMASTER_PROVIDER_SYNCING" : "PAYMASTER_REQUIRES_TXINDEX");
        errors.push_back("PAYMASTER_PROVIDER_NOT_ENABLED");
        provider.pushKV("readiness_errors", errors);
        snapshot.pushKV("provider", provider);
        snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
    }
    panel->setOperatorStatusForTesting(snapshot);
    auto* action = panel->findChild<QPushButton*>(settings
        ? (pause ? "paymasterLifecyclePause" : "paymasterLifecycleStart")
        : (pause ? "paymasterOperatorPause" : prerequisite == "ready" ? "paymasterOperatorNextAction" : "paymasterOperatorStart"));
    QVERIFY(action && action->isEnabled());
    bool reviewed{false};
    QTimer::singleShot(0, panel.get(), [&] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!dialog) return;
        reviewed = true;
        // Reentrant clicks must not create a second operation/dialog.
        QVERIFY(!action->isEnabled());
        if (decision == "wallet") panel->setWalletModel(nullptr);
        if (decision == "privacy") panel->setPrivacy(true);
        dialog->done(decision == "cancel" ? QMessageBox::Cancel : QMessageBox::Yes);
    });
    action->click();
    QVERIFY(reviewed);
    if (decision != "approve")
        QVERIFY(mutations.isEmpty());
    else if (pause) {
        QCOMPARE(mutations, QStringList{"stop"});
        QVERIFY(stop_params.front()[0].find_value("persistent").isTrue());
        QVERIFY(stop_params.front()[0].find_value("pause_setup").isTrue());
    } else
        QCOMPARE(mutations, QStringList({"enable", "start"}));
    QCOMPARE(waiting_notice, !pause && decision == "approve" && prerequisite != "ready");
}

void PaymasterWidgetTests::paymasterClientMutationDialogWalletBinding_data()
{
    QTest::addColumn<QString>("action");
    for (const char* action : {"cancel", "recover", "limits"})
        QTest::newRow(action) << QString::fromLatin1(action);
}

void PaymasterWidgetTests::paymasterClientMutationDialogWalletBinding()
{
    QFETCH(QString, action);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-client-dialog-switch");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    int mutations{0};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command != "resolvepaymastersession" || params[1].get_str() != "refresh") ++mutations;
        return action == QLatin1String("recover") ? PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED") : PaymasterSessionView("INPUTS_RESERVED", "none", "CANDIDATE");
    });
    form.setWalletModel(gui.walletModel.get());
    bool reviewed{false};
    const auto switch_wallet = [&] {
        reviewed = true;
        form.setWalletModel(nullptr);
        form.setWalletModel(gui.walletModel.get());
    };
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        switch_wallet();
        return QMessageBox::Yes;
    });
    if (action == QLatin1String("limits")) {
        QTimer::singleShot(0, &form, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog) return;
            switch_wallet();
            dialog->accept();
        });
        QVERIFY(QMetaObject::invokeMethod(client, "configureClientSafetyPolicy", Qt::DirectConnection));
    } else {
        client->setPaymasterSessionForTesting(action == QLatin1String("recover") ? "PENDING_PROVIDER" : "INPUTS_RESERVED", action == QLatin1String("recover") ? "user_psbt" : "none", true,
                                              "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx", 3.25, action == QLatin1String("recover") ? "USER_SIGNED" : "CANDIDATE");
        QVERIFY(QMetaObject::invokeMethod(client, action == QLatin1String("recover") ? "recoverPaymasterSessionToSelf" : "abandonUnsignedPaymasterSession", Qt::DirectConnection));
    }
    QVERIFY(reviewed);
    QCOMPARE(mutations, 0);
    QVERIFY(!client->isBusy());
    QCOMPARE(form.findChild<QLabel*>("paymasterSessionState")->text(), QStringLiteral("No active session"));
}

void PaymasterWidgetTests::paymasterClientLiveRecoveryProgresses_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* value : {"authorized", "cancel_review", "rpc_error", "stop", "wallet_close", "unknown_phase", "original_confirmed"})
        QTest::newRow(value) << QString::fromLatin1(value);
}

void PaymasterWidgetTests::paymasterClientLiveRecoveryProgresses()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-recovery-progress");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    int reviews{0};
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString& title, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        if (title == QStringLiteral("Confirm exact Paymaster recovery authorization")) {
            ++reviews;
            return outcome == QLatin1String("authorized") ? QMessageBox::Yes : QMessageBox::Cancel;
        }
        return QMessageBox::Yes;
    });
    std::vector<UniValue> recoveries;
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command != "resolvepaymastersession") throw std::runtime_error("unexpected recovery RPC");
        if (params[1].get_str() == "refresh") return PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
        if (params[1].get_str() != "cancel_to_self") throw std::runtime_error("unexpected recovery action");
        recoveries.push_back(params);
        if (outcome == QLatin1String("original_confirmed")) {
            auto result = PaymasterSessionView("CONFIRMED", "final_transaction", "MEMPOOL");
            result.pushKV("result_status", UniValue{UniValue::VNULL});
            result.pushKV("result_sequence", UniValue{UniValue::VNULL});
            return result;
        }
        const auto phase = recoveries.size();
        if (phase == 2 && outcome == QLatin1String("rpc_error")) throw std::runtime_error("recovery transport failed");
        auto result = PaymasterSessionView("PENDING_PROVIDER", "alternative_recovery", "USER_SIGNED");
        auto recovery = result.find_value("recovery");
        recovery.pushKV("phase", outcome == QLatin1String("unknown_phase") ? "future_phase" : phase == 1 ? "capacity_pending" :
                                                                                          phase == 2     ? "request_ready" :
                                                                                          phase == 3     ? "response_validated" :
                                                                                          phase == 4     ? "user_signed" :
                                                                                                           "final_committed");
        if (phase >= 3) {
            for (const char* key : {"recovery_provider_id", "offer_id", "policy_hash", "original_commit_key", "original_template_commitment", "authorization_commitment"})
                recovery.pushKV(key, std::string(64, 'c'));
            recovery.pushKV("privacy_profile", "standard");
            recovery.pushKV("maximum_service_fee_cents", 100);
            recovery.pushKV("service_fee_cents", 2);
            recovery.pushKV("network_fee_satoshis", 1000);
            recovery.pushKV("authorization_accepted", phase >= 4);
            UniValue outputs{UniValue::VARR}, output{UniValue::VOBJ};
            output.pushKV("script_pub_key", "51");
            output.pushKV("amount_cents", 325);
            outputs.push_back(output);
            recovery.pushKV("wallet_returns", outputs);
        }
        result.pushKV("recovery", recovery);
        if (phase >= 5) result.pushKV("broadcast", true);
        return result;
    });
    form.setWalletModel(gui.walletModel.get());
    client->setPaymasterSessionForTesting("PENDING_PROVIDER", "user_psbt", true, "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx", 3.25, "USER_SIGNED");
    QVERIFY(QMetaObject::invokeMethod(client, "recoverPaymasterSessionToSelf", Qt::DirectConnection));
    QCOMPARE(recoveries.size(), size_t{1});
    const auto poll = [&] { return QMetaObject::invokeMethod(client, "pollPaymasterSession", Qt::DirectConnection); };
    if (outcome == QLatin1String("original_confirmed")) {
        QCOMPARE(form.findChild<QLabel*>("paymasterSessionState")->text(), QStringLiteral("Original payment confirmed"));
        QCOMPARE(reviews, 0);
        QVERIFY(poll());
        QCOMPARE(recoveries.size(), size_t{1});
        return;
    }
    if (outcome == QLatin1String("stop") || outcome == QLatin1String("wallet_close") || outcome == QLatin1String("unknown_phase")) {
        if (outcome == QLatin1String("stop")) QVERIFY(QMetaObject::invokeMethod(client, "cancelPaymasterQuote", Qt::DirectConnection));
        if (outcome == QLatin1String("wallet_close")) form.setWalletModel(nullptr);
        QVERIFY(poll());
        QCOMPARE(recoveries.size(), size_t{1});
        QCOMPARE(reviews, 0);
        return;
    }
    QVERIFY(!form.findChild<QPushButton*>("paymasterSessionPrimaryAction")->isEnabled());
    QVERIFY(poll());
    QCOMPARE(recoveries.size(), size_t{2});
    if (outcome == QLatin1String("rpc_error")) {
        QVERIFY(poll());
        QCOMPARE(recoveries.size(), size_t{2});
        return;
    }
    QVERIFY(poll());
    QCOMPARE(reviews, 1);
    for (size_t i = 0; i < 3; ++i) {
        QCOMPARE(recoveries[i].write(), recoveries[0].write());
        QVERIFY(recoveries[i][2].find_value("prepare_only").isTrue());
        QVERIFY(recoveries[i][2].find_value("recovery_authorization_commitment").isNull());
    }
    if (outcome == QLatin1String("cancel_review")) {
        QVERIFY(poll());
        QCOMPARE(recoveries.size(), size_t{3});
        return;
    }
    QCOMPARE(recoveries.size(), size_t{4});
    QCOMPARE(recoveries[3][2].find_value("recovery_authorization_commitment").get_str(), std::string(64, 'c'));
    QVERIFY(poll());
    QCOMPARE(recoveries.size(), size_t{5});
    QCOMPARE(recoveries[3].write(), recoveries[4].write());
    QVERIFY(poll());
    QCOMPARE(recoveries.size(), size_t{5});
}

void PaymasterWidgetTests::paymasterClientRecoveryErrorKeepsObserving_data()
{
    QTest::addColumn<QString>("failure_stage");
    for (const char* stage : {"before_signature", "user_signed", "final_committed", "broadcast", "unknown_disposition"})
        QTest::newRow(stage) << QString::fromLatin1(stage);
}

void PaymasterWidgetTests::paymasterClientRecoveryErrorKeepsObserving()
{
    QFETCH(QString, failure_stage);
    const bool before_signature = failure_stage == QLatin1String("before_signature");
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-recovery-uncertain");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    int reviews{0}, recipient_notices{0}, recovery_notices{0};
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString& title, const QString&,
                                      QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        if (title == QStringLiteral("Confirm exact Paymaster recovery authorization")) ++reviews;
        if (title == QStringLiteral("Transfer Broadcast")) ++recipient_notices;
        if (title == QStringLiteral("Paymaster recovery confirmed")) ++recovery_notices;
        return QMessageBox::Yes;
    });
    const QString request_id = QStringLiteral("00000000-0000-4000-8000-000000000001");
    int recovery_calls{0}, observations_after_error{0};
    bool failed{false}, exact_request{true}, authorized{false};
    const auto recovery_snapshot = [&](const std::string& phase, bool confirmed) {
        auto result = PaymasterSessionView(confirmed ? "CANCELED_SAFE" : "PENDING_PROVIDER", "alternative_recovery", "USER_SIGNED");
        auto recovery = result.find_value("recovery");
        recovery.pushKV("phase", confirmed ? "final_committed" : phase);
        if (phase != "capacity_pending" && phase != "request_ready") {
            for (const char* key : {"recovery_provider_id", "offer_id", "policy_hash", "original_commit_key", "original_template_commitment", "authorization_commitment"})
                recovery.pushKV(key, std::string(64, 'c'));
            recovery.pushKV("privacy_profile", "standard");
            recovery.pushKV("maximum_service_fee_cents", 100);
            recovery.pushKV("service_fee_cents", 2);
            recovery.pushKV("network_fee_satoshis", 1000);
            recovery.pushKV("authorization_accepted", authorized);
            UniValue outputs{UniValue::VARR}, output{UniValue::VOBJ};
            output.pushKV("script_pub_key", "51");
            output.pushKV("amount_cents", 325);
            outputs.push_back(output);
            recovery.pushKV("wallet_returns", outputs);
        }
        result.pushKV("recovery", recovery);
        if (confirmed) {
            auto session = result.find_value("session");
            session.pushKV("recovery_txid", std::string(64, 'd'));
            UniValue payment_view{UniValue::VOBJ}, observation{UniValue::VOBJ};
            observation.pushKV("details_available", true);
            observation.pushKV("observation_available", true);
            observation.pushKV("confirmations", 1);
            observation.pushKV("txid", std::string(64, 'd'));
            payment_view.pushKV("recovery", observation);
            session.pushKV("payment_view", payment_view);
            result.pushKV("session", session);
            UniValue actions{UniValue::VARR}; actions.push_back("refresh");
            result.pushKV("allowed_actions", actions);
        }
        return result;
    };
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command != "resolvepaymastersession") throw std::runtime_error("recovery observation must not send a new payment");
        exact_request &= QString::fromStdString(params[0].find_value("request_id").get_str()) == request_id;
        if (params[1].get_str() == "refresh") {
            if (!failed) return PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
            ++observations_after_error;
            if (observations_after_error == 1) throw ProviderApplicationError("PAYMASTER_RECOVERY_DATABASE_READ");
            if (before_signature) {
                if (observations_after_error == 2) return recovery_snapshot("request_ready", false);
                return PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
            }
            return recovery_snapshot(failure_stage == QLatin1String("user_signed") ? "user_signed" : "final_committed",
                                     observations_after_error >= 3);
        }
        if (failed || params[1].get_str() != "cancel_to_self") throw std::runtime_error("uncertain recovery must only be observed");
        ++recovery_calls;
        if (before_signature && recovery_calls == 2) {
            failed = true;
            throw ProviderApplicationError("PAYMASTER_DIRECT_CONNECTION_FAILED");
        }
        if (recovery_calls < 3) return recovery_snapshot(recovery_calls == 1 ? "capacity_pending" : "request_ready", false);
        if (recovery_calls == 3) return recovery_snapshot("response_validated", false);
        authorized = params[2].find_value("recovery_authorization_commitment").get_str() == std::string(64, 'c');
        if (!authorized) throw std::runtime_error("missing exact recovery approval");
        if (failure_stage == QLatin1String("broadcast") && recovery_calls == 4) return recovery_snapshot("user_signed", false);
        failed = true; // Core retained a signature/final or broadcast before losing its result.
        auto error = ProviderApplicationError("PAYMASTER_RECOVERY_FINAL_STATE_RELOAD_FAILED",
            failure_stage == QLatin1String("unknown_disposition") ? "future_disposition" : "reconcile");
        error.pushKV("message", "Localized diagnostic without the stable code");
        throw error;
    });
    form.setWalletModel(gui.walletModel.get());
    client->setPaymasterSessionForTesting("PENDING_PROVIDER", "user_psbt", true,
        "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx", 3.25, "USER_SIGNED");
    QVERIFY(QMetaObject::invokeMethod(client, "recoverPaymasterSessionToSelf", Qt::DirectConnection));
    for (int step = 0; step < 4 && !failed; ++step) client->pollPaymasterSession();
    QVERIFY(failed);
    QCOMPARE(authorized, !before_signature);
    const int expected_reviews = before_signature ? 0 : 1;
    QCOMPARE(reviews, expected_reviews);
    auto* timer = client->findChild<QTimer*>("paymasterSessionPollTimer");
    QVERIFY(timer && timer->isActive());
    QVERIFY(form.findChild<QLabel*>("paymasterSessionState")->text().contains(before_signature
        ? QStringLiteral("PAYMASTER_DIRECT_CONNECTION_FAILED")
        : QStringLiteral("PAYMASTER_RECOVERY_FINAL_STATE_RELOAD_FAILED")));
    auto* notice = form.findChild<QLabel*>("paymasterTransferNotice");
    QVERIFY(notice && notice->text().contains("may already be signed or submitted"));
    QVERIFY(!client->m_send.view().observationAvailable);
    QVERIFY(!client->m_send.view().allowedActionsKnown);
    QVERIFY(client->m_send.view().recoveryAuthorizationCommitment.isEmpty());
    QVERIFY(!client->m_send.view().recoveryActive);
    const int mutations = recovery_calls;
    client->pollPaymasterSession();
    QVERIFY(notice->text().contains("Status is temporarily unavailable"));
    client->pollPaymasterSession();
    QVERIFY(notice->text().isEmpty());
    client->pollPaymasterSession();
    QCOMPARE(observations_after_error, 3);
    QCOMPARE(recovery_calls, mutations);
    QCOMPARE(reviews, expected_reviews);
    QCOMPARE(recipient_notices, 0);
    QCOMPARE(recovery_notices, before_signature ? 0 : 1);
    QVERIFY(exact_request);
    QCOMPARE(client->m_send.view().requestId, request_id);
    if (before_signature) {
        QCOMPARE(client->m_send.view().artifact, QStringLiteral("user_psbt"));
        QCOMPARE(client->m_send.view().confirmationState, QStringLiteral("unconfirmed"));
        QVERIFY(client->m_send.allows(QStringLiteral("cancel_to_self")));
        QVERIFY(!client->m_send.view().recoveryActive);
        return;
    }
    QCOMPARE(client->m_send.view().confirmationState, QStringLiteral("recovery_confirmed"));
    QVERIFY(!timer->isActive());
    client->pollPaymasterSession();
    QCOMPARE(recovery_calls, mutations);
    QCOMPARE(recovery_notices, 1);
}

void PaymasterWidgetTests::paymasterClientOfflineProviderCancelsBeforeSwitch()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-paymaster-offline-provider");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    QStringList actions;
    bool recovery_prepare_only{false}, confirmed{false}, has_return{false}, exact_request{true};
    CMutableTransaction return_tx;
    return_tx.vin.emplace_back(COutPoint{uint256S(std::string(64, 'e')), 0});
    return_tx.vin[0].scriptWitness.stack = {{1}};
    return_tx.vout.emplace_back(0, CScript{} << OP_FALSE);
    return_tx.vout.emplace_back(0, CScript{} << OP_TRUE);
    const auto return_txid = return_tx.GetHash().GetHex();
    int recovery_reviews{0};
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString& title, const QString&,
                                      QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        if (title == QStringLiteral("Confirm exact Paymaster recovery authorization")) ++recovery_reviews;
        return QMessageBox::Yes;
    });
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") {
            UniValue offers{UniValue::VARR};
            const auto deadline = QDateTime::currentSecsSinceEpoch() + 120;
            offers.push_back(PaymasterOffer("Original provider", std::string(64, 'b'), "user_paid", 2, 325, true, deadline));
            offers.push_back(PaymasterOffer("Other provider", std::string(64, 'a'), "user_paid", 2, 325, true, deadline));
            return offers;
        }
        if (command != "resolvepaymastersession") throw std::runtime_error("unexpected Paymaster RPC");
        exact_request &= params[0].find_value("request_id").get_str() == "00000000-0000-4000-8000-000000000001";
        const QString action = QString::fromStdString(params[1].get_str());
        actions.push_back(action);
        if (action == QLatin1String("refresh")) {
            if (!confirmed) return PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
            auto result = PaymasterConfirmationObservation(/*recovery=*/true, /*confirmed=*/true);
            if (!has_return) return result;
            auto session = result.find_value("session");
            session.pushKV("recovery_txid", return_txid);
            auto view = session.find_value("payment_view");
            auto observation = view.find_value("recovery");
            observation.pushKV("txid", return_txid);
            view.pushKV("recovery", observation);
            session.pushKV("payment_view", view);
            result.pushKV("session", session);
            auto recovery = result.find_value("recovery");
            recovery.pushKV("raw_transaction", EncodeHexTx(CTransaction{return_tx}));
            UniValue returned{UniValue::VOBJ};
            returned.pushKV("script_pub_key", "51");
            returned.pushKV("amount_cents", 500);
            UniValue returns{UniValue::VARR};
            returns.push_back(returned);
            recovery.pushKV("wallet_returns", returns);
            result.pushKV("recovery", recovery);
            return result;
        }
        if (action == QLatin1String("cancel_to_self")) {
            recovery_prepare_only = params[2].find_value("prepare_only").isTrue() &&
                params[2].find_value("recovery_authorization_commitment").isNull();
            throw ProviderApplicationError("PAYMASTER_NO_ELIGIBLE_RECOVERY_PROVIDER");
        }
        throw std::runtime_error("unexpected Paymaster action");
    });
    form.setWalletModel(gui.walletModel.get());
    client->setPaymasterSessionForTesting("PENDING_PROVIDER", "user_psbt", true, recipient, 3.25, "USER_SIGNED",
        "USER_SIGNATURE_SENT", {"refresh", "retry_same", "cancel_to_self"}, true);
    auto* cancel = form.findChild<QPushButton*>("recoverPaymasterSession");
    auto* primary = form.findChild<QPushButton*>("paymasterSessionPrimaryAction");
    auto* address = form.findChild<QLineEdit*>("addressEdit");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    QVERIFY(cancel && primary && address && amount);
    QCOMPARE(cancel->parentWidget(), form.findChild<QFrame*>("paymasterSessionFrame"));
    QCOMPARE(cancel->text(), QStringLiteral("Cancel payment…"));
    QVERIFY(!cancel->isHidden());
    cancel->click();
    QVERIFY(recovery_prepare_only);
    QCOMPARE(recovery_reviews, 0);
    QVERIFY(form.findChild<QLabel*>("paymasterTransferNotice")->text().contains("different eligible Paymaster"));
    QVERIFY(!client->m_send.view().observationAvailable);
    QVERIFY(address->isReadOnly());
    QCOMPARE(primary->text(), QStringLiteral("Check current status"));

    client->pollPaymasterSession();
    QVERIFY(address->isReadOnly());
    QVERIFY(!client->m_send.view().requestId.isEmpty());
    QCOMPARE(actions, QStringList({"refresh", "cancel_to_self", "refresh"}));

    confirmed = true;
    client->pollPaymasterSession();
    QCOMPARE(primary->text(), QStringLiteral("Check current status"));
    QVERIFY(address->isReadOnly());
    has_return = true;
    primary->click();
    QCOMPARE(primary->text(), QStringLiteral("Choose another Paymaster"));
    primary->click();
    QTRY_VERIFY(client->m_send.view().requestId.isEmpty());
    QVERIFY(!address->isReadOnly());
    QVERIFY(!amount->isReadOnly());
    QCOMPARE(address->text(), recipient);
    QCOMPARE(amount->text(), QStringLiteral("3.25"));
    QCOMPARE(actions, QStringList({"refresh", "cancel_to_self", "refresh", "refresh", "refresh", "refresh"}));
    QVERIFY(exact_request);
    QVERIFY(client->usesRecoveryReturnInputs());
    form.setSelectedDigiDollarInputsForTesting({COutPoint{uint256S(std::string(64, 'c')), 0}});
    form.setAvailableDigiDollarBalanceForTesting(600);
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    auto* offer_table = form.findChild<QTableWidget*>("paymasterOffers");
    QVERIFY(offer_table);
    QCOMPARE(offer_table->rowCount(), 1);
    const auto replacement = client->buildPaymasterSendParams(recipient, 325);
    QCOMPARE(replacement[4].size(), size_t{1});
    QCOMPARE(replacement[4][0].find_value("txid").get_str(), return_txid);
    QCOMPARE(replacement[4][0].find_value("vout").getInt<int>(), 1);
    QCOMPARE(replacement[6].find_value("preferred_provider_id").get_str(), std::string(64, 'a'));
    QCOMPARE(replacement[6].find_value("maximum_provider_attempts").getInt<int>(), 1);
}

void PaymasterWidgetTests::paymasterClientAutomaticDgbRequiresExplicitSelection()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-auto-explicit-dgb");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    QString request_id;
    int preparations{0}, observations{0}, warnings{0};
    bool prepare_only{false};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "senddigidollar") {
            ++preparations;
            request_id = QString::fromStdString(params[6].find_value("request_id").get_str());
            prepare_only = params[6].find_value("prepare_only").isTrue() &&
                params[6].find_value("fee_mode").get_str() == "auto" &&
                params[6].find_value("authorization_commitment").isNull();
            throw ProviderApplicationError("PAYMASTER_AUTO_DIRECT_REQUIRES_EXPLICIT_DGB", "retry_before_execution", RPC_INVALID_PARAMETER);
        }
        if (command == "resolvepaymastersession" && params[1].get_str() == "refresh" &&
            QString::fromStdString(params[0].find_value("request_id").get_str()) == request_id) {
            ++observations;
            throw MissingPaymasterSessionError();
        }
        throw std::runtime_error("Automatic funding check must not mutate a payment");
    });
    form.setDialogHandlerForTesting([&](QMessageBox::Icon icon, const QString&, const QString&,
                                      QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        if (icon == QMessageBox::Warning) ++warnings;
        return QMessageBox::Cancel;
    });
    form.setWalletModel(gui.walletModel.get());
    gui.walletModel->pollBalanceChanged();
    QTRY_VERIFY(gui.walletModel->getSpendableDGBBalance() && *gui.walletModel->getSpendableDGBBalance() > 0);
    auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
    auto* address = form.findChild<QLineEdit*>("addressEdit");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    mode->setCurrentIndex(mode->findData(QStringLiteral("auto")));
    address->setText(recipient);
    amount->setText(QStringLiteral("3.25"));
    form.setAvailableDigiDollarBalanceForTesting(1000);
    bool reviewed{false};
    QTimer::singleShot(0, &form, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (dialog && dialog->objectName() == QLatin1String("digiDollarSendConfirmation")) {
            reviewed = true;
            dialog->done(QMessageBox::Yes);
        }
    });
    client->send(recipient, 325);
    QVERIFY(reviewed);
    QVERIFY(prepare_only);
    QCOMPARE(preparations, 1);
    QCOMPARE(observations, 1);
    QCOMPARE(warnings, 0);
    QCOMPARE(mode->currentData().toString(), QStringLiteral("auto"));
    QVERIFY(client->m_send.view().requestId.isEmpty());
    QCOMPARE(address->text(), recipient);
    QCOMPARE(amount->text(), QStringLiteral("3.25"));
    QVERIFY(form.findChild<QLabel*>("paymasterTransferNotice")->text().contains("Choose Own DGB explicitly"));
    client->pollPaymasterSession();
    QCOMPARE(preparations, 1);
    mode->setCurrentIndex(mode->findData(QStringLiteral("dgb")));
    QVERIFY(!client->paymasterModeSelected());
    QCOMPARE(preparations, 1); // Selecting a fee method is not approval to send.
}

void PaymasterWidgetTests::paymasterFinanceRetainsUnresolvedMaintenance()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto finance = FinanceTestSnapshot();
    auto capital = finance.find_value("pool_capital");
    capital.pushKV("pending_maintenance_transactions", 1);
    finance.pushKV("pool_capital", capital);
    int mutations{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasterfinancestatus") {
            auto result = finance;
            result.pushKV("period", params[0].find_value("period"));
            return result;
        }
        ++mutations;
        throw std::runtime_error("accounting presentation must not mutate reserves");
    });
    panel->refreshStatus();
    auto* overview = panel->findChild<QLabel*>("paymasterCapital_maintenance_pending");
    QVERIFY(overview && overview->text().contains("Open maintenance tasks: 1"));
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* page = panel->findChild<QWidget*>("paymasterFinancesPage");
    QVERIFY(pages && page);
    SelectPaymasterPage(pages, page);
    auto* refresh = panel->findChild<QPushButton*>("paymasterFinanceRefresh");
    QVERIFY(refresh);
    refresh->click();
    auto* pending = panel->findChild<QLabel*>("paymasterFinancePendingMaintenance");
    QVERIFY(pending && pending->text().contains("Reserve operations awaiting resolution: 1"));
    QVERIFY(!pending->text().contains("No reserve transaction"));
    QVERIFY(pending->toolTip().contains("may still confirm"));
    QCOMPARE(mutations, 0);
}

void PaymasterWidgetTests::paymasterClientReviewCancellation_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* outcome : {"canceled", "already_closed", "lost_reply", "refused", "signed_elsewhere", "malformed_cancellation", "malformed_review", "expired_review", "countdown", "countdown_light", "countdown_large", "late_accept", "countdown_wallet_switch", "countdown_privacy", "expired_lost_reply", "expired_signed", "expired_denied", "expired_refused", "expired_status_error", "expiry_rpc_error"}) {
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
    }
}

void PaymasterWidgetTests::paymasterClientReviewCancellation()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-review-cancel");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    auto* address = form.findChild<QLineEdit*>("addressEdit");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    const QString recipient{"RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"};
    QString request_id;
    QStringList requests;
    QStringList actions;
    int reviews{0};
    int warnings{0};
    bool closed{false};
    bool dialog_seen{false};
    int first_remaining{-1};
    int last_remaining{-1};
    const bool native_dialog = outcome.startsWith("countdown");
    const bool auto_expiry = outcome.startsWith("expired_") || outcome.startsWith("countdown") || outcome == "late_accept" || outcome == "expiry_rpc_error";
    form.setDialogHandlerForTesting([&](QMessageBox::Icon icon, const QString& title, const QString& message,
                                        QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        if (icon == QMessageBox::Question) {
            if (title != QStringLiteral("Confirm exact Paymaster authorization") || !message.contains("Cancel closes this unsigned request")) {
                ++warnings; // No second confirmation and no unlock/signing dialog.
            }
            ++reviews;
            if (outcome == "late_accept") {
                QTest::qWait(2100);
                return QMessageBox::Yes;
            }
            return QMessageBox::Cancel;
        }
        ++warnings;
        return QMessageBox::Ok;
    });
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "getpaymasteroffers") return PaymasterPublicOffers();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "senddigidollar") {
            if (!params[6].find_value("prepare_only").isTrue() || !params[6].find_value("authorization_commitment").isNull())
                throw std::runtime_error("Cancellation must never authorize payment");
            request_id = QString::fromStdString(params[6].find_value("request_id").get_str());
            requests.push_back(request_id);
            closed = false;
            auto result = PaymasterAuthorizationResult(true, std::string(64, 'c'), "AWAITING_USER_SIGNATURE", "none");
            result.pushKV("request_id", request_id.toStdString());
            if (outcome == QLatin1String("malformed_review")) result.pushKV("user_total_cents", UniValue{});
            if (outcome.startsWith("expired_")) result.pushKV("expires_at", QDateTime::currentSecsSinceEpoch() - 1);
            if (native_dialog || outcome == "late_accept") result.pushKV("expires_at", QDateTime::currentSecsSinceEpoch() + 2);
            if (outcome == "expiry_rpc_error") throw std::runtime_error("PAYMASTER_CLIENT_AUTHORIZATION_EXPIRED");
            return result;
        }
        if (command != "resolvepaymastersession" || params[0].find_value("request_id").get_str() != request_id.toStdString())
            throw std::runtime_error("Unexpected RPC or different request");
        const QString action = QString::fromStdString(params[1].get_str());
        actions.push_back(action);
        if (action == QLatin1String("abandon_unsigned")) {
            if (outcome == QLatin1String("refused") || outcome == "expired_refused") throw std::runtime_error("Cancellation refused");
            closed = true;
            if (outcome == QLatin1String("lost_reply") || outcome == "expired_lost_reply") throw std::runtime_error("Cancellation response lost");
        }
        if (outcome == "expired_status_error") throw std::runtime_error("Status unavailable");
        auto result = PaymasterSessionView("AWAITING_USER_SIGNATURE", "none", "QUOTED");
        if (outcome == QLatin1String("signed_elsewhere") || outcome == "expired_signed") result = PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
        if (closed || outcome == QLatin1String("already_closed")) {
            result = PaymasterSessionView("FAILED", "none", "REJECTED");
            result.pushKV("requires_attention", false);
            result.pushKV("unsigned_closed", true);
            if (outcome == QLatin1String("malformed_cancellation")) result.pushKV("requires_attention", UniValue{});
        }
        if (outcome == "expired_denied") {
            UniValue allowed{UniValue::VARR};
            allowed.push_back("refresh");
            result.pushKV("allowed_actions", allowed);
        }
        auto session = result.find_value("session");
        session.pushKV("request_id", request_id.toStdString());
        result.pushKV("session", session);
        return result;
    });
    wallet->EnsureDDWallet();
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 99), 1000);
    form.setWalletModel(gui.walletModel.get());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    form.findChild<QRadioButton*>("feeFundingPaymaster")->setChecked(true);
    address->setText(recipient);
    amount->setText("3.25");
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    QVERIFY(client->hasCurrentPaymasterOffer());
    QTimer observer;
    QTimer watchdog;
    watchdog.setSingleShot(true);
    if (native_dialog) {
        QFile css(outcome == "countdown_light" ? ":/css/light" : ":/css/dark");
        QVERIFY(css.open(QIODevice::ReadOnly));
        const QString larger_font = outcome == "countdown_large"
            ? QStringLiteral("\nQMessageBox QLabel, QMessageBox QPushButton { font-size: 16pt; }") : QString{};
        form.setStyleSheet(QString::fromUtf8(css.readAll()) + larger_font);
        if (outcome == "countdown_large") {
            QFont font = form.font();
            font.setPointSize(16);
            form.setFont(font);
        }
        form.setDialogHandlerForTesting({});
        observer.setInterval(50);
        connect(&observer, &QTimer::timeout, &form, [&] {
            auto* dialog = form.findChild<QMessageBox*>("paymasterOfferReviewDialog");
            if (!dialog || !dialog->isVisible()) return;
            if (!dialog_seen) {
                if (outcome == "countdown_large") {
                    auto* label = dialog->findChild<QLabel*>("qt_msgbox_label");
                    QVERIFY(label && label->font().pointSize() >= 16);
                }
                const QString capture_dir = qEnvironmentVariable("DIGIBYTE_QT_TEST_CAPTURE_DIR");
                if (!capture_dir.isEmpty()) dialog->grab().save(capture_dir + "/offer-" + outcome + ".png");
                QVERIFY(dialog->button(QMessageBox::Yes)->isEnabled());
                QVERIFY(!dialog->text().contains("Technical authorization commitment"));
                QVERIFY(dialog->detailedText().contains("Technical authorization commitment"));
            }
            dialog_seen = true;
            const int seconds = dialog->informativeText().section(':', 1).trimmed().section(' ', 0, 0).toInt();
            if (first_remaining < 0) first_remaining = seconds;
            last_remaining = seconds;
            if (outcome == "countdown_wallet_switch") {
                form.setWalletModel(nullptr);
                form.setWalletModel(gui.walletModel.get());
            }
            if (outcome == "countdown_privacy") form.setPrivacy(true);
        });
        connect(&watchdog, &QTimer::timeout, &form, [&] {
            ++warnings;
            if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) dialog->reject();
        });
        observer.start();
        watchdog.start(8000);
    }
    client->send(recipient, 325);
    observer.stop();
    watchdog.stop();
    QVERIFY(!client->isBusy());
    QCOMPARE(requests.size(), 1);
    if (native_dialog) {
        QVERIFY(dialog_seen);
        QVERIFY(first_remaining > 0);
    }
    if (outcome == "countdown_wallet_switch" || outcome == "countdown_privacy") {
        QCOMPARE(actions.size(), 0);
        QCOMPARE(warnings, 0);
        QVERIFY(form.findChild<QLabel*>("paymasterTransferNotice")->isHidden());
        return;
    }
    if (outcome == "expiry_rpc_error") {
        // An unstructured failed reply grants no cancellation authority.
        // Keep the request protected until the user's action obtains a fresh
        // Core capability; the error string alone cannot release inputs.
        QVERIFY(address->isReadOnly());
        QCOMPARE(actions.count("abandon_unsigned"), 0);
        client->cancelUnsignedPaymasterSession(/*confirm=*/false);
        QTRY_VERIFY(!address->isReadOnly());
        QCOMPARE(actions.count("abandon_unsigned"), 1);
        QCOMPARE(requests.size(), 1);
        QCOMPARE(address->text(), recipient);
        QCOMPARE(amount->text(), QStringLiteral("3.25"));
        return;
    }
    if (auto_expiry) {
        QCOMPARE(warnings, 0);
        auto* notice = form.findChild<QLabel*>("paymasterTransferNotice");
        QVERIFY(!notice->isHidden());
        QVERIFY(notice->text().contains("expired"));
        if (outcome == "expired_signed" || outcome == "expired_denied" || outcome == "expired_refused" || outcome == "expired_status_error") {
            QVERIFY(address->isReadOnly());
            QVERIFY(!notice->text().contains("No payment was sent"));
            QCOMPARE(actions.count("abandon_unsigned"), outcome == "expired_refused" ? 1 : 0);
            auto* primary = form.findChild<QPushButton*>("paymasterSessionPrimaryAction");
            QCOMPARE(primary->text(), QStringLiteral("Check current status"));
            primary->click();
            QCOMPARE(actions.count("abandon_unsigned"), outcome == "expired_refused" ? 1 : 0);
        } else {
            QVERIFY(!address->isReadOnly());
            QVERIFY(!amount->isReadOnly());
            QCOMPARE(address->text(), recipient);
            QCOMPARE(amount->text(), QStringLiteral("3.25"));
            QVERIFY(notice->text().contains("No payment was sent"));
            QVERIFY(form.findChild<QFrame*>("paymasterSessionFrame")->isHidden());
            QCOMPARE(actions.count("abandon_unsigned"), 1);
            if (native_dialog) QVERIFY(last_remaining < first_remaining);
        }
        // Neither expiration nor lost replies creates another send/signature.
        QCOMPARE(requests.size(), 1);
        form.setPrivacy(true);
        QVERIFY(notice->isHidden());
        return;
    }
    if (outcome == QLatin1String("canceled") || outcome == QLatin1String("already_closed")) {
        QCOMPARE(reviews, 1);
        QCOMPARE(warnings, 0);
        QVERIFY(!address->isReadOnly());
        QVERIFY(!amount->isReadOnly());
        QCOMPARE(address->text(), recipient);
        QCOMPARE(amount->text(), QStringLiteral("3.25"));
        QVERIFY(form.findChild<QFrame*>("paymasterSessionFrame")->isHidden());
        QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
        QVERIFY(client->hasCurrentPaymasterOffer());
        client->send(recipient, 325);
        QCOMPARE(requests.size(), 2);
        QVERIFY(requests[0] != requests[1]);
        QCOMPARE(reviews, 2);
        QCOMPARE(warnings, 0);
        QCOMPARE(actions.count("abandon_unsigned"), outcome == QLatin1String("canceled") ? 2 : 0);
    } else {
        QVERIFY(address->isReadOnly());
        QVERIFY(amount->isReadOnly());
        QVERIFY(warnings > 0);
        if (outcome == QLatin1String("signed_elsewhere") || outcome.endsWith("review")) {
            QCOMPARE(actions.count("abandon_unsigned"), 0);
        } else {
            QCOMPARE(actions.count("abandon_unsigned"), 1);
        }
        if (outcome == QLatin1String("lost_reply")) {
            // A lost reply is resolved read-only; never repeat the cancellation.
            auto* primary = form.findChild<QPushButton*>("paymasterSessionPrimaryAction");
            primary->click();
            QCOMPARE(primary->text(), QStringLiteral("Start a new transfer"));
            primary->click();
            QTRY_VERIFY(!address->isReadOnly());
            QCOMPARE(actions.count("abandon_unsigned"), 1);
            QCOMPARE(requests.size(), 1);
        }
    }
}

void PaymasterWidgetTests::paymasterFeeAmountsAndPercentages()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-fee-comparison");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    client->setPaymasterRpcExecutorForTesting([](const std::string& command, const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        throw std::runtime_error("Fee comparison must not mutate Core or request an offer");
    });
    form.setWalletModel(gui.walletModel.get());
    auto* cap = form.findChild<QSpinBox*>("paymasterFeeCap");
    auto* percent = form.findChild<QLabel*>("paymasterFeeCapPercent");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    auto* subtract = form.findChild<QCheckBox*>("subtractPaymasterFeeFromAmount");
    QVERIFY(cap && percent && amount && subtract);
    form.findChild<QRadioButton*>("feeFundingPaymaster")->setChecked(true);
    cap->setLocale(QLocale::c());
    QCOMPARE(cap->value(), 100); // Stored/RPC value remains cents.
    QCOMPARE(cap->text(), QStringLiteral("1.00 DD"));
    amount->setText("2.00");
    QVERIFY(percent->text().contains("50.00%"));
    amount->setText("100.00");
    QCOMPARE(cap->value(), 100); // More recipient DD never raises the ceiling.
    QVERIFY(percent->text().contains("1.00%"));
    auto* editor = cap->findChild<QLineEdit*>();
    QVERIFY(editor);
    for (const auto& locale : {QLocale::c(), QLocale(QLocale::German)}) {
        cap->setLocale(locale);
        editor->selectAll();
        QTest::keyClicks(editor, "0.37");
        cap->interpretText();
        QCOMPARE(cap->value(), 37);
        // Invalid precision, grouping or exponential text cannot authorize more.
        for (const QString& invalid : {QStringLiteral("1e3"), QStringLiteral("1,234.56"),
                                       QStringLiteral("0.123"), QStringLiteral("0,37")}) {
            editor->setText(invalid);
            cap->interpretText();
            QCOMPARE(cap->value(), 37);
        }
    }
    amount->setText("2.00");
    QVERIFY(percent->text().contains("18.50%"));
    subtract->setChecked(true);
    QVERIFY(percent->text().contains("exact recipient amount"));
    QVERIFY(!percent->text().contains("18.50%"));
    subtract->setChecked(false);
    client->setPrivacy(true);
    QVERIFY(!percent->text().contains("18.50%"));
    client->setPrivacy(false);
    QVERIFY(percent->text().contains("18.50%"));
    amount->clear();
    QVERIFY(percent->text().contains("Enter a recipient amount"));

    std::unique_ptr<DigiDollarPaymasterWidget> provider{CreatePaymasterWidget(nullptr)};
    auto* rate = provider->findChild<QSpinBox*>("paymasterPolicyFeeBps");
    auto* service_fee_cap = provider->findChild<QSpinBox*>(
        "paymasterPolicyMaximumUserPaidServiceFeeCents");
    auto* example = provider->findChild<QSpinBox*>("paymasterFeeExampleAmount");
    auto* result = provider->findChild<QLabel*>("paymasterFeeExampleResult");
    auto* user_paid = provider->findChild<QCheckBox*>("paymasterPolicyUserPaid");
    auto* summary = provider->findChild<QLabel*>("paymasterPolicySummary");
    QVERIFY(rate && service_fee_cap && example && result && user_paid && summary);
    user_paid->setChecked(true);
    rate->setValue(50);
    service_fee_cap->setValue(100);
    QVERIFY(summary->text().contains("Unsaved changes"));
    auto* save_policy = provider->findChild<QPushButton*>("savePaymasterPolicy");
    QVERIFY(save_policy);
    // This display fixture has no selected wallet; its ancestor page retains
    // the onboarding gate even when the local save control is available.
    QVERIFY(save_policy->isEnabledTo(save_policy->parentWidget()));
    example->setValue(50000);
    QVERIFY(result->text().contains("1.00 DD"));
    QVERIFY(result->text().contains("0.20%"));
    QVERIFY(summary->text().contains("maximum 1.00 DD"));
    const QString saved_summary = summary->text();
    service_fee_cap->setValue(0);
    QVERIFY(result->text().contains("2.50 DD"));
    service_fee_cap->setValue(100);
    example->setValue(100);
    QVERIFY(result->text().contains("0.01 DD"));
    QVERIFY(result->text().contains("1.00%")); // Core rounds up to one cent.
    QCOMPARE(rate->value(), 50);               // Effective percentage does not rewrite tariff.
    QCOMPARE(summary->text(), saved_summary);  // Example creates no policy edit.
    rate->setValue(0);
    QVERIFY(result->text().contains("0.00 DD"));
    auto* model_explanation = provider->findChild<QLabel*>("paymasterFundingModelExplanation");
    QVERIFY(model_explanation);
    QVERIFY(model_explanation->text().contains("clients pay no DD service fee"));
    rate->setValue(1);
    QVERIFY(!model_explanation->text().contains("User paid is set to 0%"));
    QVERIFY(result->text().contains("No valid fee")); // Core rejects sub-step rate.
    rate->setValue(10000);
    example->setValue(10000000);
    QVERIFY(result->text().contains("No valid fee")); // Total exceeds Core bound.
    user_paid->setChecked(false);
    QVERIFY(result->text().contains("pricing is inactive"));
    QVERIFY(!example->isEnabled());
}

void PaymasterWidgetTests::paymasterClientPreparationRequiresCurrentOffer_data()
{
    QTest::addColumn<QString>("funding_mode");
    QTest::newRow("paymaster") << QStringLiteral("paymaster");
    QTest::newRow("automatic_without_dgb") << QStringLiteral("auto");
}

void PaymasterWidgetTests::paymasterClientPreparationRequiresCurrentOffer()
{
    QFETCH(QString, funding_mode);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-offer-preparation-gate");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    auto* timer = client->findChild<QTimer*>("paymasterOfferRefreshTimer");
    auto* expiry = client->findChild<QTimer*>("paymasterOfferExpiryTimer");
    auto* prepare = form.findChild<QPushButton*>("sendButton");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
    auto* help = form.findChild<QLabel*>("paymasterOfferCheckHelp");
    QVERIFY(timer && expiry && prepare && amount && mode && help);
    timer->stop(); // Exercise automatic refresh without waiting ten seconds.
    int unexpected{0};
    WalletModel::RpcCallback pending;
    client->setPaymasterAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, WalletModel::RpcCallback callback) {
        if (command == "getpaymasterclientsafetystatus") {
            callback(PaymasterClientSafetyStatus(), {});
        } else if (command == "listdigidollarsendsessions") {
            callback(EmptyPaymasterSessionList(), {});
        } else if (command == "getpaymasteroffers" && !pending) {
            pending = std::move(callback);
        } else {
            ++unexpected;
            callback({}, "Unexpected request: no payment should be prepared");
        }
    });
    form.setDialogHandlerForTesting([](QMessageBox::Icon, const QString&, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        return QMessageBox::Ok;
    });
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    form.setWalletModel(gui.walletModel.get());
    form.findChild<QLineEdit*>("addressEdit")->setText(recipient);
    amount->setText("3.25");
    form.setAvailableDigiDollarBalanceForTesting(1000);
    mode->setCurrentIndex(mode->findData(funding_mode));
    form.show();
    const auto tick = [&] { return QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection); };
    const auto reply = [&](const UniValue& result, const QString& error = QString{}) {
        auto callback = std::move(pending);
        pending = {};
        if (callback) callback(result, error);
    };

    QVERIFY(!prepare->isEnabled()); // Not checked yet.
    QVERIFY(!client->hasCurrentPaymasterOffer());
    prepare->click();
    client->send(recipient, 325); // A direct invocation cannot bypass the gate.
    QCOMPARE(unexpected, 0);
    QVERIFY(tick());
    QVERIFY(pending);
    QVERIFY(!prepare->isEnabled()); // Checking.
    reply(UniValue{UniValue::VARR});
    QVERIFY(!prepare->isEnabled()); // Empty directory.
    QVERIFY(help->text().contains("No published offer currently matches this amount and your limits"));
    client->send(recipient, 325);
    QCOMPARE(unexpected, 0);

    QVERIFY(tick());
    reply({}, "node unavailable");
    QVERIFY(!prepare->isEnabled());
    QVERIFY(tick());
    reply(UniValue{UniValue::VOBJ});
    QVERIFY(!prepare->isEnabled()); // Malformed replies fail closed.
    QVERIFY(tick());
    reply(PaymasterPublicOffers());
    QVERIFY(client->hasCurrentPaymasterOffer());
    QVERIFY(prepare->isEnabled()); // A later announcement enables preparation.
    QCOMPARE(unexpected, 0);       // Finding an offer never starts a payment itself.
    client->send(recipient, 326);  // Different amount cannot reuse the preview.
    QCOMPARE(unexpected, 0);

    // The recipient amount fits, but the displayed fee must fit too. Neither
    // a button click nor direct invocation may create an unfundable request.
    auto* summary = form.findChild<QLabel*>("feeFundingSummary");
    auto* amount_hint = form.findChild<QLabel*>("amountValidationLabel");
    QVERIFY(summary && amount_hint);
    form.setAvailableDigiDollarBalanceForTesting(325);
    QVERIFY(!prepare->isEnabled());
    QVERIFY(prepare->toolTip().contains("Not enough $DD"));
    QCOMPARE(summary->property("statusKind").toString(), QStringLiteral("info"));
    QVERIFY(amount_hint->text().contains("Total: 3.27 $DD; available: 3.25 $DD; missing: 0.02 $DD"));
    QVERIFY(!summary->text().contains("Not enough $DD"));
    QCOMPARE(amount_hint->text(), QStringLiteral("! ") + client->paymentAmountProblem());
    prepare->click();
    client->send(recipient, 325);
    QVERIFY(QMetaObject::invokeMethod(&form, "onSendClicked", Qt::DirectConnection));
    QCOMPARE(unexpected, 0);
    form.setAvailableDigiDollarBalanceForTesting(326);
    QVERIFY(!prepare->isEnabled()); // One cent short is still insufficient.
    form.setAvailableDigiDollarBalanceForTesting(327);
    QVERIFY(prepare->isEnabled()); // Exact coverage, not the larger fee cap.
    QVERIFY(!summary->text().contains("Not enough $DD"));
    QVERIFY(amount_hint->text().contains("within the send limits"));
    form.setAvailableDigiDollarBalanceForTesting(328);
    QVERIFY(!prepare->isEnabled()); // Adding a cent cannot produce valid change.
    QVERIFY(amount_hint->text().contains("below the minimum $DD change"));
    form.setAvailableDigiDollarBalanceForTesting(325);

    auto* subtract = form.findChild<QCheckBox*>("subtractPaymasterFeeFromAmount");
    subtract->setChecked(true);
    QVERIFY(!prepare->isEnabled()); // Deduction needs its own bound preview.
    QVERIFY(tick());
    auto deducted_offer = PaymasterOffer("Provider", std::string(64, 'b'), "user_paid", 2,
        323, false, QDateTime::currentSecsSinceEpoch() + 600);
    deducted_offer.pushKV("subtract_paymaster_fee_from_amount", true);
    UniValue deducted{UniValue::VARR};
    deducted.push_back(deducted_offer);
    reply(deducted);
    QVERIFY(prepare->isEnabled()); // 3.23 recipient + 0.02 fee = 3.25 total.
    QVERIFY(!summary->text().contains("Not enough $DD"));

    // Gross amounts include the fee. Zero and minimum change are allowed;
    // any smaller positive remainder must block preparation in both modes.
    for (const CAmount remainder : {1, 99, 100, 0}) {
        form.setAvailableDigiDollarBalanceForTesting(325 + remainder);
        const bool blocked = remainder > 0 && remainder < 100;
        QCOMPARE(prepare->isEnabled(), !blocked);
        QCOMPARE(summary->property("statusKind").toString(), QStringLiteral("info"));
        if (blocked) {
            QCOMPARE(amount_hint->text(), QStringLiteral("! ") + client->paymentAmountProblem());
            QVERIFY(!summary->text().contains("below the minimum $DD change"));
        } else {
            QVERIFY(amount_hint->text().contains("within the send limits"));
        }
    }
    // Reproduce the operator's 28.49 gross / 28.50 balance example. Editing
    // the amount and then using the sweep button must clear obsolete warnings.
    form.setAvailableDigiDollarBalanceForTesting(2850);
    amount->setText("28.49");
    QVERIFY(tick());
    const auto gross_offer = [&](int recipient_cents) {
        auto offer = PaymasterOffer("Provider", std::string(64, 'b'), "user_paid", 15,
            recipient_cents, false, QDateTime::currentSecsSinceEpoch() + 600);
        offer.pushKV("subtract_paymaster_fee_from_amount", true);
        UniValue result{UniValue::VARR};
        result.push_back(offer);
        reply(result);
    };
    gross_offer(2834);
    QVERIFY(!prepare->isEnabled());
    QVERIFY(prepare->toolTip().contains("would leave 0.01 $DD"));
    QVERIFY(prepare->toolTip().contains("Reduce the total by at least 0.99 $DD"));
    QCOMPARE(amount_hint->text(), QStringLiteral("! ") + client->paymentAmountProblem());
    prepare->click();
    client->send(recipient, 2849);
    QVERIFY(QMetaObject::invokeMethod(&form, "onSendClicked", Qt::DirectConnection));
    QCOMPARE(unexpected, 0);
    client->setPrivacy(true);
    QVERIFY(!amount_hint->text().contains("0.01"));
    QVERIFY(!prepare->toolTip().contains("0.99"));
    client->setPrivacy(false);
    QVERIFY(amount_hint->text().contains("would leave 0.01 $DD"));
    QVERIFY(QMetaObject::invokeMethod(&form, "onUseAvailableBalanceClicked", Qt::DirectConnection));
    QCOMPARE(amount->text(), QStringLiteral("28.50"));
    QVERIFY(subtract->isChecked());
    QVERIFY(tick());
    gross_offer(2835);
    QVERIFY(prepare->isEnabled());
    QVERIFY(amount_hint->text().contains("within the send limits"));
    QVERIFY(!summary->text().contains("below the minimum $DD change"));
    amount->setText("3.25");
    form.setAvailableDigiDollarBalanceForTesting(325);
    subtract->setChecked(false);
    QVERIFY(tick());
    reply(PaymasterPublicOffers());
    QVERIFY(!prepare->isEnabled());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    QVERIFY(prepare->isEnabled());

    amount->setText("3.26");
    QVERIFY(!prepare->isEnabled());
    QVERIFY(!client->hasCurrentPaymasterOffer());
    amount->setText("3.25");
    QVERIFY(tick());
    amount->setText("3.26");
    reply(PaymasterPublicOffers());
    QVERIFY(!prepare->isEnabled()); // Late result cannot enable edited inputs.
    amount->setText("3.25");
    QVERIFY(tick());
    reply(PaymasterPublicOffers());
    QVERIFY(prepare->isEnabled());
    auto* fee_cap = form.findChild<QSpinBox*>("paymasterFeeCap");
    fee_cap->setValue(fee_cap->value() - 1);
    QVERIFY(!prepare->isEnabled());
    QVERIFY(tick());
    reply(PaymasterPublicOffers());
    QVERIFY(prepare->isEnabled());

    expiry->start(1);
    QTest::qSleep(30); // Expired, but its callback is still queued.
    QVERIFY(!client->hasCurrentPaymasterOffer());
    client->send(recipient, 325);
    QCOMPARE(unexpected, 0);
    QCoreApplication::processEvents();
    QVERIFY(!prepare->isEnabled());
    QVERIFY(tick());
    QVERIFY(pending);
    form.setWalletModel(nullptr);
    reply(PaymasterPublicOffers());
    QVERIFY(!prepare->isEnabled()); // Old-wallet replies cannot enable a send.
    QVERIFY(!client->hasCurrentPaymasterOffer());
    form.setWalletModel(gui.walletModel.get());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    mode->setCurrentIndex(mode->findData(QStringLiteral("auto")));
    QVERIFY(!prepare->isEnabled()); // No own DGB and no current offer.
    mode->setCurrentIndex(mode->findData(QStringLiteral("dgb")));
    QVERIFY(!prepare->isEnabled());
    mode->setCurrentIndex(mode->findData(QStringLiteral("paymaster")));
    QVERIFY(!prepare->isEnabled());
    QCOMPARE(unexpected, 0);
}

void PaymasterWidgetTests::paymasterClientAvailableDgbControlsAutomaticBinding()
{
    using namespace DigiDollar::Paymaster;
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-available-dgb");
    {
        // Display fixture: one owned taproot output, suitable for both a real
        // provider pool record and an independent manual lock. No signing.
        LOCK(wallet->cs_wallet);
        wallet->mapWallet.clear();
        wallet->MarkDirty();
        const auto address = wallet->GetNewDestination(OutputType::BECH32M, "available DGB");
        QVERIFY(address);
        CMutableTransaction funding;
        funding.vin.emplace_back(COutPoint{uint256::ONE, 0});
        funding.vout.emplace_back(COIN, GetScriptForDestination(*address));
        QVERIFY(wallet->AddToWallet(MakeTransactionRef(funding),
            wallet::TxStateConfirmed{wallet->GetLastBlockHash(), wallet->GetLastBlockHeight(), 0}));
    }
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    auto& model = *gui.walletModel;
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    int mutations{0};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") return PaymasterPublicOffers();
        ++mutations;
        return UniValue{};
    });
    form.setWalletModel(&model);
    model.pollBalanceChanged();
    QTRY_VERIFY(client->hasOwnDgbForFees());
    const CAmount ownership = model.getCachedBalance().balance;
    QVERIFY(ownership > 0);
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    form.findChild<QLineEdit*>("addressEdit")->setText(recipient);
    form.findChild<QLineEdit*>("amountEdit")->setText("3.25");
    form.setAvailableDigiDollarBalanceForTesting(1000);
    auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
    mode->setCurrentIndex(mode->findData(QStringLiteral("auto")));
    std::vector<ProviderPoolEntry> pool;
    {
        LOCK(wallet->cs_wallet);
        for (const auto& coin : wallet::AvailableCoins(*wallet).All()) {
            ProviderPoolEntry entry;
            entry.outpoint = coin.outpoint;
            entry.script_pub_key = coin.txout.scriptPubKey;
            entry.dgb_value = DGBSatoshis{coin.txout.nValue};
            entry.updated_at = GetTime();
            pool.push_back(entry);
        }
    }
    QVERIFY(!pool.empty());
    for (bool manual : {false, true}) {
        if (manual) {
            for (const auto& entry : pool) QVERIFY(model.wallet().lockCoin(entry.outpoint, false));
        } else {
            QVERIFY(wallet::WalletBatch{wallet->GetDatabase()}.WritePaymasterProviderPool(pool));
        }
        model.updateTransaction();
        model.pollBalanceChanged();
        QTRY_VERIFY(model.getSpendableDGBBalance() && *model.getSpendableDGBBalance() == 0);
        QCOMPARE(model.getCachedBalance().balance, ownership);
        QVERIFY(!client->hasOwnDgbForFees());
        QVERIFY(client->preparesPaymasterPayment());
        QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
        QTRY_VERIFY(client->hasFeeFundingCandidate());
        const QString provider = client->m_selectedOfferProvider;
        const QString offer = client->m_selectedOfferId;
        QVERIFY(!provider.isEmpty() && !offer.isEmpty());
        const auto params = client->buildPaymasterSendParams(recipient, 325);
        QCOMPARE(QString::fromStdString(params[6].find_value("fee_mode").get_str()), QStringLiteral("paymaster"));
        QCOMPARE(QString::fromStdString(params[6].find_value("preferred_provider_id").get_str()), provider);
        QCOMPARE(QString::fromStdString(params[6].find_value("preferred_offer_id").get_str()), offer);
        QVERIFY(form.findChild<QLabel*>("feeFundingSummary")->toolTip().contains("0.00000000"));
        client->setPrivacy(true);
        QVERIFY(form.findChild<QLabel*>("feeFundingSummary")->toolTip().isEmpty());
        client->setPrivacy(false);

        std::vector<ProviderPoolEntry> intact_pool;
        QVERIFY(wallet::WalletBatch{wallet->GetDatabase()}.ReadPaymasterProviderPool(intact_pool));
        QVERIFY(wallet->GetDatabase().MakeBatch()->Write(std::string{wallet::DBKeys::PAYMASTER_PROVIDER_POOL}, std::string{"corrupt"}));
        model.updateTransaction();
        model.pollBalanceChanged();
        QTRY_VERIFY(!model.getSpendableDGBBalance());
        QVERIFY(!client->hasOwnDgbForFees());
        QVERIFY(!client->preparesPaymasterPayment());
        QVERIFY(!client->hasFeeFundingCandidate());
        QVERIFY(!form.findChild<QPushButton*>("sendButton")->isEnabled());
        QVERIFY(client->feeFundingProblem().contains("unknown"));
        QCOMPARE(client->m_selectedOfferProvider, provider);
        QCOMPARE(client->m_selectedOfferId, offer);
        client->send(recipient, 325);
        QCOMPARE(mutations, 0);
        QVERIFY(client->m_send.view().requestId.isEmpty());
        QVERIFY(!wallet::WalletBatch{wallet->GetDatabase()}.WritePaymasterProviderPool({}));
        // Undo the injected corruption exactly; normal APIs must not overwrite
        // unreadable financial state to make a display test recover.
        QVERIFY(wallet->GetDatabase().MakeBatch()->Write(std::string{wallet::DBKeys::PAYMASTER_PROVIDER_POOL}, intact_pool));
        QVERIFY(wallet::WalletBatch{wallet->GetDatabase()}.WritePaymasterProviderPool({}));
        if (manual) for (const auto& entry : pool) QVERIFY(model.wallet().unlockCoin(entry.outpoint));
        model.updateTransaction();
        model.pollBalanceChanged();
        QTRY_VERIFY(client->hasOwnDgbForFees());
        const auto automatic = client->buildPaymasterSendParams(recipient, 325);
        QCOMPARE(QString::fromStdString(automatic[6].find_value("fee_mode").get_str()), QStringLiteral("auto"));
        QCOMPARE(QString::fromStdString(automatic[6].find_value("preferred_provider_id").get_str()), provider);
        QCOMPARE(QString::fromStdString(automatic[6].find_value("preferred_offer_id").get_str()), offer);
    }
    QCOMPARE(mutations, 0);
}

void PaymasterWidgetTests::paymasterClientFundingBalanceChanges()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-funding-balances");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
    auto* send = form.findChild<QPushButton*>("sendButton");
    int mutations{0};
    int dialogs{0};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") return PaymasterPublicOffers();
        ++mutations;
        return UniValue{};
    });
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        ++dialogs;
        return QMessageBox::Cancel;
    });
    form.setWalletModel(gui.walletModel.get());
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    form.findChild<QLineEdit*>("addressEdit")->setText(recipient);
    form.findChild<QLineEdit*>("amountEdit")->setText("3.25");
    form.setAvailableDigiDollarBalanceForTesting(1000);
    const auto select = [&](const char* value) { mode->setCurrentIndex(mode->findData(QString::fromLatin1(value))); };
    QVERIFY(!client->hasOwnDgbForFees()); // Balance not loaded yet: fail closed.
    select("dgb");
    QVERIFY(!send->isEnabled());
    QVERIFY(send->toolTip().contains("Available DGB balance is unknown"));
    QVERIFY(QMetaObject::invokeMethod(&form, "onSendClicked", Qt::DirectConnection));
    QCOMPARE(dialogs, 0); // A direct call cannot bypass the zero-DGB guard.
    select("auto");
    QVERIFY(!send->isEnabled());
    QCOMPARE(send->text(), QStringLiteral("Send payment"));
    client->send(recipient, 325);
    QCOMPARE(mutations, 0);

    QSignalSpy balances(gui.walletModel.get(), &WalletModel::balanceChanged);
    gui.walletModel->pollBalanceChanged();
    QTRY_VERIFY(client->hasOwnDgbForFees());
    QVERIFY(!balances.isEmpty());
    QVERIFY(send->isEnabled()); // The balance signal updates the untouched form.
    QCOMPARE(send->text(), QStringLiteral("Send payment"));
    form.setAvailableDigiDollarBalanceForTesting(325);
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    QVERIFY(send->isEnabled()); // Automatic can still use its own DGB.
    QVERIFY(!form.findChild<QLabel*>("feeFundingSummary")->text().contains("Not enough $DD"));
    select("dgb");
    QVERIFY(send->isEnabled());
    QCOMPARE(send->text(), QStringLiteral("Send payment"));
    select("paymaster");
    QVERIFY(!send->isEnabled()); // Own DGB does not enable explicit Paymaster.
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    QVERIFY(!send->isEnabled()); // The selected Paymaster still needs its DD fee.
    QVERIFY(send->toolTip().contains("Not enough $DD"));
    select("auto");
    QVERIFY(send->isEnabled());
    form.setAvailableDigiDollarBalanceForTesting(1000);

    // Empty only the isolated fixture ledger, then use the real balance poll.
    {
        LOCK(wallet->cs_wallet);
        wallet->mapWallet.clear();
        wallet->MarkDirty();
    }
    gui.walletModel->updateTransaction();
    gui.walletModel->pollBalanceChanged();
    QTRY_VERIFY(!client->hasOwnDgbForFees());
    QVERIFY(!send->isEnabled());
    QCOMPARE(send->text(), QStringLiteral("Send payment"));
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    QVERIFY(send->isEnabled());
    QCOMPARE(send->text(), QStringLiteral("Send payment"));
    select("dgb");
    QVERIFY(!send->isEnabled()); // A provider cannot fund Own DGB mode.
    QVERIFY(QMetaObject::invokeMethod(&form, "onSendClicked", Qt::DirectConnection));
    QCOMPARE(dialogs, 0);
    QCOMPARE(mutations, 0);
    select("auto");
    form.setWalletModel(nullptr);
    QVERIFY(!send->isEnabled());
    gui.walletModel->balanceChanged(gui.walletModel->getCachedBalance());
    QVERIFY(!send->isEnabled()); // Old-wallet signals stay disconnected.
}

void PaymasterWidgetTests::paymasterClientNewTransferClearsOffers_data()
{
    QTest::addColumn<bool>("already_cleared");
    QTest::addColumn<bool>("automatic");
    QTest::newRow("cleared-after-success") << true << false;
    QTest::newRow("filled-entry") << false << false;
    QTest::newRow("automatic-cleared-after-success") << true << true;
    QTest::newRow("automatic-filled-entry") << false << true;
}

void PaymasterWidgetTests::paymasterClientNewTransferClearsOffers()
{
    QFETCH(bool, already_cleared);
    QFETCH(bool, automatic);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-new-transfer-offers");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    int offer_reads{0};
    int closure_reads{0};
    int unexpected{0};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "resolvepaymastersession" && params[1].get_str() == "refresh") {
            ++closure_reads;
            return PaymasterSessionView("CONFIRMED", "final_transaction", "MEMPOOL");
        }
        if (command == "getpaymasteroffers") {
            ++offer_reads;
            UniValue offers{UniValue::VARR};
            offers.push_back(PaymasterOffer(
                offer_reads == 1 ? "Previous provider" : "Fresh provider",
                std::string(64, 'b'), "user_paid", 2, params[0].getInt<int64_t>(),
                false, QDateTime::currentSecsSinceEpoch() + 60));
            return offers;
        }
        ++unexpected;
        return UniValue{};
    });
    wallet->EnsureDDWallet();
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 99), 1000);
    form.setWalletModel(gui.walletModel.get());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    form.findChild<QRadioButton*>(automatic ? "feeFundingAuto" : "feeFundingPaymaster")->setChecked(true);
    auto* timer = client->findChild<QTimer*>("paymasterOfferRefreshTimer");
    auto* expiry = client->findChild<QTimer*>("paymasterOfferExpiryTimer");
    auto* address = form.findChild<QLineEdit*>("addressEdit");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    auto* primary = form.findChild<QPushButton*>("paymasterSessionPrimaryAction");
    auto* table = form.findChild<QTableWidget*>("paymasterOffers");
    auto* cards = form.findChild<QFrame*>("paymasterOfferCardsFrame");
    auto* status = form.findChild<QLabel*>("paymasterOffersStatus");
    QVERIFY(timer && expiry && address && amount && primary && table && cards && status);
    timer->stop();
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    address->setText(recipient);
    amount->setText(QStringLiteral("3.25"));
    form.show();
    QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    QCOMPARE(table->rowCount(), 1);
    QCOMPARE(offer_reads, 1);

    // A state label alone cannot release the durable request. Establish the
    // same validated payment proof used by the actual completion handler,
    // without clearing the form so both presentation states remain testable.
    const UniValue confirmed = PaymasterSessionView("CONFIRMED", "final_transaction", "MEMPOOL");
    QVERIFY(client->updatePaymasterSessionView(confirmed));
    QCOMPARE(client->m_send.completion(confirmed).kind, PaymasterQt::SendController::CompletionKind::PAYMENT);
    client->m_send.markNoticeShown();
    if (already_cleared) {
        // Successful send clears the form while the durable session still
        // protects its history. Clearing it again emits no textChanged signal.
        QVERIFY(QMetaObject::invokeMethod(&form, "onClearClicked", Qt::DirectConnection));
        QVERIFY(address->text().isEmpty());
        QVERIFY(amount->text().isEmpty());
    }
    QVERIFY(primary->isEnabled());
    QCOMPARE(primary->text(), QStringLiteral("Start a new transfer"));
    primary->click();
    QTRY_COMPARE(closure_reads, 1);
    QVERIFY(client->m_send.view().requestId.isEmpty());
    QVERIFY(address->text().isEmpty());
    QVERIFY(amount->text().isEmpty());
    QCOMPARE(table->rowCount(), 0);
    QVERIFY(cards->isHidden());
    QVERIFY(!expiry->isActive());
    QVERIFY(!status->text().contains(QStringLiteral("offer found"), Qt::CaseInsensitive));
    QVERIFY(status->text().contains(QStringLiteral("Enter a valid")));
    QVERIFY(form.findChild<QLabel*>("feeFundingSummary")->text().contains(QStringLiteral("Enter a recipient")));
    QVERIFY(!form.findChild<QPushButton*>("sendButton")->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    QCOMPARE(offer_reads, 1); // An empty new entry must not refresh the old offers.

    address->setText(recipient);
    amount->setText(QStringLiteral("3.50"));
    QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    QCOMPARE(offer_reads, 2);
    QCOMPARE(table->rowCount(), 1);
    QVERIFY(table->item(0, 0)->text().contains(QStringLiteral("Fresh provider")));
    QCOMPARE(unexpected, 0); // Starting another entry sends no payment RPC.
}

void PaymasterWidgetTests::paymasterClientTerminalObservationFollowsWalletSignals_data()
{
    QTest::addColumn<bool>("recovery");
    QTest::newRow("recipient-payment") << false;
    QTest::newRow("self-recovery") << true;
}

void PaymasterWidgetTests::paymasterClientTerminalObservationFollowsWalletSignals()
{
    QFETCH(bool, recovery);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-terminal-session-observation");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    auto form = std::make_unique<DigiDollarSendWidget>(gui.platformStyle.get());
    auto* client = form->findChild<PaymasterSendWidget*>();
    std::vector<WalletModel::RpcCallback> replies;
    std::vector<uint64_t> read_revisions;
    int reads{0}, unexpected{0}, notices{0};
    client->setPaymasterAsyncRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params, WalletModel::RpcCallback callback) {
            if (command == "getpaymasterclientsafetystatus") callback(PaymasterClientSafetyStatus(), {});
            else if (command == "listdigidollarsendsessions") callback(EmptyPaymasterSessionList(), {});
            else if (command == "resolvepaymastersession" && params[1].get_str() == "refresh") {
                ++reads;
                replies.push_back(std::move(callback));
                read_revisions.push_back(client->m_sessionObservationRevision);
            } else {
                ++unexpected;
                callback({}, "Unexpected mutation or provider request");
            }
        });
    form->setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&,
                                       QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        ++notices;
        return QMessageBox::Cancel;
    });
    form->setWalletModel(gui.walletModel.get());
    DigiDollarTest::SyncDGBBalance(*gui.walletModel);
    const auto snapshot = [&](bool confirmed) {
        return PaymasterConfirmationObservation(recovery, confirmed);
    };
    const auto confirmed = snapshot(true);
    const auto establish_completion = [&] {
        QVERIFY(client->updatePaymasterSessionView(confirmed));
        QCOMPARE(client->m_send.completion(confirmed).kind, recovery
            ? PaymasterQt::SendController::CompletionKind::RECOVERY : PaymasterQt::SendController::CompletionKind::PAYMENT);
        client->m_send.markNoticeShown();
        client->updatePaymasterFocusMode();
    };
    establish_completion();
    auto* transactions = gui.walletModel->getTransactionTableModel();
    QSignalSpy changes(transactions, &QAbstractItemModel::dataChanged);
    int ownership_changes{0};
    connect(gui.walletModel.get(), &WalletModel::balanceChanged, form.get(), [&] { ++ownership_changes; });
    // Change the real wallet's processed-tip hash without changing its height
    // or ownership balance, as happens on a same-height reorg. Exercise the
    // asynchronous WalletModel -> transaction table -> client signal route.
    {
        LOCK(wallet->cs_wallet);
        wallet->SetLastBlockProcessed(wallet->GetLastBlockHeight(), uint256::ONE);
    }
    client->setPaymasterBusy(true);
    QTRY_VERIFY([&] {
        // QTRY evaluates its expression again after success. Do not launch a
        // second balance worker after the requested tip signal has arrived.
        if (changes.count() == 2) return true;
        gui.walletModel->pollBalanceChanged();
        return false;
    }());
    QCOMPARE(ownership_changes, 0);
    QVERIFY(!client->m_send.view().observationAvailable);
    QVERIFY(!client->m_send.clearAfterClosure());
    QCoreApplication::processEvents();
    QCOMPARE(reads, 0);
    client->setPaymasterBusy(false);
    QTRY_COMPARE(reads, 1);
    // Another tip notification while the read runs invalidates its result.
    transactions->updateConfirmations();
    replies[0](confirmed, {});
    QTRY_COMPARE(reads, 2);
    QVERIFY(!client->m_send.view().observationAvailable);
    QCOMPARE(client->m_sessionObservationRevision, read_revisions[1]);
    replies[1](snapshot(false), {});
    QVERIFY(client->m_send.view().observationAvailable);
    QCOMPARE(client->m_send.view().confirmationState, QStringLiteral("unconfirmed"));
    QVERIFY(!client->m_send.clearAfterClosure());
    const auto status = form->findChild<QLabel*>("paymasterSessionNextStep")->text();
    QVERIFY(!status.startsWith("Transfer confirmed") && !status.startsWith("Recovery confirmed"));
    QCOMPARE(notices, 0);
    QCOMPARE(unexpected, 0);

    // Read failures retain identity and revoke capabilities instead of keeping
    // the old confirmation. Old-wallet callbacks/signals cannot restore it.
    establish_completion();
    transactions->updateConfirmations();
    QTRY_COMPARE(reads, 3);
    replies[2]({}, "PAYMASTER_SESSION_READ_FAILED");
    QVERIFY(!client->m_send.view().observationAvailable);
    QVERIFY(!client->m_send.view().requestId.isEmpty());
    QVERIFY(!client->m_send.clearAfterClosure());
    transactions->updateConfirmations();
    QTRY_COMPARE(reads, 4);
    form->setWalletModel(nullptr);
    replies[3](confirmed, {});
    transactions->updateConfirmations();
    QCoreApplication::processEvents();
    QCOMPARE(reads, 4);
    QVERIFY(client->m_send.view().requestId.isEmpty());

    form->setWalletModel(gui.walletModel.get());
    establish_completion();
    transactions->updateConfirmations();
    QTRY_COMPARE(reads, 5);
    form.reset();
    replies[4](confirmed, {}); // Destroyed receiver: no notice or stale mutation.
    QCoreApplication::processEvents();
    QCOMPARE(notices, 0);
    QCOMPARE(unexpected, 0);
}

void PaymasterWidgetTests::paymasterClientNewTransferRechecksClosure_data()
{
    QTest::addColumn<QString>("outcome");
    QTest::newRow("still-confirmed") << QStringLiteral("confirmed");
    QTest::newRow("reorganized") << QStringLiteral("pending");
    QTest::newRow("unreadable") << QStringLiteral("error");
    QTest::newRow("malformed") << QStringLiteral("malformed");
}

void PaymasterWidgetTests::paymasterClientNewTransferRechecksClosure()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-new-transfer-closure");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    WalletModel::RpcCallback reply;
    int reads{0}, unexpected{0};
    client->setPaymasterAsyncRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params, WalletModel::RpcCallback callback) {
            if (command == "getpaymasterclientsafetystatus") callback(PaymasterClientSafetyStatus(), {});
            else if (command == "listdigidollarsendsessions") callback(EmptyPaymasterSessionList(), {});
            else if (command == "resolvepaymastersession" && params[1].get_str() == "refresh") {
                ++reads;
                reply = std::move(callback);
            } else { ++unexpected; callback({}, "Unexpected payment mutation"); }
        });
    form.setDialogHandlerForTesting([](QMessageBox::Icon, const QString&, const QString&,
                                      QMessageBox::StandardButtons, QMessageBox::StandardButton) { return QMessageBox::Cancel; });
    form.setWalletModel(gui.walletModel.get());
    const auto confirmed = PaymasterSessionView("CONFIRMED", "final_transaction", "MEMPOOL");
    QVERIFY(client->updatePaymasterSessionView(confirmed));
    QCOMPARE(client->m_send.completion(confirmed).kind, PaymasterQt::SendController::CompletionKind::PAYMENT);
    client->m_send.markNoticeShown();
    client->onPaymasterPrimaryAction();
    QVERIFY(!client->m_send.view().requestId.isEmpty());
    QVERIFY(!client->m_send.clearAfterClosure());
    QTRY_COMPARE(reads, 1);
    if (outcome == QLatin1String("error")) reply({}, "PAYMASTER_SESSION_READ_FAILED");
    else if (outcome == QLatin1String("malformed")) reply(UniValue{UniValue::VOBJ}, {});
    else reply(outcome == QLatin1String("confirmed") ? confirmed : PaymasterSessionView("MEMPOOL", "final_transaction", "MEMPOOL"), {});
    QCOMPARE(client->m_send.view().requestId.isEmpty(), outcome == QLatin1String("confirmed"));
    QCOMPARE(unexpected, 0);
}

void PaymasterWidgetTests::paymasterClientCompletionNoticeLifetime_data()
{
    QTest::addColumn<bool>("recovery");
    QTest::addColumn<QString>("boundary");
    for (const bool recovery : {false, true}) {
        for (const auto* boundary : {"wallet-switch", "destruction", "reorg"}) {
            const auto name = QByteArray(recovery ? "recovery-" : "payment-") + boundary;
            QTest::newRow(name.constData()) << recovery << QString::fromLatin1(boundary);
        }
    }
}

void PaymasterWidgetTests::paymasterClientCompletionNoticeLifetime()
{
    QFETCH(bool, recovery);
    QFETCH(QString, boundary);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    const auto wallet = SetupDescriptorsWallet(m_node, test, "qt-completion-notice-lifetime");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    auto form = std::make_unique<DigiDollarSendWidget>(gui.platformStyle.get());
    auto* client = form->findChild<PaymasterSendWidget*>();
    const QPointer<PaymasterSendWidget> guard{client};
    std::vector<WalletModel::RpcCallback> replies;
    int reads{0}, notices{0}, unexpected{0};
    client->setPaymasterAsyncRpcExecutorForTesting(
        [&](const std::string& command, const UniValue& params, WalletModel::RpcCallback callback) {
            if (command == "getpaymasterclientsafetystatus") callback(PaymasterClientSafetyStatus(), {});
            else if (command == "listdigidollarsendsessions") callback(EmptyPaymasterSessionList(), {});
            else if (command == "resolvepaymastersession" && params[1].get_str() == "refresh") {
                ++reads;
                replies.push_back(std::move(callback));
            } else { ++unexpected; callback({}, "Unexpected payment mutation"); }
        });
    form->setWalletModel(gui.walletModel.get());
    form->setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&,
                                       QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        ++notices;
        if (boundary == QLatin1String("wallet-switch")) {
            form->setWalletModel(nullptr);
            form->setWalletModel(gui.walletModel.get());
        } else if (boundary == QLatin1String("destruction")) {
            form.reset();
        } else {
            gui.walletModel->getTransactionTableModel()->updateConfirmations();
        }
        return QMessageBox::Cancel;
    });
    const auto confirmed = PaymasterConfirmationObservation(recovery, true);
    QVERIFY(client->updatePaymasterSessionView(confirmed));
    QCOMPARE(client->m_send.completion(confirmed).kind, recovery
        ? PaymasterQt::SendController::CompletionKind::RECOVERY : PaymasterQt::SendController::CompletionKind::PAYMENT);
    // Leave the completion notice unseen so the fresh closure read presents it.
    client->onPaymasterPrimaryAction();
    QTRY_COMPARE(reads, 1);
    replies[0](confirmed, {});
    QCOMPARE(notices, 1);
    if (boundary == QLatin1String("destruction")) {
        QVERIFY(!guard);
    } else if (boundary == QLatin1String("wallet-switch")) {
        QVERIFY(client->m_send.view().requestId.isEmpty());
        QVERIFY(!client->m_send.view().terminalNoticeShown);
        QVERIFY(!client->m_sessionObservationPending);
        QVERIFY(!client->isBusy());
        QCOMPARE(form->findChild<QLabel*>("paymasterSessionState")->text(), QStringLiteral("No active session"));
    } else {
        QVERIFY(!client->m_send.view().requestId.isEmpty());
        QVERIFY(!client->m_send.view().observationAvailable);
        QVERIFY(!form->findChild<QLabel*>("paymasterSessionState")->text().contains("confirmed", Qt::CaseInsensitive));
        QVERIFY(!client->m_send.clearAfterClosure());
        QTRY_COMPARE(reads, 2);
        replies[1](PaymasterConfirmationObservation(recovery, false), {});
        QCOMPARE(client->m_send.view().confirmationState, QStringLiteral("unconfirmed"));
        QVERIFY(!client->m_send.clearAfterClosure());
        QCOMPARE(notices, 1);
    }
    QCOMPARE(unexpected, 0);
}

void PaymasterWidgetTests::paymasterClientOfferSearchRequiresBalance_data()
{
    QTest::addColumn<QString>("mode");
    QTest::addColumn<bool>("own_dgb");
    QTest::newRow("paymaster") << QStringLiteral("paymaster") << false;
    QTest::newRow("automatic-no-dgb") << QStringLiteral("auto") << false;
    QTest::newRow("automatic-own-dgb") << QStringLiteral("auto") << true;
}

void PaymasterWidgetTests::paymasterClientOfferSearchRequiresBalance()
{
    QFETCH(QString, mode);
    QFETCH(bool, own_dgb);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-offer-search-balance");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    if (own_dgb) {
        gui.walletModel->pollBalanceChanged();
        QTRY_VERIFY(gui.walletModel->getSpendableDGBBalance() && *gui.walletModel->getSpendableDGBBalance() > 0);
    } else {
        std::vector<COutPoint> locked;
        {
            LOCK(wallet->cs_wallet);
            for (const auto& coin : wallet::AvailableCoins(*wallet).All()) locked.push_back(coin.outpoint);
        }
        for (const auto& outpoint : locked) QVERIFY(gui.walletModel->wallet().lockCoin(outpoint, false));
        gui.walletModel->updateTransaction();
        DigiDollarTest::SyncDGBBalance(*gui.walletModel);
        QVERIFY(gui.walletModel->getSpendableDGBBalance().has_value());
        QCOMPARE(*gui.walletModel->getSpendableDGBBalance(), CAmount{0});
    }
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    auto* timer = client->findChild<QTimer*>("paymasterOfferRefreshTimer");
    timer->stop();
    auto* cards = form.findChild<QFrame*>("paymasterOfferCardsFrame");
    auto* status = form.findChild<QLabel*>("paymasterOffersStatus");
    auto* balance = form.findChild<QLabel*>("availableBalanceValue");
    auto* icon = form.findChild<QLabel*>("paymasterOfferStateIcon");
    auto* refresh = form.findChild<QPushButton*>("refreshPaymasterOffers");
    auto* send = form.findChild<QPushButton*>("sendButton");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    auto* table = form.findChild<QTableWidget*>("paymasterOffers");
    int reads{0};
    int unexpected{0};
    int dialogs{0};
    WalletModel::RpcCallback pending;
    client->setPaymasterAsyncRpcExecutorForTesting([&](const std::string& method, const UniValue&, WalletModel::RpcCallback callback) {
        if (method == "getpaymasterclientsafetystatus") callback(PaymasterClientSafetyStatus(), {});
        else if (method == "listdigidollarsendsessions") callback(EmptyPaymasterSessionList(), {});
        else if (method == "getpaymasteroffers" && !pending) {
            ++reads;
            pending = std::move(callback);
        } else {
            ++unexpected;
            callback({}, "Unexpected RPC");
        }
    });
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        ++dialogs;
        return QMessageBox::Cancel;
    });
    const auto tick = [&] { return QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection); };
    const auto check = [&] { return QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection); };
    const auto reply = [&](bool subtract = false) {
        UniValue offers{UniValue::VARR};
        auto offer = PaymasterOffer("Provider", std::string(64, 'b'), "user_paid", 2,
            subtract ? 323 : 325, false, QDateTime::currentSecsSinceEpoch() + 600);
        offer.pushKV("subtract_paymaster_fee_from_amount", subtract);
        offers.push_back(offer);
        auto callback = std::move(pending);
        pending = {};
        if (callback) callback(offers, {});
    };
    form.show();
    form.setWalletModel(gui.walletModel.get());
    auto* fee_mode = form.findChild<QComboBox*>("paymasterFeeMode");
    fee_mode->setCurrentIndex(fee_mode->findData(mode));
    form.findChild<QLineEdit*>("addressEdit")->setText("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    amount->setText("3.25");
    QCOMPARE(balance->text(), QStringLiteral("Loading…"));
    QVERIFY(status->text().contains("Checking available $DD balance"));
    QVERIFY(tick());
    QVERIFY(check()); // Direct invocation cannot bypass the disabled button.
    QCOMPARE(reads, 0);
    QVERIFY(!refresh->isEnabled());
    QVERIFY(cards->isHidden());
    QVERIFY(!send->isEnabled());

    // A failed real balance read is unknown, never an empty wallet.
    QTRY_COMPARE(balance->text(), QStringLiteral("Balance unavailable"));
    QVERIFY(status->text().contains("could not be read"));
    QVERIFY(tick());
    QCOMPARE(reads, 0);
    wallet->EnsureDDWallet();
    form.updateBalance();
    QTRY_COMPARE(balance->text(), QStringLiteral("0.00 $DD"));
    QVERIFY(status->text().contains("Not enough available $DD"));
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("info"));
    QCOMPARE(icon->text(), QStringLiteral("—"));
    QVERIFY(tick());
    QVERIFY(check());
    QCOMPARE(reads, 0);

    // A real asynchronous balance refresh resumes the ordinary timer path.
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 1), 1000);
    form.updateBalance();
    QTRY_COMPARE(balance->text(), QStringLiteral("10.00 $DD"));
    QVERIFY(tick());
    QCOMPARE(reads, 1);
    QVERIFY(pending);
    reply();
    QCOMPARE(table->rowCount(), 1);
    QCOMPARE(icon->text(), QStringLiteral("—"));
    QVERIFY(send->isEnabled());
    QCOMPARE(cards->isHidden(), own_dgb);

    // A refresh result arriving after funds disappear must not revive offers.
    QVERIFY(tick());
    QCOMPARE(reads, 2);
    form.setAvailableDigiDollarBalanceForTesting(0);
    QVERIFY(cards->isHidden());
    QVERIFY(!send->isEnabled());
    QCOMPARE(table->rowCount(), 0);
    QCOMPARE(icon->text(), QStringLiteral("—"));
    form.setAvailableDigiDollarBalanceForTesting(1000);
    // Even if funds return before delivery, this superseded reply is stale.
    reply();
    QCOMPARE(table->rowCount(), 0);
    QVERIFY(!client->hasCurrentPaymasterOffer());
    QVERIFY(!client->isBusy());
    form.setAvailableDigiDollarBalanceForTesting(0);
    QVERIFY(tick());
    QCOMPARE(reads, 2);
    form.setAvailableDigiDollarBalanceForTesting(324);
    QVERIFY(tick());
    QCOMPARE(reads, 2); // Positive, but insufficient for the entered amount.

    // Do not require the fee ceiling up front: the actual offer may be free
    // or deducted. The existing actual-fee check must still block an overrun.
    form.setAvailableDigiDollarBalanceForTesting(325);
    QVERIFY(tick());
    QCOMPARE(reads, 3);
    reply();
    QCOMPARE(send->isEnabled(), own_dgb);
    if (!own_dgb) QVERIFY(client->paymentAmountProblem().contains("Not enough $DD"));
    form.findChild<QCheckBox*>("subtractPaymasterFeeFromAmount")->setChecked(true);
    QVERIFY(tick());
    reply(true);
    QVERIFY(send->isEnabled());

    // A live session owns its reserved funds; a zero compose balance cannot
    // erase the session or prevent its independent cancellation/recovery UI.
    client->setPaymasterSessionForTesting("INPUTS_RESERVED", "none", true, "recipient", 3.25);
    form.setAvailableDigiDollarBalanceForTesting(0);
    const int before_session_tick = reads;
    QVERIFY(tick());
    QCOMPARE(reads, before_session_tick);
    QVERIFY(form.findChild<QLineEdit*>("addressEdit")->isReadOnly());
    QVERIFY(cards->isHidden());
    QCOMPARE(unexpected, 0);
    QCOMPARE(dialogs, 0);
    form.setWalletModel(nullptr);
}

void PaymasterWidgetTests::paymasterClientOfferAutomaticRefresh()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-auto-offers");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    auto* timer = client->findChild<QTimer*>("paymasterOfferRefreshTimer");
    QVERIFY(timer && timer->isActive());
    QCOMPARE(timer->interval(), 10000);
    timer->stop(); // Drive the real timer signal deterministically.
    int reads{0};
    int unexpected{0};
    int dialogs{0};
    WalletModel::RpcCallback pending;
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        ++dialogs;
        return QMessageBox::Ok;
    });
    client->setPaymasterAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, WalletModel::RpcCallback callback) {
        if (command == "getpaymasterclientsafetystatus") {
            callback(PaymasterClientSafetyStatus(), {});
            return;
        }
        if (command == "listdigidollarsendsessions") {
            callback(EmptyPaymasterSessionList(), {});
            return;
        }
        if (command != "getpaymasteroffers" || pending) {
            ++unexpected;
            callback({}, "unexpected RPC or overlapping preview");
            return;
        }
        ++reads;
        pending = std::move(callback);
    });
    const auto tick = [&] { return QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection); };
    const auto reply = [&](const UniValue& result, const QString& error = QString{}) {
        auto callback = std::move(pending);
        pending = {};
        if (callback) callback(result, error);
    };
    UniValue available{UniValue::VARR};
    available.push_back(PaymasterOffer("Provider", std::string(64, 'b'), "user_paid", 2, 325, false, QDateTime::currentSecsSinceEpoch() + 60));
    auto rejected_offer = PaymasterOffer("Filtered provider", std::string(64, 'c'), "user_paid", 4, 325, false,
        available[0].find_value("expires_at").getInt<int64_t>() + 60, 100);
    rejected_offer.pushKV("eligible", false);
    rejected_offer.pushKV("fee_limit_reason", "percentage");
    rejected_offer.pushKV("maximum_service_fee_bps", 100);
    rejected_offer.pushKV("available_service_fee_cents", 100);
    available.push_back(rejected_offer);
    wallet->EnsureDDWallet();
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 99), 1000);
    form.setWalletModel(gui.walletModel.get());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    form.findChild<QRadioButton*>("feeFundingPaymaster")->setChecked(true);
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    amount->setText("3.25");
    QVERIFY(tick());
    QCOMPARE(reads, 0); // Hidden forms do not poll.
    form.show();
    auto* icon = form.findChild<QLabel*>("paymasterOfferStateIcon");
    auto* animation = client->findChild<QTimer*>("paymasterOfferIconTimer");
    QVERIFY(icon && animation);
    QVERIFY(tick());
    QCOMPARE(reads, 1);
    QVERIFY(pending);
    QVERIFY(animation->isActive());
    QVERIFY(!icon->pixmap(Qt::ReturnByValue).isNull());
    const QImage first_frame = icon->pixmap(Qt::ReturnByValue).toImage();
    QTRY_VERIFY(icon->pixmap(Qt::ReturnByValue).toImage() != first_frame);
    QCOMPARE(reads, 1); // Drawing the spinner never queries Core.
    client->setPrivacy(true);
    QVERIFY(!animation->isActive());
    QVERIFY(icon->isHidden());
    QVERIFY(icon->pixmap(Qt::ReturnByValue).isNull());
    client->setPrivacy(false);
    QVERIFY(animation->isActive());
    form.hide();
    QVERIFY(!animation->isActive());
    form.show();
    QVERIFY(animation->isActive());
    const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_OFFERS_SCREENSHOT");
    if (!screenshot.isEmpty()) {
        for (const QString& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
            QFile css(":/css/" + theme);
            QVERIFY(css.open(QIODevice::ReadOnly));
            form.setStyleSheet(QString::fromUtf8(css.readAll()));
            form.resize(900, 1100);
            QTest::qWait(100); // Repaint one animation frame in the new theme.
            QVERIFY(form.findChild<QFrame*>("paymasterOfferCheckFrame")->grab().save(screenshot + "-checking-" + theme + ".png"));
        }
    }
    QVERIFY(tick());
    QCOMPARE(reads, 1); // Coalesce while the RPC is still pending.
    reply(UniValue{UniValue::VARR});
    QVERIFY(!animation->isActive());
    QCOMPARE(icon->text(), QStringLiteral("—"));
    auto* status = form.findChild<QLabel*>("paymasterOffersStatus");
    auto* table = form.findChild<QTableWidget*>("paymasterOffers");
    QVERIFY(status->text().contains("No matching public Paymaster offer"));
    auto* updated = form.findChild<QLabel*>("paymasterOffersUpdated");
    QVERIFY(updated && updated->text().contains("Automatic check every 10 s"));
    QCOMPARE(table->rowCount(), 0);
    QVERIFY(tick());
    reply(available);
    QVERIFY(!animation->isActive());
    QCOMPARE(icon->text(), QStringLiteral("—"));
    QCOMPARE(status->text(), QStringLiteral("Matching Paymaster offers: 1"));
    QCOMPARE(table->rowCount(), 1); // A late announcement appears without a click.
    QCOMPARE(reads, 2);
    auto* cards = form.findChild<QFrame*>("paymasterOfferCardsFrame");
    auto* expiry = client->findChild<QTimer*>("paymasterOfferExpiryTimer");
    auto* countdown_timer = client->findChild<QTimer*>("paymasterOfferCountdownTimer");
    auto* choice = form.findChild<QRadioButton*>("paymasterOfferChoice0");
    QVERIFY(cards && expiry && expiry->isActive() && choice);
    QVERIFY(countdown_timer && countdown_timer->isActive());
    QCOMPARE(countdown_timer->interval(), 1000);
    QPointer<QWidget> original_card = form.findChild<QWidget*>("paymasterOfferCard0");
    QPointer<QWidget> original_excluded = form.findChild<QWidget*>("paymasterExcludedOfferCard0");
    QVERIFY(original_card);
    QVERIFY(original_excluded);
    auto* countdown = original_card->findChild<QLabel*>("paymasterOfferCountdown");
    auto* excluded_countdown = original_excluded->findChild<QLabel*>("paymasterOfferCountdown");
    QVERIFY(countdown && excluded_countdown);
    QVERIFY(countdown->text().startsWith("Expires in "));
    QVERIFY(countdown->toolTip().contains("may become unavailable before"));
    const auto remaining = [](const QLabel* label) {
        const auto parts = label->text().section(' ', -1).split(':');
        return parts.size() == 2 ? parts[0].toInt() * 60 + parts[1].toInt() : -1;
    };
    QCOMPARE(remaining(excluded_countdown) - remaining(countdown), 60);
    form.hide();
    QVERIFY(!countdown_timer->isActive());
    form.show();
    QVERIFY(countdown_timer->isActive());
    for (const QString& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
        QFile css(":/css/" + theme);
        QVERIFY(css.open(QIODevice::ReadOnly));
        form.setStyleSheet(QString::fromUtf8(css.readAll()));
        QCoreApplication::processEvents();
        const QRect geometry = cards->geometry();
        choice->setFocus();
        // Check the form's remembered focus, which must survive refreshes even
        // if Windows activates another application while the test is running.
        QTRY_COMPARE(form.focusWidget(), static_cast<QWidget*>(choice));
        QWidget* focus_before = form.focusWidget();
        const int seconds_before = remaining(countdown);
        const int reads_before = reads;
        const int deadline_interval = expiry->interval();
        QTRY_VERIFY(remaining(countdown) < seconds_before);
        QVERIFY(remaining(countdown) >= 0);
        QCOMPARE(remaining(excluded_countdown) - remaining(countdown), 60);
        QCOMPARE(reads, reads_before); // Countdown ticks never query Core.
        QCOMPARE(expiry->interval(), deadline_interval); // Never renew the expiry.
        QCOMPARE(form.findChild<QWidget*>("paymasterOfferCard0"), original_card.data());
        QCOMPARE(cards->geometry(), geometry);
        QCOMPARE(form.focusWidget(), focus_before);
        QVERIFY(choice->isChecked());
        QVERIFY(tick());
        QVERIFY(pending);
        QVERIFY(!cards->isHidden());
        QVERIFY(cards->isEnabled());
        QVERIFY(expiry->isActive());
        QCOMPARE(status->text(), QStringLiteral("Matching Paymaster offers: 1"));
        QVERIFY(!animation->isActive());
        QCoreApplication::processEvents();
        QCOMPARE(cards->geometry(), geometry);
        reply(available);
        QCoreApplication::processEvents();
        QCOMPARE(form.findChild<QWidget*>("paymasterOfferCard0"), original_card.data());
        QCOMPARE(form.findChild<QWidget*>("paymasterExcludedOfferCard0"), original_excluded.data());
        QCOMPARE(cards->geometry(), geometry);
        QVERIFY(choice->isChecked());
        QCOMPARE(form.focusWidget(), focus_before);
    }
    auto* refresh_offers = form.findChild<QPushButton*>("refreshPaymasterOffers");
    QVERIFY(refresh_offers && refresh_offers->isEnabled());
    refresh_offers->click();
    QVERIFY(pending);
    QVERIFY(!cards->isHidden());
    reply(available);
    QCOMPARE(form.findChild<QWidget*>("paymasterOfferCard0"), original_card.data());
    // The retained preview cannot outlive its expiry while a read is pending.
    QVERIFY(tick());
    QVERIFY(QMetaObject::invokeMethod(expiry, "timeout", Qt::DirectConnection));
    QVERIFY(original_card.isNull());
    QVERIFY(!countdown_timer->isActive());
    QVERIFY(!form.findChild<QLabel*>("paymasterOfferCountdown"));
    QCOMPARE(table->rowCount(), 0);
    reply(available);
    QCOMPARE(table->rowCount(), 0); // Expired generation cannot repopulate cards.
    QVERIFY(status->text().contains("expired"));
    QVERIFY(tick());
    reply(available);
    QVERIFY(form.findChild<QWidget*>("paymasterOfferCard0"));
    client->setPrivacy(true);
    QVERIFY(!countdown_timer->isActive());
    QVERIFY(!form.findChild<QLabel*>("paymasterOfferCountdown"));
    client->setPrivacy(false);
    QVERIFY(countdown_timer->isActive());
    QVERIFY(tick());
    reply({}, "node unavailable");
    QVERIFY(!animation->isActive());
    QCOMPARE(icon->text(), QStringLiteral("!"));
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("error"));
    QVERIFY(status->text().contains("could not be checked"));
    QCOMPARE(table->rowCount(), 0);
    QVERIFY(!form.findChild<QWidget*>("paymasterOfferCard0"));
    QCOMPARE(dialogs, 0); // Background failures never open repetitive modals.
    QVERIFY(tick());
    reply(UniValue{UniValue::VOBJ});
    QVERIFY(status->text().contains("malformed"));
    QCOMPARE(dialogs, 0);
    QVERIFY(tick());
    amount->setText("4.00");
    QVERIFY(!animation->isActive());
    QCOMPARE(icon->text(), QStringLiteral("↻"));
    reply(available);
    QCOMPARE(table->rowCount(), 0); // Late response for the old amount is discarded.
    amount->setText("3.25");
    const int before = reads;
    client->setPrivacy(true);
    QVERIFY(tick());
    client->setPrivacy(false);
    form.findChild<QRadioButton*>("feeFundingDgb")->setChecked(true);
    QVERIFY(tick());
    form.findChild<QRadioButton*>("feeFundingPaymaster")->setChecked(true);
    amount->clear();
    QVERIFY(tick());
    QCOMPARE(reads, before);
    amount->setText("3.25");
    QVERIFY(tick());
    QVERIFY(pending);
    form.setWalletModel(nullptr);
    QVERIFY(!animation->isActive());
    QVERIFY(icon->isHidden());
    reply(available);
    QCOMPARE(table->rowCount(), 0); // Old wallet results cannot repopulate the view.
    QVERIFY(!countdown_timer->isActive());
    form.setWalletModel(gui.walletModel.get());
    client->setPaymasterSessionForTesting("CREATED", "none", true, {}, 0);
    const int active_reads = reads;
    QVERIFY(tick());
    QCOMPARE(reads, active_reads); // No offer refresh during a payment/session.
    QCOMPARE(unexpected, 0);
    QCOMPARE(dialogs, 0);
}

void PaymasterWidgetTests::paymasterOperatorDelayedStartup_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* outcome : {"ready", "initial_error", "operator_error", "malformed_operator", "client_status_error", "wallet_close"}) {
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
    }
}

void PaymasterWidgetTests::paymasterOperatorDelayedStartup()
{
    QFETCH(QString, outcome);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto* action = panel->findChild<QPushButton*>("paymasterOperatorNextAction");
    auto* pause = panel->findChild<QPushButton*>("paymasterOperatorPause");
    auto* headline = panel->findChild<QLabel*>("paymasterOperatorHeadline");
    auto* hint = panel->findChild<QLabel*>("paymasterOperatorHint");
    auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* loading = panel->findChild<QWidget*>("paymasterOperatorLoading");
    auto* progress = panel->findChild<QProgressBar*>("paymasterOperatorProgress");
    auto* step_label = panel->findChild<QLabel*>("paymasterOperatorLoadingStep");
    auto* timer = panel->findChild<QTimer*>("paymasterOperatorProgressTimer");
    QVERIFY(action && pause && headline && hint && tabs && loading && progress && step_label && timer);
    QVERIFY(loading->isHidden());
    QVERIFY(!timer->isActive());
    UniValue info;
    QVERIFY(info.read(R"({"wallet_eligible":true,"settings_present":true,"enabled":true,"running":false,"ready":true,
        "wallet_locked":false,"pool_ready":true,"operation_mode":"automatic","autostart":false,"service_state":"stopped",
        "service_queue":{"waiting_requests":0,"waiting_submits":0},"readiness_errors":[],
        "pool":{"entries":8,"reserved":0,"admission_dgb":3,"admission_carriers":3,"operational_dgb":1,"operational_carriers":1,"complete_operational_slots":1},
        "policy":{"funding_models":["user_paid"],"sponsorship_scope":"public","fee_rate_bps":50,"min_amount_cents":100,
        "max_amount_cents":100000,"quote_ttl":60,"maximum_network_fee_dgb_satoshis":20000000}})"));
    info.pushKV("provider_id", std::string(64, 'a'));
    UniValue safety;
    QVERIFY(safety.read(R"({"configured":true,"policy":{
        "user_paid":{"maximum_network_fee_per_transaction_satoshis":20000000,"maximum_reserved_network_fee_satoshis":50000000,
        "maximum_network_fee_per_hour_satoshis":100000000,"maximum_network_fee_per_day_satoshis":500000000,
        "maximum_completed_per_hour":10,"maximum_completed_per_day":100},
        "public_sponsored":{"maximum_network_fee_per_transaction_satoshis":0,"maximum_reserved_network_fee_satoshis":0,
        "maximum_network_fee_per_hour_satoshis":0,"maximum_network_fee_per_day_satoshis":0,"maximum_completed_per_hour":0,"maximum_completed_per_day":0},
        "restricted_sponsored":{"maximum_network_fee_per_transaction_satoshis":0,"maximum_reserved_network_fee_satoshis":0,
        "maximum_network_fee_per_hour_satoshis":0,"maximum_network_fee_per_day_satoshis":0,"maximum_completed_per_hour":0,"maximum_completed_per_day":0},
        "maximum_active_quotes_total":16,"maximum_active_quotes_per_netgroup":4,"maximum_active_quotes_per_recipient":2,
        "maximum_quote_requests_per_netgroup_per_minute":10,"updated_at":1}})"));
    UniValue usage;
    QVERIFY(usage.read(R"({"reserved_network_fee_satoshis":0,"spent_network_fee_last_hour_satoshis":0,"spent_network_fee_last_day_satoshis":0,
        "active_quotes":0,"completed_last_hour":0,"completed_last_day":0,"can_accept_minimum_quote":true,"errors":[]})"));
    for (const auto* name : {"user_paid", "public_sponsored", "restricted_sponsored"})
        safety.pushKV(name, usage);
    const auto liquidity = PaymasterLiquidityStatus("ready", true, true, 0);
    auto provider = info;
    provider.pushKV("liquidity", liquidity);
    UniValue transport;
    QVERIFY(transport.read(R"({"listener_ready":true,"outbound_in_use":0,"outbound_limit":1,"inbound_in_use":0,"inbound_limit":16,"queued":0})"));
    provider.pushKV("transport", transport);
    UniValue snapshot;
    QVERIFY(snapshot.read(R"({"schema_version":1,"unlocked_until":0,"diagnostics":[
        {"code":"PAYMASTER_LOCAL_READY","state":"ready","action":"start","area":"service"}]})"));
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("safety", safety);
    DigiDollarPaymasterWidget::RpcCallback pending;
    QString pending_command;
    QStringList reads;
    panel->setAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, DigiDollarPaymasterWidget::RpcCallback callback) {
        QVERIFY(!pending);
        QVERIFY(command.rfind("get", 0) == 0); // Loading never writes a policy or starts service.
        pending_command = QString::fromStdString(command);
        reads.push_back(pending_command);
        pending = std::move(callback);
    });
    panel->refreshStatus();
    QStringList displayed_steps;
    for (int step = 0; pending && step < 10; ++step) {
        if (pending_command == QLatin1String("getpaymasterfinancestatus")) {
            // Capital/finance is a serialized read; it must not erase the
            // already validated operator status or pretend it needs setup.
            QVERIFY(loading->isHidden());
            QVERIFY(!action->isEnabled());
            auto callback = std::move(pending);
            pending = {};
            callback(PaymasterOverviewFinance(), {});
            continue;
        }
        // Keep the callback pending across event processing, just like a slow
        // real wallet RPC. Synchronous snapshot tests cannot observe this gap.
        QCoreApplication::processEvents();
        QVERIFY(!action->isEnabled());
        QVERIFY(!pause->isEnabled());
        QCOMPARE(headline->text(), QStringLiteral("Reading provider status…"));
        QCOMPARE(action->text(), QStringLiteral("Please wait…"));
        QVERIFY(hint->text().contains("automatically"));
        QVERIFY(hint->text().contains("does not start or stop the provider"));
        QVERIFY(hint->text().contains("public announcements"));
        QVERIFY(!loading->isHidden());
        QVERIFY(timer->isActive());
        QCOMPARE(progress->minimum(), 0);
        QCOMPARE(progress->maximum(), 0); // Activity, never an invented percentage.
        const QString displayed = step_label->text().section(" (", 0, 0);
        QVERIFY(!displayed.isEmpty());
        QVERIFY(!displayed.contains("getpaymaster"));
        QVERIFY(!displayed_steps.contains(displayed));
        displayed_steps << displayed;
        QCOMPARE(progress->accessibleDescription(), step_label->text());
        if (step == 0 && outcome == QLatin1String("ready")) {
            const auto text_before = step_label->text();
            QTRY_VERIFY(step_label->text() != text_before); // Visible activity during a delayed reply.
            QCOMPARE(reads.size(), 1);                      // The display timer never polls Core.
            panel->setPrivacy(true);
            QVERIFY(loading->isHidden());
            QVERIFY(step_label->text().isEmpty());
            QVERIFY(!timer->isActive());
            panel->setPrivacy(false);
            QVERIFY(!loading->isHidden());
            QVERIFY(timer->isActive());
            QCOMPARE(reads.size(), 1);
        }
        if (step == 1 && outcome == QLatin1String("ready")) {
            const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_LOADING_SCREENSHOT");
            if (!screenshot.isEmpty()) {
                panel->setObjectName("paymasterWidget");
                panel->resize(1100, 700);
                for (const auto& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
                    QFile css(":/css/" + theme);
                    QVERIFY(css.open(QIODevice::ReadOnly));
                    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
                    panel->show();
                    QCoreApplication::processEvents();
                    QVERIFY(loading->isVisible());
                    QVERIFY(panel->grab().save(screenshot + "-" + theme + ".png"));
                }
            }
        }
        const QString command = pending_command;
        auto callback = std::move(pending);
        pending = {};
        if (outcome == QLatin1String("wallet_close") && command == QLatin1String("getpaymasteroperatorinfo")) {
            panel->setWalletModel(nullptr);
            callback(snapshot, {});
            QVERIFY(!pending);
            QVERIFY(!headline->text().contains("Ready to start"));
            QVERIFY(loading->isHidden());
            QVERIFY(step_label->text().isEmpty());
            QVERIFY(!timer->isActive());
            return;
        }
        if (command == QLatin1String("getpaymasterinfo"))
            callback(info, outcome == QLatin1String("initial_error") ? "provider status unavailable" : QString{});
        else if (command == QLatin1String("getpaymasterliquiditystatus"))
            callback(liquidity, {});
        else if (command == QLatin1String("getpaymasterpoolinfo"))
            callback(PaymasterLiquidityPoolStatus(), {});
        else if (command == QLatin1String("getpaymastersafetystatus"))
            callback(safety, {});
        else if (command == QLatin1String("getpaymasterclientsafetystatus"))
            callback(PaymasterClientSafetyStatus(), outcome == QLatin1String("client_status_error") ? "client status unavailable" : QString{});
        else if (command == QLatin1String("getpaymasteroperatorinfo")) {
            callback(outcome == QLatin1String("malformed_operator") ? UniValue{} : snapshot,
                     (outcome == QLatin1String("operator_error") || outcome == QLatin1String("initial_error")) ? "operator status unavailable" : QString{});
        } else
            QFAIL("Unexpected startup RPC");
    }
    QVERIFY(!pending);
    QCOMPARE(reads.count(QStringLiteral("getpaymasteroperatorinfo")), 1);
    QCOMPARE(reads.size(), outcome == QLatin1String("initial_error") || outcome == QLatin1String("operator_error") || outcome == QLatin1String("malformed_operator") ? 1 : 2);
    QVERIFY(loading->isHidden());
    QVERIFY(step_label->text().isEmpty());
    QVERIFY(!timer->isActive());
    QVERIFY(action->isEnabled());
    QCOMPARE(tabs->currentIndex(), 0); // No Settings navigation or setup wizard.
    QVERIFY(!panel->findChild<QWidget*>("paymasterSetupChoice")->isVisible());
    if (outcome == QLatin1String("initial_error") || outcome == QLatin1String("operator_error") || outcome == QLatin1String("malformed_operator")) {
        QCOMPARE(action->text(), QStringLiteral("Refresh status"));
        QVERIFY(!headline->text().contains("Ready to start"));
    } else {
        bool finance_summary{false};
        for (auto* label : panel->findChildren<QLabel*>()) {
            QVERIFY(!label->text().contains("finance ledger has not been initialized"));
            QVERIFY(!label->text().contains("Open finances to load income and costs"));
            finance_summary |= label->text().contains("All time · confirmed");
        }
        QVERIFY(finance_summary);
        QCOMPARE(action->text(), QStringLiteral("Start provider…"));
        QVERIFY(headline->text().contains("Ready to start"));
        QVERIFY(hint->text().contains("do not need to repeat setup"));
    }
    if (outcome == QLatin1String("ready")) {
        const QString ready_headline = headline->text();
        const QString ready_hint = hint->text();
        for (int refresh = 0; refresh < 3; ++refresh) {
            panel->refreshStatus();
            QVERIFY(pending);
            QCoreApplication::processEvents();
            QCOMPARE(headline->text(), ready_headline);
            QCOMPARE(hint->text(), ready_hint);
            QCOMPARE(action->text(), QStringLiteral("Start provider…"));
            QVERIFY(loading->isHidden());
            QVERIFY(timer->isActive()); // Local elapsed-time updates can expose a slow read.
            QVERIFY(!action->isEnabled());
            QVERIFY(!pause->isEnabled());
            const int before = reads.size();
            if (refresh == 0) QTRY_VERIFY_WITH_TIMEOUT(!loading->isHidden(), 3000);
            QCOMPARE(reads.size(), before); // The display timer never polls Core.
            panel->refreshStatus();
            QCOMPARE(reads.size(), before); // No overlapping poll.
            auto callback = std::move(pending);
            pending = {};
            callback(snapshot, refresh == 2 ? QStringLiteral("connection lost") : QString{});
            if (refresh < 2) {
                QVERIFY(pending);
                QCOMPARE(pending_command, QStringLiteral("getpaymasterfinancestatus"));
                auto finance_callback = std::move(pending);
                pending = {};
                finance_callback(PaymasterOverviewFinance(), {});
            }
        }
        QVERIFY(!headline->text().contains("Ready to start"));
        QCOMPARE(action->text(), QStringLiteral("Refresh status"));
        panel->refreshStatus();
        QVERIFY(pending);
        QVERIFY(!loading->isHidden()); // A failed refresh invalidates the cached state.
        QCOMPARE(headline->text(), QStringLiteral("Reading provider status…"));
        auto callback = std::move(pending);
        pending = {};
        callback(snapshot, {});
        QVERIFY(pending);
        auto finance_callback = std::move(pending);
        pending = {};
        finance_callback(PaymasterOverviewFinance(), {});
        QCOMPARE(headline->text(), ready_headline);
        QVERIFY(loading->isHidden());
    }
}

void PaymasterWidgetTests::paymasterConnectionLayout_data()
{
    QTest::addColumn<QString>("theme");
    QTest::addColumn<QSize>("window_size");
    QTest::addColumn<QString>("page_name");
    for (const auto& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
        for (const auto* page : {"paymasterConnectionPage", "paymasterManagementPage", "paymasterAutomationPage", "paymasterSettingsHome", "paymasterLifecyclePage", "paymasterLiquidityPage", "paymasterSafetyPolicyPage", "paymasterConfigurationPage", "paymasterDiagnosticsPage"}) {
            const auto name = QString::fromLatin1(page);
            const auto prefix = theme + "_" + name;
            QTest::newRow(qPrintable(prefix + "_narrow")) << theme << QSize(900, 620) << name;
            QTest::newRow(qPrintable(prefix + "_wide")) << theme << QSize(1280, 900) << name;
        }
    }
}

void PaymasterWidgetTests::paymasterConnectionLayout()
{
    QFETCH(QString, theme);
    QFETCH(QSize, window_size);
    QFETCH(QString, page_name);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    if (page_name == QLatin1String("paymasterDiagnosticsPage")) {
        auto snapshot = GuidedOperatorSnapshot();
        auto provider = snapshot.find_value("provider");
        provider.pushKV("endpoint", "pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion:12025");
        snapshot.pushKV("provider", provider);
        panel->setOperatorStatusForTesting(snapshot);
    }
    auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* scroll = panel->findChild<QScrollArea*>(page_name);
    auto* prerequisites = panel->findChild<QPushButton*>("paymasterPrerequisitesToggle");
    auto* runtime = panel->findChild<QPushButton*>("paymasterRuntimeSettingsToggle");
    auto* backup = panel->findChild<QGroupBox*>("paymasterOverviewBackupNotice");
    QVERIFY(tabs && settings && scroll && prerequisites && runtime && backup);
    QCOMPARE(settings->count(), 9);
    auto* operation = panel->findChild<QWidget*>("paymasterOverviewPage");
    auto* administration = panel->findChild<QWidget*>("paymasterManagementPage");
    auto* connection = panel->findChild<QWidget*>("paymasterConnectionPage");
    QVERIFY(operation && administration && connection);
    auto* lifecycle = panel->findChild<QWidget*>("paymasterLifecyclePage");
    QVERIFY(lifecycle);
    for (const auto* name : {"paymasterOperatorStop", "paymasterOperatorRetire", "paymasterLifecycleStart", "paymasterLifecyclePause", "paymasterRetirementSummary"}) {
        auto* control = panel->findChild<QWidget*>(name);
        QVERIFY(control && lifecycle->isAncestorOf(control));
        QVERIFY(!panel->findChild<QWidget*>("paymasterLiquidityPage")->isAncestorOf(control));
        QVERIFY(!operation->isAncestorOf(control));
        QVERIFY(!connection->isAncestorOf(control));
    }
    QVERIFY(operation->isAncestorOf(panel->findChild<QPushButton*>("paymasterOperatorPause")));
    QVERIFY(operation->isAncestorOf(panel->findChild<QPushButton*>("paymasterOperatorNextAction")));
    QVERIFY(operation->isAncestorOf(panel->findChild<QPushButton*>("paymasterOperatorStart")));
    QVERIFY(administration->isAncestorOf(backup));
    QVERIFY(connection->isAncestorOf(prerequisites));
    auto* automation = panel->findChild<QWidget*>("paymasterAutomationPage");
    QVERIFY(automation && automation->isAncestorOf(runtime));
    auto* contents = scroll->widget();
    QVERIFY(scroll->widgetResizable());
    QVERIFY(!contents->autoFillBackground());
    QVERIFY(!scroll->viewport()->autoFillBackground());
    auto* column = contents->findChild<QWidget*>("paymasterPageColumn");
    QVERIFY(column && column->layout());
    auto* column_layout = qobject_cast<QVBoxLayout*>(column->layout());
    QVERIFY(column_layout);
    // Exercise every card, including a pending backup reminder, without RPC.
    backup->show();
    for (int i = 0; i < tabs->count(); ++i)
        tabs->widget(i)->setEnabled(true);
    tabs->setCurrentWidget(settings);
    settings->setCurrentWidget(scroll);
    panel->resize(window_size);
    panel->show();
    QVERIFY(QTest::qWaitForWindowExposed(panel.get()));
    QTRY_COMPARE(contents->width(), scroll->viewport()->width());

    const auto verify_layout = [&] {
        QCoreApplication::processEvents();
        QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);
        QWidget* previous{nullptr};
        for (int i = 0; i < column_layout->count(); ++i) {
            auto* widget = column_layout->itemAt(i)->widget();
            if (!widget || widget->isHidden()) continue;
            // Responsive reserve cards post a new layout request after their
            // column count changes. Check the settled geometry, not that event.
            QTRY_VERIFY2(widget->height() >= widget->minimumSizeHint().height(),
                         qPrintable(QStringLiteral("%1: height %2, minimum %3")
                             .arg(widget->objectName()).arg(widget->height()).arg(widget->minimumSizeHint().height())));
            if (previous) QVERIFY2(widget->y() > previous->geometry().bottom(), qPrintable(widget->objectName()));
            if (auto* label = qobject_cast<QLabel*>(widget); label && label->wordWrap()) {
                QVERIFY2(label->height() >= label->heightForWidth(label->width()), qPrintable(label->objectName()));
            }
            previous = widget;
        }
        if (page_name == "paymasterLifecyclePage") {
            for (auto* label : column->findChildren<QLabel*>()) {
                if (label->isVisible() && label->wordWrap())
                    QVERIFY2(label->height() >= label->heightForWidth(label->width()), qPrintable(label->text()));
            }
        }
        // The last action must be reachable by scrolling, including after
        // changing the window size or expanding a formerly hidden section.
        QVERIFY(previous);
        scroll->ensureWidgetVisible(previous);
        QCoreApplication::processEvents();
        const QRect last_rect(previous->mapTo(scroll->viewport(), QPoint{}), previous->size());
        QVERIFY(scroll->viewport()->rect().intersects(last_rect));
    };
    verify_layout();
    const int collapsed_height = contents->height();
    if (page_name == "paymasterConnectionPage" || page_name == "paymasterAutomationPage") {
        (page_name == "paymasterConnectionPage" ? prerequisites : runtime)->setChecked(true);
        QCoreApplication::processEvents();
        QVERIFY(contents->height() >= collapsed_height);
        if (page_name == "paymasterAutomationPage")
            QVERIFY(panel->findChild<QWidget*>("paymasterRuntimeSettingsPanel")->isVisibleTo(scroll));
        else
            QVERIFY(prerequisites->isChecked()); // Content may fit after wallet tools moved to their own page.
    }
    verify_layout();
    panel->resize(QSize(1050, 700));
    QTRY_COMPARE(contents->width(), scroll->viewport()->width());
    verify_layout();
    settings->setCurrentIndex(0);
    settings->setCurrentWidget(scroll);
    verify_layout();
    runtime->setChecked(false);
    prerequisites->setChecked(false);
    verify_layout();
    const QColor expected = theme == "dark" ? QColor("#0b2419") : QColor("#eef9f2");
    QCOMPARE(contents->palette().color(QPalette::Window), expected);
    const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_CONNECTION_SCREENSHOT");
    if (!screenshot.isEmpty()) {
        scroll->verticalScrollBar()->setValue(0);
        QVERIFY(panel->grab().save(screenshot + "-" + QTest::currentDataTag() + ".png"));
    }
}

void PaymasterWidgetTests::paymasterOperationControllerRecoversWithoutDuplicateApproval()
{
    using Phase = PaymasterOperationController::Phase;
    PaymasterOperationController controller;
    controller.reset(7);
    QVERIFY(controller.begin(QStringLiteral("Restore"), 7));
    QVERIFY(!controller.begin(QStringLiteral("Duplicate"), 7));
    controller.review(UniValue{UniValue::VOBJ});
    controller.execute();
    controller.accepted();
    UniValue snapshot;
    QVERIFY(snapshot.read(R"({"provider":{"pool_ready":false,"start_requested":false,
        "active_operations":[{"state":"pending_confirmation","error":"","confirmations":0,"required_confirmations":1}]},
        "diagnostics":[]})"));
    QVERIFY(!controller.observe(snapshot, 6, 100));
    QVERIFY(controller.stale(100));
    QVERIFY(controller.observe(snapshot, 7, 100));
    QCOMPARE(controller.phase, Phase::Waiting);
    QCOMPARE(controller.required_confirmations, 1);
    QCOMPARE(controller.completed_confirmations, 0);
    QVERIFY(!controller.begin(QStringLiteral("Duplicate"), 7));
    QVERIFY(!controller.stale(130));
    QVERIFY(controller.stale(131));
    UniValue provider = snapshot.find_value("provider");
    UniValue pending_creation;
    QVERIFY(pending_creation.read(R"([{"state":"pending_creation","error":"","confirmations":0,"required_confirmations":1}])"));
    provider.pushKV("enabled", false);
    snapshot.pushKV("provider", provider);
    QVERIFY(controller.observe(snapshot, 7, 131));
    QCOMPARE(controller.phase, Phase::Waiting); // A sent transaction can confirm while paused.
    provider.pushKV("active_operations", pending_creation);
    snapshot.pushKV("provider", provider);
    QVERIFY(controller.observe(snapshot, 7, 131));
    QCOMPARE(controller.phase, Phase::Blocked);
    QVERIFY(controller.error.contains("PROVIDER_DISABLED"));
    provider.pushKV("enabled", true);
    provider.pushKV("wallet_locked", true);
    snapshot.pushKV("provider", provider);
    QVERIFY(controller.observe(snapshot, 7, 131));
    QCOMPARE(controller.phase, Phase::Blocked);
    QVERIFY(controller.error.contains("WALLET_LOCKED"));
    provider.pushKV("wallet_locked", false);
    provider.pushKV("last_service_error", "PAYMASTER_MAINTENANCE_FEE_EXCEEDED");
    snapshot.pushKV("provider", provider);
    QVERIFY(controller.observe(snapshot, 7, 132));
    QCOMPARE(controller.phase, Phase::Blocked);
    QCOMPARE(controller.error, QStringLiteral("PAYMASTER_MAINTENANCE_FEE_EXCEEDED"));
    // A fee error for future refill must not stop an already saved transaction
    // from being displayed as awaiting confirmation.
    UniValue confirming;
    QVERIFY(confirming.read(R"([{"state":"pending_confirmation","error":"","confirmations":0,"required_confirmations":1}])"));
    provider.pushKV("active_operations", confirming);
    snapshot.pushKV("provider", provider);
    QVERIFY(controller.observe(snapshot, 7, 132));
    QCOMPARE(controller.phase, Phase::Waiting);
    QCOMPARE(controller.required_confirmations, 1);
    provider.pushKV("last_service_error", "");
    provider.pushKV("pool_ready", true);
    provider.pushKV("active_operations", UniValue{UniValue::VARR});
    snapshot.pushKV("provider", provider);
    QVERIFY(controller.observe(snapshot, 7, 132));
    QCOMPARE(controller.phase, Phase::Complete);
    QVERIFY(controller.begin(QStringLiteral("Next task"), 7));
    controller.reset(8);
    QVERIFY(!controller.observe(snapshot, 7, 133));
    QCOMPARE(controller.phase, Phase::Idle);
}

void PaymasterWidgetTests::paymasterOperationFundingReviewIsBounded()
{
    UniValue approved;
    QVERIFY(approved.read(R"({"admission_dgb_satoshis_each":10000000,"operational_dgb_satoshis_each":20000000,
        "carrier_cents_each":100,"maximum_fee_satoshis":20000000,"admission_dgb_slots":3,"operational_dgb_slots":1,
        "admission_carrier_slots":3,"operational_carrier_slots":1,"total_output_satoshis":50000000,
        "total_carrier_cents":400,"maximum_total_fee_satoshis":40000000,"missing_admission_dgb_slots":3,
        "missing_operational_dgb_slots":1,"missing_admission_carrier_slots":3,"missing_operational_carrier_slots":1})"));
    QVERIFY(PaymasterOperationController::fundingWithinApproval(approved, approved));
    for (const auto* field : {"total_output_satoshis", "total_carrier_cents", "maximum_total_fee_satoshis",
                              "maximum_fee_satoshis", "operational_carrier_slots", "carrier_cents_each"}) {
        UniValue changed = approved;
        changed.pushKV(field, approved.find_value(field).getInt<int64_t>() + 1);
        QVERIFY(!PaymasterOperationController::fundingWithinApproval(approved, changed));
        changed.pushKV(field, -1);
        QVERIFY(!PaymasterOperationController::fundingWithinApproval(approved, changed));
    }
    UniValue reduced = approved;
    reduced.pushKV("missing_admission_dgb_slots", 0);
    reduced.pushKV("total_output_satoshis", 20000000);
    QVERIFY(PaymasterOperationController::fundingWithinApproval(approved, reduced));
    QVERIFY(!PaymasterOperationController::fundingWithinApproval(UniValue{}, approved));

    UniValue snapshot;
    QVERIFY(snapshot.read(R"({"provider":{"policy":{"funding_models":["user_paid"]},"liquidity":{"policy":{
        "target_admission_dgb":5,"target_operational_dgb":2,"target_admission_carriers":4,"target_operational_carriers":0,
        "automatic_replenishment":false,"paid_maintenance_approved":false,
        "maximum_maintenance_fee_per_transaction_satoshis":9007199254740993,
        "maximum_maintenance_fee_per_hour_satoshis":0,"maximum_maintenance_fee_per_day_satoshis":0}}}})"));
    auto proposal = PaymasterOperationController::restorationPolicy(snapshot);
    QCOMPARE(proposal.find_value("target_operational_carriers").getInt<int>(), 1);
    QCOMPARE(proposal.find_value("target_admission_carriers").getInt<int>(), 4);
    QCOMPARE(proposal.find_value("target_admission_dgb").getInt<int>(), 5);
    QCOMPARE(proposal.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>(), int64_t{9007199254740993});
    QVERIFY(proposal.find_value("automatic_replenishment").isFalse());
    QVERIFY(proposal.find_value("paid_maintenance_approved").isFalse());
    // A proposal neither writes the saved zero nor adds DD reserves to sponsoring.
    QCOMPARE(snapshot.find_value("provider").find_value("liquidity").find_value("policy").find_value("target_operational_carriers").getInt<int>(), 0);
    auto provider = snapshot.find_value("provider");
    UniValue policy; QVERIFY(policy.read(R"({"funding_models":["sponsored"]})"));
    provider.pushKV("policy", policy); snapshot.pushKV("provider", provider);
    proposal = PaymasterOperationController::restorationPolicy(snapshot);
    QCOMPARE(proposal.find_value("target_operational_carriers").getInt<int>(), 0);
}

void PaymasterWidgetTests::paymasterDeferredStartIntentIsWalletScoped()
{
    DigiDollar::Paymaster::Manager manager{true};
    const auto provider = uint256S(std::string(64, 'a'));
    const auto other = uint256S(std::string(64, 'b'));
    QVERIFY(!manager.RequestProviderStart("wallet", provider));
    QVERIFY(manager.TryBeginProviderWork("wallet", provider, false));
    QVERIFY(manager.RequestProviderStart("wallet", provider));
    QVERIFY(manager.HasRequestedProviderStart("wallet", provider));
    QVERIFY(!manager.HasRequestedProviderStart("wallet", other));
    QVERIFY(!manager.HasRequestedProviderStart("other-wallet", provider));
    QVERIFY(manager.CompleteProviderStart("wallet", provider));
    QVERIFY(!manager.HasRequestedProviderStart("wallet", provider));
    manager.EndProviderWork("wallet");
    manager.StopProvider("wallet");
    QVERIFY(manager.TryBeginProviderWork("wallet", provider, false));
    QVERIFY(manager.RequestProviderStart("wallet", provider));
    manager.EndProviderWork("wallet");
    manager.StopProvider("wallet");
    QVERIFY(!manager.HasRequestedProviderStart("wallet", provider));
    QVERIFY(manager.TryBeginProviderWork("wallet", provider, false));
    QVERIFY(manager.RequestProviderStart("wallet", provider));
    manager.EndProviderWork("wallet");
    manager.SetEnabled(false);
    QVERIFY(!manager.HasRequestedProviderStart("wallet", provider));
}

void PaymasterWidgetTests::paymasterOperatorNavigationAndVisibleTasks()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    QVERIFY(!panel->findChild<QPushButton*>("paymasterImportConnectionCheck"));
    const auto* connection_help = panel->findChild<QLabel*>("paymasterConnectionHelp");
    QVERIFY(connection_help);
    QVERIFY(connection_help->text().contains("checkpaymasterendpoint"));
    QVERIFY(connection_help->text().contains("Tor"));
    QTimer::singleShot(0, [] {
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) dialog->button(QMessageBox::Yes)->click();
    });
    panel->findChild<QPushButton*>("paymasterChooseExpertSetup")->click();
    auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* navigation = panel->findChild<QListWidget*>("paymasterNavigation");
    auto* selector = panel->findChild<QComboBox*>("paymasterNavigationSelect");
    QVERIFY(tabs && settings && navigation && selector);
    QCOMPARE(navigation->count(), 4);
    QCOMPARE(selector->count(), 4);
    panel->resize(760, 650);
    panel->show();
    QCoreApplication::processEvents();
    QVERIFY(navigation->isHidden());
    QVERIFY(selector->isVisible());
    panel->resize(1200, 750);
    QCoreApplication::processEvents();
    QVERIFY(navigation->isVisible());
    QVERIFY(selector->isHidden());
    QCOMPARE(tabs->count(), 4);
    QCOMPARE(settings->count(), 9);
    QCOMPARE(tabs->widget(0)->property("paymasterPageTitle").toString(), QStringLiteral("Overview"));
    QCOMPARE(tabs->widget(1)->property("paymasterPageTitle").toString(), QStringLiteral("Activity"));
    QVERIFY(panel->findChild<QPushButton*>("paymasterRestoreTask"));
    QVERIFY(panel->findChild<QPushButton*>("paymasterWithdrawTask"));
    QVERIFY(panel->findChild<QPushButton*>("paymasterReleaseTask"));
    QVERIFY(panel->findChild<QProgressBar*>("paymasterTaskProgress"));
    auto* fee = panel->findChild<QLineEdit*>("paymasterMaintenanceFeePerTransaction");
    QVERIFY(fee);
    QCOMPARE(fee->text(), QStringLiteral("0.50000000"));
    auto* technical = panel->findChild<QWidget*>("paymasterTechnicalDetails");
    QVERIFY(technical);
    QVERIFY(!technical->findChild<QPushButton*>("paymasterOperatorNextAction"));
    QVERIFY(!technical->findChild<QPushButton*>("paymasterOperatorPause"));

    auto* lifecycle = panel->findChild<QWidget*>("paymasterLifecyclePage");
    auto* link = panel->findChild<QPushButton*>("paymasterLiquidityLifecycleLink");
    auto* funds = panel->findChild<QWidget*>("paymasterLiquidityPage");
    QVERIFY(lifecycle && link && funds && funds->isAncestorOf(link));
    QCOMPARE(settings->widget(1), lifecycle); // First Settings destination, after its home page.
    auto* settings_home = panel->findChild<QWidget*>("paymasterSettingsHome");
    const auto menu = settings_home->findChildren<QPushButton*>();
    QCOMPARE(menu.size(), 7);
    QVERIFY(!panel->findChild<QPushButton*>("paymasterDiagnosticsPageLink"));
    QCOMPARE(menu.front()->accessibleName(), QStringLiteral("Start, pause & retire"));
    QCOMPARE(tabs->indexOf(funds), -1);
    QVERIFY(funds->isAncestorOf(panel->findChild<QCheckBox*>("paymasterSettingsRefill")));
    QVERIFY(panel->findChild<QWidget*>("paymasterAutomationPage")->isAncestorOf(
        panel->findChild<QCheckBox*>("paymasterSettingsAutostart")));
    tabs->setCurrentWidget(settings);
    for (int index = 0; index < menu.size(); ++index) {
        settings->setCurrentIndex(0);
        menu[index]->click();
        QCOMPARE(settings->currentWidget(), settings->widget(index + 1));
    }
    settings->setCurrentIndex(0);
    menu.front()->click();
    QCOMPARE(settings->currentWidget(), lifecycle);
    auto* column = lifecycle->findChild<QWidget*>("paymasterPageColumn");
    auto* back = qobject_cast<QPushButton*>(column->layout()->itemAt(0)->widget());
    QVERIFY(back && back->text() == "Back to settings");
    back->click();
    QCOMPARE(settings->currentWidget(), settings_home);
    SelectPaymasterPage(tabs, funds);
    link->click();
    QCOMPARE(tabs->currentWidget(), settings);
    QCOMPARE(settings->currentWidget(), lifecycle);
    panel->findChild<QPushButton*>("paymasterLifecycleOverviewLink")->click();
    QCOMPARE(tabs->currentIndex(), 0);
    auto* connection_page = panel->findChild<QWidget*>("paymasterConnectionPage");
    auto* diagnostic_link = panel->findChild<QPushButton*>("paymasterConnectionDiagnosticsLink");
    QVERIFY(connection_page && diagnostic_link && connection_page->isAncestorOf(diagnostic_link));
    SelectPaymasterPage(tabs, connection_page);
    diagnostic_link->click();
    QCOMPARE(settings->currentWidget()->objectName(), QStringLiteral("paymasterDiagnosticsPage"));
    panel->findChild<QPushButton*>("paymasterDiagnosticsBack")->click();
    QCOMPARE(settings->currentWidget(), connection_page);
}

namespace {
UniValue GuidedOperatorSnapshot()
{
    UniValue info;
    if (!info.read(R"({"wallet_eligible":true,"settings_present":true,"enabled":true,"running":false,"ready":true,
        "wallet_locked":false,"pool_ready":true,"operation_mode":"automatic","autostart":false,"service_state":"stopped",
        "service_queue":{"waiting_requests":0,"waiting_submits":0},"readiness_errors":[],
        "pool":{"entries":8,"reserved":0,"admission_dgb":3,"admission_carriers":3,"operational_dgb":1,"operational_carriers":1,"complete_operational_slots":1},
        "policy":{"funding_models":["user_paid"],"sponsorship_scope":"public","fee_rate_bps":50,"min_amount_cents":100,
        "max_amount_cents":100000,"quote_ttl":60,"maximum_network_fee_dgb_satoshis":20000000}})")) throw std::runtime_error("Invalid operator fixture");
    info.pushKV("provider_id", std::string(64, 'a'));
    auto offer = info.find_value("policy");
    offer.pushKV("policy_hash", std::string(64, 'b'));
    info.pushKV("policy", offer);
    UniValue safety;
    if (!safety.read(R"({"configured":true,"policy":{
        "user_paid":{"maximum_network_fee_per_transaction_satoshis":20000000,"maximum_reserved_network_fee_satoshis":50000000,
        "maximum_network_fee_per_hour_satoshis":100000000,"maximum_network_fee_per_day_satoshis":500000000,
        "maximum_completed_per_hour":10,"maximum_completed_per_day":100},
        "public_sponsored":{"maximum_network_fee_per_transaction_satoshis":0,"maximum_reserved_network_fee_satoshis":0,
        "maximum_network_fee_per_hour_satoshis":0,"maximum_network_fee_per_day_satoshis":0,"maximum_completed_per_hour":0,"maximum_completed_per_day":0},
        "restricted_sponsored":{"maximum_network_fee_per_transaction_satoshis":0,"maximum_reserved_network_fee_satoshis":0,
        "maximum_network_fee_per_hour_satoshis":0,"maximum_network_fee_per_day_satoshis":0,"maximum_completed_per_hour":0,"maximum_completed_per_day":0},
        "maximum_active_quotes_total":16,"maximum_active_quotes_per_netgroup":4,"maximum_active_quotes_per_recipient":2,
        "maximum_quote_requests_per_netgroup_per_minute":10,"updated_at":1}})")) throw std::runtime_error("Invalid operator fixture");
    UniValue usage;
    if (!usage.read(R"({"reserved_network_fee_satoshis":0,"spent_network_fee_last_hour_satoshis":0,"spent_network_fee_last_day_satoshis":0,
        "active_quotes":0,"completed_last_hour":0,"completed_last_day":0,"can_accept_minimum_quote":true,"errors":[]})")) throw std::runtime_error("Invalid operator fixture");
    for (const auto* name : {"user_paid", "public_sponsored", "restricted_sponsored"})
        safety.pushKV(name, usage);
    const auto liquidity = PaymasterLiquidityStatus("ready", true, true, 0);
    auto provider = info;
    provider.pushKV("liquidity", liquidity);
    UniValue transport;
    if (!transport.read(R"({"listener_ready":true,"outbound_in_use":0,"outbound_limit":1,"inbound_in_use":0,"inbound_limit":16,"queued":0})")) throw std::runtime_error("Invalid operator fixture");
    provider.pushKV("transport", transport);
    UniValue snapshot;
    if (!snapshot.read(R"({"schema_version":1,"unlocked_until":0,"diagnostics":[
        {"code":"PAYMASTER_LOCAL_READY","state":"ready","action":"start","area":"service"}]})")) throw std::runtime_error("Invalid operator fixture");
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("safety", safety);
    snapshot.pushKV("network", "regtest");
    snapshot.pushKV("wallet", "provider");
    snapshot.pushKV("wallet_generation", "loaded-provider");
    return snapshot;
}
}

void PaymasterWidgetTests::paymasterDiagnosticCommands_data()
{
    QTest::addColumn<QString>("network");
    QTest::addColumn<QString>("endpoint");
    QTest::addColumn<QString>("normalized");
    QTest::addColumn<QString>("hint");
    QTest::newRow("ipv4-main") << QStringLiteral("main") << QStringLiteral("8.8.8.8:12025") << QStringLiteral("8.8.8.8:12025") << QStringLiteral("outside");
    QTest::newRow("ipv6-test") << QStringLiteral("test") << QStringLiteral("[2606:4700:4700::1111]:12025") << QStringLiteral("[2606:4700:4700::1111]:12025") << QStringLiteral("outside");
    QTest::newRow("loopback-regtest") << QStringLiteral("regtest") << QStringLiteral("127.0.0.1:18450") << QStringLiteral("127.0.0.1:18450") << QStringLiteral("same computer");
    QTest::newRow("ipv6-loopback-regtest") << QStringLiteral("regtest") << QStringLiteral("[::1]:18450") << QStringLiteral("[::1]:18450") << QStringLiteral("same computer");
    const QString onion = QStringLiteral("pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion:12025");
    QTest::newRow("tor-main") << QStringLiteral("main") << onion << onion << QStringLiteral("-onion or -proxy");
    QTest::newRow("missing") << QStringLiteral("main") << QStringLiteral("") << QStringLiteral("") << QStringLiteral("");
    QTest::newRow("missing-port") << QStringLiteral("main") << QStringLiteral("8.8.8.8") << QStringLiteral("") << QStringLiteral("");
    QTest::newRow("zero-port") << QStringLiteral("main") << QStringLiteral("8.8.8.8:0") << QStringLiteral("") << QStringLiteral("");
    QTest::newRow("dns-name") << QStringLiteral("main") << QStringLiteral("example.org:12025") << QStringLiteral("") << QStringLiteral("");
    QTest::newRow("bad-onion") << QStringLiteral("main") << QStringLiteral("invalid.onion:12025") << QStringLiteral("") << QStringLiteral("");
    QTest::newRow("local-main") << QStringLiteral("main") << QStringLiteral("127.0.0.1:18450") << QStringLiteral("") << QStringLiteral("");
    QTest::newRow("private-ip") << QStringLiteral("regtest") << QStringLiteral("192.168.1.1:18450") << QStringLiteral("") << QStringLiteral("");
    QTest::newRow("command-injection") << QStringLiteral("main") << QStringLiteral("8.8.8.8:12025\"; echo injected") << QStringLiteral("") << QStringLiteral("");
    QTest::newRow("network-injection") << QStringLiteral("main; echo injected") << QStringLiteral("8.8.8.8:12025") << QStringLiteral("") << QStringLiteral("");
}

void PaymasterWidgetTests::paymasterDiagnosticCommands()
{
    QFETCH(QString, network);
    QFETCH(QString, endpoint);
    QFETCH(QString, normalized);
    QFETCH(QString, hint);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("endpoint", endpoint.toStdString());
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("network", network.toStdString());
    panel->setOperatorStatusForTesting(snapshot);
    auto* rpc = panel->findChild<QPlainTextEdit*>("paymasterDiagnosticRpc");
    auto* cli = panel->findChild<QPlainTextEdit*>("paymasterDiagnosticCli");
    auto* rpc_copy = panel->findChild<QPushButton*>("paymasterDiagnosticRpcCopy");
    auto* cli_copy = panel->findChild<QPushButton*>("paymasterDiagnosticCliCopy");
    auto* help = panel->findChild<QLabel*>("paymasterDiagnosticHint");
    QVERIFY(rpc && cli && rpc_copy && cli_copy && help);
    QVERIFY(rpc->isReadOnly() && cli->isReadOnly());
    if (normalized.isEmpty()) {
        QVERIFY(rpc->toPlainText().isEmpty() && cli->toPlainText().isEmpty());
        QVERIFY(!rpc_copy->isEnabled() && !cli_copy->isEnabled());
        return;
    }
    const auto command = QStringLiteral("checkpaymasterendpoint \"%1\"").arg(normalized);
    QCOMPARE(rpc->toPlainText(), command);
    QCOMPARE(cli->toPlainText(), QStringLiteral("digibyte-cli -chain=%1 %2").arg(network, command));
    QVERIFY(help->text().contains(hint));
    // Copy the exact command, with no label, newline, markup or execution.
    auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    settings->setEnabled(true);
    QVERIFY(rpc_copy->isEnabled() && cli_copy->isEnabled());
    rpc_copy->click();
    QCOMPARE(QApplication::clipboard()->text(), command);
    cli_copy->click();
    QCOMPARE(QApplication::clipboard()->text(), cli->toPlainText());
    QApplication::clipboard()->clear();
}

void PaymasterWidgetTests::paymasterDiagnosticRefreshAndPrivacy()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("endpoint", "127.0.0.1:18450");
    snapshot.pushKV("provider", provider);
    QStringList calls;
    bool fail{false};
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        calls << QString::fromStdString(method);
        if (method == "getpaymasteroperatorinfo") {
            if (fail) throw std::runtime_error("Diagnostic snapshot unavailable");
            return snapshot;
        }
        if (method == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        throw std::runtime_error("Unexpected diagnostic command");
    });
    panel->refreshStatus();
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* page = panel->findChild<QWidget*>("paymasterDiagnosticsPage");
    auto* rpc = panel->findChild<QPlainTextEdit*>("paymasterDiagnosticRpc");
    auto* cli = panel->findChild<QPlainTextEdit*>("paymasterDiagnosticCli");
    auto* copy = panel->findChild<QPushButton*>("paymasterDiagnosticRpcCopy");
    auto* refresh = panel->findChild<QPushButton*>("paymasterDiagnosticRefresh");
    auto* address = panel->findChild<QLabel*>("paymasterDiagnosticEndpoint");
    QVERIFY(pages && settings && page && rpc && cli && copy && refresh && address);
    SelectPaymasterPage(pages, page);
    QVERIFY(rpc->toPlainText().contains("127.0.0.1:18450"));
    provider.pushKV("endpoint", "[::1]:18460");
    snapshot.pushKV("provider", provider);
    refresh->click();
    QVERIFY(rpc->toPlainText().contains("[::1]:18460"));
    QCOMPARE(settings->currentWidget(), page);
    fail = true;
    refresh->click();
    QVERIFY(rpc->toPlainText().isEmpty() && cli->toPlainText().isEmpty());
    QVERIFY(!copy->isEnabled());
    QVERIFY(!address->text().contains("18460"));
    fail = false;
    refresh->click();
    QVERIFY(!rpc->toPlainText().isEmpty());
    panel->setPrivacy(true);
    QVERIFY(rpc->toPlainText().isEmpty() && cli->toPlainText().isEmpty());
    QVERIFY(!copy->isEnabled());
    QVERIFY(!address->text().contains("18460"));
    panel->setPrivacy(false);
    panel->refreshStatus();
    QVERIFY(!rpc->toPlainText().isEmpty());
    // A missing announcement must not fall back to the local bind address.
    provider.pushKV("endpoint", "");
    snapshot.pushKV("provider", provider);
    UniValue node_settings{UniValue::VOBJ};
    node_settings.pushKV("paymasterbind", "127.0.0.1:18460");
    snapshot.pushKV("node_settings", node_settings);
    panel->setOperatorStatusForTesting(snapshot);
    QVERIFY(rpc->toPlainText().isEmpty());
    QVERIFY(address->text().contains("No announced"));
    provider.pushKV("endpoint", "127.0.0.1:18450");
    snapshot.pushKV("provider", provider);
    panel->setOperatorStatusForTesting(snapshot);
    QVERIFY(!rpc->toPlainText().isEmpty());
    panel->setWalletModel(nullptr);
    QVERIFY(rpc->toPlainText().isEmpty() && cli->toPlainText().isEmpty());
    for (const auto& method : calls) QVERIFY(method.startsWith("get"));
}

void PaymasterWidgetTests::paymasterReserveSettingsRefresh()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("service_state", "active");
    snapshot.pushKV("provider", provider);
    QStringList commands;
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        commands << QString::fromStdString(method);
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        throw std::runtime_error("Unexpected navigation RPC");
    });
    panel->refreshStatus();
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* reserves = panel->findChild<QWidget*>("paymasterLiquidityPage");
    auto* timer = panel->findChild<QTimer*>("paymasterSetupStatusTimer");
    auto* fee = panel->findChild<QLineEdit*>("paymasterMaintenanceFeePerTransaction");
    auto* state = panel->findChild<QLabel*>("paymasterReserveState");
    QVERIFY(pages && settings && reserves && timer && fee && state);
    panel->resize(1050, 750);
    panel->show();
    SelectPaymasterPage(pages, reserves);
    QVERIFY(timer->isActive());
    QCOMPARE(timer->interval(), 2000);
    fee->setText("0.33000000");
    auto pool = provider.find_value("pool");
    pool.pushKV("complete_operational_slots", 2);
    provider.pushKV("pool", pool);
    snapshot.pushKV("provider", provider);
    commands.clear();
    QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    QVERIFY(commands.contains("getpaymasteroperatorinfo"));
    QCOMPARE(fee->text(), QStringLiteral("0.33000000"));
    QVERIFY(state->text().contains("Available payment reserves: 2"));
    QCOMPARE(CurrentPaymasterPage(pages), reserves);

    panel->findChild<QPushButton*>("paymasterReservesBudgetsLink")->click();
    QCOMPARE(settings->currentWidget()->objectName(), QStringLiteral("paymasterSafetyPolicyPage"));
    QVERIFY(!timer->isActive());
    panel->findChild<QPushButton*>("paymasterBudgetsReservesLink")->click();
    QCOMPARE(CurrentPaymasterPage(pages), reserves);
    QVERIFY(timer->isActive());
    QCOMPARE(fee->text(), QStringLiteral("0.33000000"));
    settings->setCurrentIndex(0);
    QVERIFY(!timer->isActive());
    panel->findChild<QPushButton*>("paymasterLiquidityPageLink")->click();
    QCOMPARE(CurrentPaymasterPage(pages), reserves);
    QVERIFY(timer->isActive());
    for (const auto& method : commands) QVERIFY(method.startsWith("get"));
    panel->setPrivacy(true);
    QCOMPARE(pages->currentIndex(), 0);
    QVERIFY(!settings->isEnabled());
    QVERIFY(!timer->isActive());
}

void PaymasterWidgetTests::paymasterConfigurationConflicts_data()
{
    QTest::addColumn<QString>("scenario");
    for (const auto* scenario : {"user_paid", "sponsored", "mixed", "inactive", "matching", "executable", "zero", "above"})
        QTest::newRow(scenario) << QString::fromLatin1(scenario);
}

void PaymasterWidgetTests::paymasterConfigurationConflicts()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    QTimer::singleShot(0, [] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) box->button(QMessageBox::Yes)->click();
    });
    panel->findChild<QPushButton*>("paymasterChooseExpertSetup")->click();
    int writes{0};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto offer = provider.find_value("policy");
    const bool paid = scenario != "sponsored" && scenario != "inactive";
    const bool sponsored = scenario == "sponsored" || scenario == "mixed" || scenario == "inactive";
    const int ceiling = scenario == "above" ? 10000000 : 50000000;
    const int paid_limit = scenario == "zero" ? 0 : scenario == "matching" ? ceiling :
        scenario == "executable" || scenario == "above" ? 20000000 : 5000000;
    const int sponsored_limit = scenario == "sponsored" ? 5000000 : sponsored ? ceiling : 0;
    UniValue models{UniValue::VARR};
    if (paid) models.push_back("user_paid");
    if (sponsored) models.push_back("sponsored");
    offer.pushKV("funding_models", models);
    offer.pushKV("maximum_network_fee_dgb_satoshis", ceiling);
    provider.pushKV("policy", offer);
    snapshot.pushKV("provider", provider);
    auto safety = snapshot.find_value("safety");
    auto limits = safety.find_value("policy");
    auto paid_limits = limits.find_value("user_paid");
    paid_limits.pushKV("maximum_network_fee_per_transaction_satoshis", paid_limit);
    limits.pushKV("user_paid", paid_limits);
    auto sponsored_limits = sponsored_limit > 0 ? paid_limits : limits.find_value("public_sponsored");
    sponsored_limits.pushKV("maximum_network_fee_per_transaction_satoshis", sponsored_limit);
    limits.pushKV("public_sponsored", sponsored_limits);
    safety.pushKV("policy", limits);
    snapshot.pushKV("safety", safety);
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method.rfind("get", 0) != 0) ++writes;
        return UniValue{UniValue::VOBJ};
    });
    panel->refreshStatus();

    auto* fee = panel->findChild<QSpinBox*>("paymasterPolicyMaximumNetworkFee");
    auto* paid_amount = panel->findChild<QLineEdit*>("paymasterSafetyUserPaidMaxNetworkFeePerTransaction");
    auto* sponsored_amount = panel->findChild<QLineEdit*>("paymasterSafetyPublicSponsoredMaxNetworkFeePerTransaction");
    QVERIFY(fee && paid_amount && sponsored_amount);
    panel->findChild<QCheckBox*>("paymasterPolicyUserPaid")->setChecked(paid);
    panel->findChild<QCheckBox*>("paymasterPolicySponsored")->setChecked(sponsored);
    fee->setValue(ceiling);
    paid_amount->setText(QString::fromStdString(DigiDollar::Paymaster::OperatorAmount(paid_limit)));
    sponsored_amount->setText(QString::fromStdString(DigiDollar::Paymaster::OperatorAmount(sponsored_limit)));
    panel->setOperatorStatusForTesting(snapshot);
    const bool conflict = scenario != "matching" && scenario != "inactive" && scenario != "executable";
    for (const char* name : {"paymasterOperatorConfigWarning", "paymasterPolicyConfigWarning", "paymasterSafetyConfigWarning"}) {
        auto* label = panel->findChild<QLabel*>(name);
        QVERIFY(label);
        QCOMPARE(!label->parentWidget()->isHidden(), conflict);
        if (conflict) {
            QVERIFY(label->text().contains(scenario == "sponsored" ? "Public sponsored" : "User paid"));
            if (scenario != "zero") QVERIFY(label->text().contains("DGB"));
            if (scenario == "mixed") QVERIFY(!label->text().contains("Public sponsored"));
        }
    }
    if (scenario == "user_paid") {
        auto* overview_warning = panel->findChild<QLabel*>("paymasterOperatorConfigWarning");
        QVERIFY(overview_warning->text().contains("0.50000000"));
        QVERIFY(overview_warning->text().contains("0.05000000"));
        auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
        panel->findChild<QPushButton*>("paymasterOperatorConfigWarningLink")->click();
        QCOMPARE(settings->currentWidget(), panel->findChild<QWidget*>("paymasterSafetyPolicyPage"));
        panel->findChild<QPushButton*>("paymasterSafetyConfigWarningLink")->click();
        QCOMPARE(settings->currentWidget(), panel->findChild<QWidget*>("paymasterConfigurationPage"));
        fee->setValue(10000000);
        paid_amount->setText(QStringLiteral("0.10000000"));
        QVERIFY(!panel->findChild<QLabel*>("paymasterPolicyConfigWarning")->parentWidget()->isHidden()); // A lower offer cap cannot repair the saved sub-minimum safety limit.
        QVERIFY(!overview_warning->parentWidget()->isHidden()); // Unsaved edits never clear the saved conflict.
        paid_amount->setText(QStringLiteral("0.50000000"));
        QVERIFY(panel->findChild<QLabel*>("paymasterSafetyConfigWarning")->parentWidget()->isHidden());
        QVERIFY(!overview_warning->parentWidget()->isHidden());
        auto saved_paid = limits.find_value("user_paid");
        saved_paid.pushKV("maximum_network_fee_per_transaction_satoshis", 10000000);
        limits.pushKV("user_paid", saved_paid);
        safety.pushKV("policy", limits);
        snapshot.pushKV("safety", safety);
        offer.pushKV("maximum_network_fee_dgb_satoshis", 10000000);
        provider.pushKV("policy", offer);
        snapshot.pushKV("provider", provider);
        panel->setOperatorStatusForTesting(snapshot);
        QVERIFY(overview_warning->parentWidget()->isHidden());
    }
    panel->setPrivacy(true);
    for (const char* name : {"paymasterOperatorConfigWarning", "paymasterPolicyConfigWarning", "paymasterSafetyConfigWarning"}) {
        auto* label = panel->findChild<QLabel*>(name);
        QVERIFY(label->parentWidget()->isHidden());
        QVERIFY(!label->text().contains("0.50000000"));
    }
    QCOMPARE(writes, 0);
}

void PaymasterWidgetTests::paymasterSafetyInputValidation_data()
{
    QTest::addColumn<QString>("control");
    QTest::addColumn<QString>("value");
    QTest::addColumn<QString>("message");
    QTest::newRow("above_offer") << QStringLiteral("MaxNetworkFeePerTransaction") << QStringLiteral("0.6") << QStringLiteral("saved offer ceiling (0.50000000 DGB)");
    QTest::newRow("reserved") << QStringLiteral("MaxReservedNetworkFee") << QStringLiteral("0.1") << QStringLiteral("must cover at least one transfer");
    QTest::newRow("hour") << QStringLiteral("MaxNetworkFeePerHour") << QStringLiteral("0.1") << QStringLiteral("hourly limit");
    QTest::newRow("day") << QStringLiteral("MaxNetworkFeePerDay") << QStringLiteral("0.1") << QStringLiteral("daily limit");
    QTest::newRow("zero") << QStringLiteral("MaxNetworkFeePerTransaction") << QStringLiteral("0") << QStringLiteral("six positive limits");
    QTest::newRow("precision") << QStringLiteral("MaxNetworkFeePerTransaction") << QStringLiteral("0.123456789") << QStringLiteral("eight decimal places");
}

void PaymasterWidgetTests::paymasterSafetyInputValidation()
{
    QFETCH(QString, control);
    QFETCH(QString, value);
    QFETCH(QString, message);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto offer = provider.find_value("policy");
    offer.pushKV("maximum_network_fee_dgb_satoshis", 50000000);
    provider.pushKV("policy", offer);
    snapshot.pushKV("provider", provider);
    int writes{0};
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method.rfind("set", 0) == 0) ++writes;
        return UniValue{UniValue::VOBJ};
    });
    panel->refreshStatus();
    auto* amount = panel->findChild<QLineEdit*>("paymasterSafetyUserPaid" + control);
    auto* save = panel->findChild<QPushButton*>("savePaymasterProviderSafetyPolicy");
    auto* error = panel->findChild<QLabel*>("paymasterSafetyConfigWarning");
    QVERIFY(amount && save && error);
    QVERIFY(save->isEnabled()); // A smaller valid cap remains saveable with a readiness warning.
    const QString original = amount->text();
    amount->setText(value);
    QVERIFY(!save->isEnabled());
    QVERIFY(!error->parentWidget()->isHidden());
    QVERIFY2(error->text().contains(message), qPrintable(error->text()));
    QVERIFY(!error->text().contains("PAYMASTER_"));
    save->click();
    QCOMPARE(writes, 0);
    amount->setText(original);
    QVERIFY(save->isEnabled());
    QVERIFY(!error->text().contains("Cannot save"));
    amount->setText(value);
    panel->setPrivacy(true);
    QVERIFY(error->parentWidget()->isHidden());
    QVERIFY(error->text().isEmpty());
}

void PaymasterWidgetTests::paymasterConfigurationSaveRefresh_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* scenario : {"safety", "offer", "read_error", "incomplete", "bad_ack", "rpc_error", "unclassified_rpc_error", "wallet_switch", "privacy"})
        QTest::newRow(scenario) << QString::fromLatin1(scenario);
}

void PaymasterWidgetTests::paymasterConfigurationSaveRefresh()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto offer = provider.find_value("policy");
    offer.pushKV("maximum_user_paid_service_fee_cents", 0);
    offer.pushKV("maximum_network_fee_dgb_satoshis", 50000000);
    provider.pushKV("policy", offer);
    snapshot.pushKV("provider", provider);
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        return method == "getpaymasteroperatorinfo" ? snapshot : UniValue{UniValue::VOBJ};
    });
    panel->refreshStatus();
    auto* warning = panel->findChild<QLabel*>("paymasterOperatorConfigWarning");
    auto* headline = panel->findChild<QLabel*>("paymasterOperatorHeadline");
    auto* safety_status = panel->findChild<QLabel*>("paymasterProviderSafetyStatus");
    auto* amount = panel->findChild<QLineEdit*>("paymasterSafetyUserPaidMaxNetworkFeePerTransaction");
    auto* save = panel->findChild<QPushButton*>(scenario == "offer" ? "savePaymasterPolicy" : "savePaymasterProviderSafetyPolicy");
    QVERIFY(warning && headline && safety_status && amount && save);
    QVERIFY(!warning->parentWidget()->isHidden());
    if (scenario == "offer") panel->findChild<QSpinBox*>("paymasterPolicyMaximumNetworkFee")->setValue(20000000);
    else amount->setText(QStringLiteral("0.50000000"));
    QVERIFY(!warning->parentWidget()->isHidden()); // A draft is not a successful save.

    DigiDollarPaymasterWidget::RpcCallback pending;
    int writes{0}, reads{0}, dialogs{0};
    if (scenario == "rpc_error") {
        // A classified backend rejection carries metadata; a display string
        // alone must never establish whether a write was rejected or committed.
        panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) -> UniValue {
            if (method == "setpaymastersafetypolicy") {
                ++writes;
                auto error = ProviderApplicationError("PAYMASTER_INVALID_SAFETY_LIMITS");
                error.pushKV("message", "The policy was rejected by the backend");
                throw error;
            }
            if (method == "getpaymasteroperatorinfo") { ++reads; return snapshot; }
            return UniValue{UniValue::VOBJ};
        });
        QVERIFY(save->isEnabled());
        save->click();
        QCOMPARE(writes, 1);
        QCOMPARE(reads, 1);
        QVERIFY2(safety_status->text().contains("Limits were not saved"), qPrintable(safety_status->text()));
        QVERIFY(!safety_status->text().contains("PAYMASTER_"));
        QCOMPARE(amount->text(), QStringLiteral("0.50000000"));
        QVERIFY(!warning->parentWidget()->isHidden());
        return;
    }
    QTimer close_unexpected_dialog;
    connect(&close_unexpected_dialog, &QTimer::timeout, panel.get(), [&] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) { ++dialogs; box->accept(); }
    });
    close_unexpected_dialog.start(1);
    panel->setAsyncRpcExecutorForTesting([&](const std::string& method, const UniValue& params, DigiDollarPaymasterWidget::RpcCallback done) {
        if (method == "setpaymastersafetypolicy" || method == "setpaymasterpolicy") {
            ++writes;
            if (scenario == "unclassified_rpc_error") { done(UniValue{}, QStringLiteral("PAYMASTER_INVALID_SAFETY_LIMITS")); return; }
            if (scenario == "bad_ack") { done(UniValue{UniValue::VOBJ}, {}); return; }
            auto persisted = params[0];
            if (scenario == "offer") {
                persisted.pushKV("policy_hash", std::string(64, 'b'));
                provider.pushKV("policy", persisted);
                snapshot.pushKV("provider", provider);
            } else {
                persisted.pushKV("updated_at", 2);
                auto safety = snapshot.find_value("safety");
                safety.pushKV("policy", persisted);
                snapshot.pushKV("safety", safety);
            }
            done(persisted, {});
        } else if (method == "getpaymasteroperatorinfo") {
            ++reads;
            pending = std::move(done);
        } else done(UniValue{UniValue::VOBJ}, {});
    });
    QVERIFY(save->isEnabled());
    save->click();
    QCOMPARE(writes, 1);
    QCOMPARE(dialogs, 0);
    if (scenario == "bad_ack") {
        QCOMPARE(reads, 0);
        QVERIFY(safety_status->text().contains("did not confirm"));
        QVERIFY(!warning->parentWidget()->isHidden());
        return;
    }
    QCOMPARE(reads, 1); // Read immediately, not after the periodic timer.
    QVERIFY(pending);
    QVERIFY(!save->isEnabled());
    if (scenario == "unclassified_rpc_error") {
        QVERIFY(safety_status->text().contains("could not be confirmed"));
        QVERIFY(!safety_status->text().contains("Limits were not saved"));
        QVERIFY(!safety_status->text().contains("PAYMASTER_"));
        pending(snapshot, {});
        QCOMPARE(writes, 1); // An uncertain result does not repeat the mutation.
        QCOMPARE(amount->text(), QStringLiteral("0.50000000"));
        QVERIFY(!warning->parentWidget()->isHidden());
        return;
    }
    QVERIFY(warning->parentWidget()->isHidden()); // Old conflict is no longer presented as current.
    QVERIFY(!headline->text().contains("ready", Qt::CaseInsensitive));
    if (scenario == "wallet_switch") panel->setWalletModel(nullptr);
    if (scenario == "privacy") panel->setPrivacy(true);
    if (scenario == "read_error") pending(UniValue{}, QStringLiteral("injected read failure"));
    else if (scenario == "incomplete") pending(UniValue{UniValue::VOBJ}, {});
    else pending(snapshot, {});
    QCOMPARE(writes, 1);
    QCOMPARE(dialogs, 0);
    QVERIFY(warning->parentWidget()->isHidden());
    if (scenario == "read_error" || scenario == "incomplete") {
        QVERIFY(headline->text().contains("unavailable", Qt::CaseInsensitive));
        QVERIFY(safety_status->text().contains("Spending limits saved"));
        QVERIFY(!safety_status->text().contains("Reading", Qt::CaseInsensitive));
        QVERIFY(!panel->findChild<QPushButton*>("paymasterOperatorStart")->isEnabled());
    } else if (scenario == "safety" || scenario == "offer") {
        QVERIFY(panel->findChild<QLabel*>("paymasterSafetyConfigWarning")->parentWidget()->isHidden());
        QVERIFY(panel->findChild<QLabel*>("paymasterPolicyConfigWarning")->parentWidget()->isHidden());
        QVERIFY(save->isEnabled());
    }
}

void PaymasterWidgetTests::paymasterOperatorWorkTransitions_data()
{
    QTest::addColumn<QString>("theme");
    QTest::newRow("dark") << QStringLiteral("dark");
    QTest::newRow("light") << QStringLiteral("light");
}

void PaymasterWidgetTests::paymasterStoppedOverview_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* scenario : {"empty_budget", "locked", "retained", "sponsored", "open_payment",
                                 "unknown_error", "restore", "checkpoint", "start_requested", "enabled",
                                 "inconsistent", "missing_stop_observation", "missing_settings", "missing_policy", "waiting_start", "autostart"})
        QTest::newRow(scenario) << QString::fromLatin1(scenario);
}

void PaymasterWidgetTests::paymasterStoppedOverview()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("enabled", scenario == "enabled" || scenario == "waiting_start");
    provider.pushKV("running", scenario == "inconsistent");
    provider.pushKV("ready", false);
    provider.pushKV("start_requested", scenario == "missing_stop_observation" ? UniValue{} : UniValue{scenario == "start_requested" || scenario == "waiting_start"});
    if (scenario == "waiting_start") provider.pushKV("service_state", "waiting_for_readiness");
    provider.pushKV("wallet_locked", scenario == "locked");
    provider.pushKV("autostart", scenario == "autostart");
    if (scenario == "missing_settings") provider.pushKV("settings_present", false);
    if (scenario == "missing_policy") provider.pushKV("policy", UniValue{});
    provider.pushKV("active_operations", UniValue{UniValue::VARR});
    UniValue errors{UniValue::VARR};
    errors.push_back("PAYMASTER_SAFETY_LIMIT_EXHAUSTED"); // First diagnostic must not replace the confirmed stop.
    errors.push_back("PAYMASTER_PROVIDER_NOT_ENABLED");
    errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    if (scenario == "locked") errors.push_back("PAYMASTER_WALLET_LOCKED");
    if (scenario == "unknown_error") errors.push_back("PAYMASTER_UNKNOWN_FAILURE");
    if (scenario == "restore") errors.push_back("PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED");
    if (scenario == "checkpoint") errors.push_back("PAYMASTER_PROVIDER_CHECKPOINT_MISSING");
    provider.pushKV("readiness_errors", errors);
    auto liquidity = PaymasterLiquidityStatus(scenario == "retained" ? "ready" : "waiting_for_maintenance_approval", true, false, scenario == "retained" ? 0 : 1);
    auto policy = liquidity.find_value("policy");
    policy.pushKV("automatic_replenishment", false);
    liquidity.pushKV("policy", policy);
    provider.pushKV("liquidity", liquidity);
    auto pool = provider.find_value("pool");
    UniValue activity{UniValue::VOBJ};
    for (const char* key : {"active_payments", "capacity_requests", "reserved_outputs", "pending_confirmations"}) activity.pushKV(key, 0);
    if (scenario == "open_payment") activity.pushKV("active_payments", 1);
    pool.pushKV("activity", activity);
    provider.pushKV("pool", pool);
    if (scenario == "sponsored") {
        auto offer = provider.find_value("policy");
        UniValue models{UniValue::VARR}; models.push_back("sponsored");
        offer.pushKV("funding_models", models);
        provider.pushKV("policy", offer);
    }
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
    int mutations{0};
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        ++mutations;
        throw std::runtime_error("Status rendering must not mutate the provider");
        return UniValue{};
    });
    panel->refreshStatus();
    auto* headline = panel->findChild<QLabel*>("paymasterOperatorHeadline");
    auto* header = panel->findChild<QLabel*>("paymasterProviderStatus");
    auto* hint = panel->findChild<QLabel*>("paymasterOperatorHint");
    auto* capital = panel->findChild<QLabel*>("paymasterOverviewLiquidityStatus");
    auto* start = panel->findChild<QPushButton*>("paymasterOperatorStart");
    QVERIFY(headline && header && hint && capital && start);
    const bool stop_observed = scenario != "start_requested" && scenario != "enabled" &&
        scenario != "inconsistent" && scenario != "missing_stop_observation" && scenario != "waiting_start";
    const bool protected_state = scenario == "unknown_error" || scenario == "restore" || scenario == "checkpoint";
    QCOMPARE(headline->text() == "Paymaster is stopped", stop_observed && !protected_state);
    const bool can_request_start = stop_observed && !protected_state && scenario != "locked" &&
        scenario != "missing_settings" && scenario != "missing_policy";
    QCOMPARE(start->isEnabled(), can_request_start);
    QVERIFY(!provider.find_value("ready").isTrue()); // A start request is not payment readiness.
    auto* next = panel->findChild<QPushButton*>("paymasterOperatorNextAction");
    QVERIFY(next && !next->isHidden()); // Keep the prerequisite action alongside Start.
    if (can_request_start) {
        QVERIFY(!start->isHidden());
        QCOMPARE(next->text(), QStringLiteral("Review spending limits"));
        QCOMPARE(next->property("paymasterRole").toString(), QStringLiteral("secondaryAction"));
    }
    if (scenario == "waiting_start") {
        QVERIFY(headline->text().contains("Start requested"));
        QVERIFY(hint->text().contains("Pause or Stop cancels the request"));
        QVERIFY(!panel->findChild<QPushButton*>("paymasterOperatorPause")->isHidden());
        QVERIFY(panel->findChild<QPushButton*>("paymasterOperatorStop")->isEnabled());
        QVERIFY(start->toolTip().contains("already requested"));
    }
    if (stop_observed && !protected_state) {
        QCOMPARE(panel->findChild<QPushButton*>("paymasterOperatorStop")->isEnabled(), scenario == "autostart");
        QVERIFY(panel->findChild<QPushButton*>("paymasterOperatorRetire")->isEnabled());
    }
    if (protected_state) {
        QCOMPARE(headline->text(), scenario == "restore" ? QStringLiteral("Restored provider wallet is protected") :
            scenario == "checkpoint" ? QStringLiteral("Provider wallet safety check needs review") : QStringLiteral("Status needs review"));
    }
    if (stop_observed && !protected_state) {
        QCOMPARE(header->text(), headline->text());
        QVERIFY(hint->text().contains("no new requests"));
        QVERIFY(hint->text().contains("signed transactions can still confirm"));
        QCOMPARE(panel->findChild<QGroupBox*>("paymasterOperatorCard")->property("statusKind").toString(), QStringLiteral("neutral"));
        if (scenario != "open_payment") {
            QVERIFY(capital->text().contains(scenario == "retained" ? "reserves retained" : "reserves below saved target"));
            QCOMPARE(capital->property("statusKind").toString(), QStringLiteral("neutral"));
        } else {
            QVERIFY(!capital->text().contains("Refill off"));
            QVERIFY(panel->findChild<QLabel*>("paymasterLive_activity")->text().contains("work in progress"));
        }
        const auto model = scenario == "sponsored" ? "sponsored" : "user_paid";
        auto* offer_status = panel->findChild<QLabel*>(QStringLiteral("paymasterLive_") + model);
        QCOMPARE(offer_status->text().contains("Configured · provider stopped"), scenario != "missing_policy");
        if (scenario != "missing_policy")
            QCOMPARE(offer_status->property("statusKind").toString(), QStringLiteral("neutral"));
    }
    if (scenario == "empty_budget") {
        // A fresh running observation must remove the stopped presentation.
        provider.pushKV("enabled", true);
        provider.pushKV("running", true);
        provider.pushKV("ready", true);
        provider.pushKV("service_state", "active");
        provider.pushKV("readiness_errors", UniValue{UniValue::VARR});
        snapshot.pushKV("provider", provider);
        snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
        panel->refreshStatus();
        QCOMPARE(headline->text(), QStringLiteral("Provider is running"));
        QVERIFY(panel->findChild<QLabel*>("paymasterLive_user_paid")->text().contains("accepting requests"));
    }
    QCOMPARE(mutations, 0);
}

void PaymasterWidgetTests::paymasterLiveOverview_data()
{
    paymasterFinanceOperatorPresentation_data();
}

void PaymasterWidgetTests::paymasterLiveOverview()
{
    QFETCH(QString, theme);
    QFETCH(int, width);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("service_state", "active");
    auto pool = provider.find_value("pool");
    UniValue activity;
    QVERIFY(activity.read(R"({"active_payments":3,"capacity_requests":1,"reserved_outputs":6,"pending_confirmations":0})"));
    pool.pushKV("activity", activity);
    provider.pushKV("pool", pool);
    auto policy = provider.find_value("policy");
    policy.pushKV("fee_rate_bps", 0);
    policy.pushKV("maximum_user_paid_service_fee_cents", 0);
    provider.pushKV("policy", policy);
    snapshot.pushKV("provider", provider);
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        if (method == "getpaymasteroperatorinfo") {
            snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(snapshot.find_value("provider"), 0, 100));
            return snapshot;
        }
        if (method == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        throw std::runtime_error("Overview must not mutate provider state");
    });
    panel->refreshStatus();
    const auto label = [&](const char* key) { return panel->findChild<QLabel*>(QStringLiteral("paymasterLive_") + key); };
    QVERIFY(label("user_paid") && label("sponsored") && label("activity"));
    QCOMPARE(label("user_paid")->property("statusKind").toString(), QStringLiteral("ready"));
    QVERIFY(label("user_paid_detail")->text().contains("0%"));
    QVERIFY(label("sponsored")->text().contains("Off"));
    QVERIFY(label("activity_detail")->text().contains("budget: 3"));
    QVERIFY(label("activity_detail")->text().contains("reservations: 1"));
    QVERIFY(label("activity_detail")->text().contains("can overlap"));
    auto* user_paid = panel->findChild<QCheckBox*>("paymasterPolicyUserPaid");
    auto* sponsored = panel->findChild<QCheckBox*>("paymasterPolicySponsored");
    auto* pricing = panel->findChild<QWidget*>("paymasterUserPaidPricing");
    auto* scope = panel->findChild<QComboBox*>("paymasterPolicySponsorshipScope");
    QVERIFY(user_paid && sponsored && pricing && scope);
    QCOMPARE(scope->count(), 1);
    QCOMPARE(scope->findData(QStringLiteral("restricted")), -1);
    user_paid->setChecked(false);
    sponsored->setChecked(true);
    QVERIFY(pricing->isHidden());
    QVERIFY(!scope->isHidden());
    QVERIFY(!panel->findChild<QLabel*>("paymasterPolicySummary")->text().contains("user-paid service fee", Qt::CaseInsensitive));
    panel->refreshStatus();
    // Unsaved Settings edits must not change the saved Overview model.
    QCOMPARE(label("user_paid")->property("statusKind").toString(), QStringLiteral("ready"));
    QVERIFY(label("sponsored")->text().contains("Off"));
    sponsored->setChecked(false);
    user_paid->setChecked(true);
    QVERIFY(!pricing->isHidden());
    QVERIFY(scope->isHidden());
    UniValue models{UniValue::VARR}; models.push_back("user_paid"); models.push_back("sponsored");
    policy.pushKV("funding_models", models);
    provider.pushKV("policy", policy);
    snapshot.pushKV("provider", provider);
    panel->refreshStatus();
    QVERIFY(label("sponsored")->text().contains("approval needed"));
    auto safety = snapshot.find_value("safety");
    auto limits = safety.find_value("policy");
    limits.pushKV("public_sponsored", limits.find_value("user_paid"));
    safety.pushKV("policy", limits);
    snapshot.pushKV("safety", safety);
    panel->refreshStatus();
    QCOMPARE(label("sponsored")->property("statusKind").toString(), QStringLiteral("ready"));
    auto usage = safety.find_value("public_sponsored");
    usage.pushKV("can_accept_minimum_quote", false);
    safety.pushKV("public_sponsored", usage);
    snapshot.pushKV("safety", safety);
    panel->refreshStatus();
    QVERIFY(label("sponsored")->text().contains("limit reached"));
    QCOMPARE(label("user_paid")->property("statusKind").toString(), QStringLiteral("ready"));
    auto* page = panel->findChild<QScrollArea*>("paymasterOverviewPage");
    QVERIFY(page);
    panel->findChild<QStackedWidget*>("paymasterOperatorPages")->setCurrentWidget(page);
    panel->resize(width, 940);
    panel->show();
    QVERIFY(QTest::qWaitForWindowExposed(panel.get()));
    panel->findChild<QTimer*>("paymasterSetupStatusTimer")->stop();
    QCoreApplication::processEvents();
    QCOMPARE(page->horizontalScrollBar()->maximum(), 0);
    for (auto* item : panel->findChild<QWidget*>("paymasterLiveOverview")->findChildren<QLabel*>())
        if (item->isVisible() && item->wordWrap())
            QVERIFY2(item->height() >= item->heightForWidth(item->width()), qPrintable(item->text()));
    const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_OVERVIEW_SCREENSHOT");
    if (!screenshot.isEmpty()) QVERIFY(page->widget()->grab().save(screenshot + "-" + QTest::currentDataTag() + ".png"));
    UniValue operations{UniValue::VARR};
    for (const char id : {'b', 'c'}) {
        UniValue item{UniValue::VOBJ};
        item.pushKV("operation_id", std::string(64, id));
        item.pushKV("kind", id == 'b' ? "withdrawal" : "maintenance");
        item.pushKV("state", "pending_confirmation");
        item.pushKV("confirmations", 0);
        item.pushKV("required_confirmations", 1);
        operations.push_back(item);
    }
    provider.pushKV("active_operations", operations);
    snapshot.pushKV("provider", provider);
    panel->refreshStatus();
    QVERIFY(panel->findChild<QGroupBox*>("paymasterCurrentTask")->title().contains("management"));
    QVERIFY(panel->findChild<QLabel*>("paymasterTaskStatus")->text().contains("Combined progress of 2 reserve operations"));
    auto* tasks = panel->findChild<QLabel*>("paymasterActivityTasks");
    QVERIFY(tasks && tasks->text().contains("bbbbbbbbbbbb") && tasks->text().contains("cccccccccccc"));
    QVERIFY(label("activity_detail")->text().contains("budget: 3"));
    provider.pushKV("service_state", "drain_only");
    snapshot.pushKV("provider", provider);
    panel->refreshStatus();
    QVERIFY(label("user_paid")->text().contains("waiting"));
    provider.pushKV("service_state", "error");
    provider.pushKV("last_service_error", "PAYMASTER_UNKNOWN_FAILURE");
    snapshot.pushKV("provider", provider);
    panel->refreshStatus();
    QVERIFY(label("user_paid")->property("statusKind").toString() != QLatin1String("ready"));
    panel->setPrivacy(true);
    QVERIFY(label("activity_detail")->text().isEmpty());
    QVERIFY(!label("user_paid")->text().contains("accepting"));
    panel->setPrivacy(false);
    panel->setWalletModel(nullptr);
    QVERIFY(label("user_paid_detail")->text().isEmpty());
}

void PaymasterWidgetTests::paymasterSettingsRestart_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* scenario : {"saved", "autostart", "cancel", "busy", "pause_ack", "save_error", "save_ack", "readback", "read_error", "enable_error", "start_error", "start_pending", "start_ack", "wallet_change", "privacy", "privacy_reenabled", "privacy_after_save", "privacy_after_enable", "runtime"})
        QTest::newRow(scenario) << QString::fromLatin1(scenario);
}

void PaymasterWidgetTests::paymasterSettingsRestart()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("service_state", "active");
    provider.pushKV("autostart", scenario == "autostart");
    auto policy = provider.find_value("policy");
    policy.pushKV("maximum_user_paid_service_fee_cents", 0);
    policy.pushKV("policy_hash", std::string(64, 'a'));
    provider.pushKV("policy", policy);
    snapshot.pushKV("provider", provider);
    QStringList mutations;
    bool written{false};
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue& params) {
        if (method == "getpaymasteroperatorinfo") {
            if (written && scenario == "read_error") throw std::runtime_error("read unavailable");
            snapshot.pushKV("provider", provider);
            return snapshot;
        }
        if (method == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        mutations << QString::fromStdString(method);
        if (method == "setpaymasterenabled") {
            if (!params[0].get_bool()) {
                if (scenario == "busy") throw ProviderApplicationError("PAYMASTER_PROVIDER_BUSY", "retry_before_execution");
                if (scenario == "pause_ack") return UniValue{UniValue::VOBJ};
                provider.pushKV("enabled", false);
                provider.pushKV("running", false);
                provider.pushKV("service_state", "stopped");
                if (scenario == "wallet_change") panel->setWalletModel(nullptr);
                if (scenario == "privacy") panel->setPrivacy(true);
                if (scenario == "privacy_reenabled") { panel->setPrivacy(true); panel->setPrivacy(false); }
            } else {
                if (scenario == "enable_error") throw std::runtime_error("lost enable reply");
                provider.pushKV("enabled", true);
                if (scenario == "privacy_after_enable") panel->setPrivacy(true);
            }
            return provider;
        }
        if (method == "setpaymasterpolicy") {
            written = true;
            if (scenario == "save_error") throw ProviderApplicationError("PAYMASTER_PROVIDER_SAFETY_POLICY_CONFLICT");
            auto saved = params[0]; saved.pushKV("policy_hash", std::string(64, 'b'));
            if (scenario != "readback") provider.pushKV("policy", saved);
            if (scenario == "privacy_after_save") panel->setPrivacy(true);
            if (scenario == "save_ack") return UniValue{UniValue::VOBJ};
            return saved;
        }
        if (method == "setpaymasterruntimesettings") {
            written = true;
            if (!params[0].find_value("autostart").isNull()) throw std::runtime_error("Autostart must be retained");
            provider.pushKV("operation_mode", params[0].find_value("operation_mode"));
            return provider;
        }
        if (method == "startpaymaster") {
            if (!params[0].find_value("wait_for_readiness").isTrue()) throw std::runtime_error("Missing deferred start");
            if (scenario == "start_error") throw std::runtime_error("lost start reply");
            if (scenario == "start_ack") return UniValue{UniValue::VOBJ};
            if (scenario == "start_pending") {
                provider.pushKV("start_requested", true);
                provider.pushKV("ready", false);
                provider.pushKV("service_state", "waiting_for_readiness");
                return provider;
            }
            provider.pushKV("running", true);
            provider.pushKV("service_state", scenario == "runtime" ? "manual" : "active");
            return provider;
        }
        throw std::runtime_error("Unexpected settings RPC");
    });
    panel->refreshStatus();
    auto* save = panel->findChild<QPushButton*>("savePaymasterPolicy");
    QVERIFY(save);
    if (scenario == "runtime") {
        auto* mode = panel->findChild<QComboBox*>("paymasterOperationMode");
        QVERIFY(mode && mode->isEnabled());
        mode->setCurrentIndex(mode->findData("manual"));
        save = panel->findChild<QPushButton*>("savePaymasterRuntimeSettings");
    } else panel->findChild<QSpinBox*>("paymasterPolicyFeeBps")->setValue(80);
    QVERIFY(save && save->isEnabled());
    QVERIFY(save->text().contains("restart"));
    int reviews{0};
    QTimer review;
    review.setInterval(0);
    connect(&review, &QTimer::timeout, [&] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!dialog) return;
        review.stop();
        ++reviews;
        QVERIFY(dialog->text().contains("autostart"));
        dialog->done(scenario == "cancel" ? QMessageBox::No : QMessageBox::Yes);
    });
    // A regression must fail the case instead of leaving an unattended modal.
    QTimer watchdog;
    watchdog.setSingleShot(true);
    connect(&watchdog, &QTimer::timeout, [&] {
        for (auto* widget : QApplication::topLevelWidgets())
            if (auto* dialog = qobject_cast<QDialog*>(widget)) dialog->reject();
        QFAIL("Settings restart did not finish within the dialog deadline");
    });
    watchdog.start(5000);
    review.start();
    save->click();
    review.stop();
    watchdog.stop();
    QCOMPARE(reviews, 1);
    const QString write = scenario == "runtime" ? "setpaymasterruntimesettings" : "setpaymasterpolicy";
    if (scenario == "cancel") QVERIFY(mutations.empty());
    else if (scenario == "busy" || scenario == "pause_ack" || scenario == "wallet_change" || scenario == "privacy" || scenario == "privacy_reenabled")
        QCOMPARE(mutations, QStringList({"setpaymasterenabled"}));
    else if (scenario == "save_error" || scenario == "save_ack" || scenario == "readback" || scenario == "read_error" || scenario == "privacy_after_save")
        QCOMPARE(mutations, QStringList({"setpaymasterenabled", write}));
    else if (scenario == "enable_error" || scenario == "privacy_after_enable")
        QCOMPARE(mutations, QStringList({"setpaymasterenabled", write, "setpaymasterenabled"}));
    else QCOMPARE(mutations, QStringList({"setpaymasterenabled", write, "setpaymasterenabled", "startpaymaster"}));
    QCOMPARE(provider.find_value("autostart").get_bool(), scenario == "autostart");
    if (scenario == "saved" || scenario == "autostart" || scenario == "runtime") QVERIFY(provider.find_value("running").isTrue());
}

void PaymasterWidgetTests::paymasterSettingsSaveRefreshesStaleStatus_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* scenario : {"offer", "runtime", "stopped", "became_running", "became_stopped", "decline",
                                 "read_error", "malformed", "wallet_change", "identity_change", "privacy"})
        QTest::newRow(scenario) << QString::fromLatin1(scenario);
}

void PaymasterWidgetTests::paymasterSettingsSaveRefreshesStaleStatus()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("running", scenario != "stopped" && scenario != "became_running");
    provider.pushKV("autostart", true);
    provider.pushKV("service_state", provider.find_value("running").isTrue() ? "active" : "stopped");
    snapshot.pushKV("provider", provider);
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        return method == "getpaymasteroperatorinfo" ? snapshot : PaymasterOverviewFinance();
    });
    panel->refreshStatus();
    auto* save = panel->findChild<QPushButton*>("savePaymasterPolicy");
    auto* status = panel->findChild<QLabel*>("paymasterPolicySaveStatus");
    auto* paid = panel->findChild<QCheckBox*>("paymasterPolicyUserPaid");
    auto* sponsored = panel->findChild<QCheckBox*>("paymasterPolicySponsored");
    QVERIFY(save && status && paid && sponsored);
    sponsored->setChecked(true);
    paid->setChecked(false);
    if (scenario == "runtime") {
        auto* mode = panel->findChild<QComboBox*>("paymasterOperationMode");
        mode->setCurrentIndex(mode->findData("manual"));
        save = panel->findChild<QPushButton*>("savePaymasterRuntimeSettings");
    }
    // Deterministically reproduce the expired (>30 s) snapshot on Settings,
    // where automatic polling is suspended. The freshness predicate is shared.
    panel->expireOperatorStatusForTesting();
    QVERIFY(save->isEnabled());
    QStringList commands, mutations;
    DigiDollarPaymasterWidget::RpcCallback pending;
    panel->setAsyncRpcExecutorForTesting([&](const std::string& method, const UniValue& params, DigiDollarPaymasterWidget::RpcCallback done) {
        commands << QString::fromStdString(method);
        if (method == "getpaymasteroperatorinfo") {
            if (commands.size() == 1) { pending = std::move(done); return; }
            snapshot.pushKV("provider", provider);
            done(snapshot, {});
            return;
        }
        if (method == "getpaymasterfinancestatus") { done(PaymasterOverviewFinance(), {}); return; }
        mutations << QString::fromStdString(method);
        if (method == "setpaymasterenabled") {
            provider.pushKV("enabled", params[0].get_bool());
            if (params[0].isFalse()) provider.pushKV("running", false);
        } else if (method == "setpaymasterpolicy") {
            QCOMPARE(params[0].find_value("funding_models").size(), size_t{1});
            QCOMPARE(params[0].find_value("funding_models")[0].get_str(), std::string{"sponsored"});
            QCOMPARE(params[0].find_value("fee_rate_bps").getInt<int>(), 0);
            auto policy = params[0];
            policy.pushKV("policy_hash", std::string(64, 'b'));
            provider.pushKV("policy", policy);
            done(policy, {});
            return;
        } else if (method == "setpaymasterruntimesettings") {
            QCOMPARE(params[0].find_value("operation_mode").get_str(), std::string{"manual"});
            QVERIFY(params[0].find_value("autostart").isNull());
            provider.pushKV("operation_mode", "manual");
        } else if (method == "startpaymaster") {
            QVERIFY(params[0].find_value("wait_for_readiness").isTrue());
            provider.pushKV("running", true);
        } else { QFAIL("Unexpected mutation"); }
        provider.pushKV("service_state", provider.find_value("running").isTrue() ? "active" : "stopped");
        done(provider, {});
    });
    save->click();
    QVERIFY(pending);
    QCOMPARE(commands, QStringList{"getpaymasteroperatorinfo"});
    QVERIFY(mutations.empty());
    if (scenario != "runtime") QVERIFY(status->text().contains("Checking current provider status"));
    save->click(); // Repeat clicks cannot queue another write/restart.
    QCOMPARE(commands.size(), 1);
    QVERIFY(!paid->isChecked() && sponsored->isChecked());
    QVERIFY(!save->isEnabled());
    if (scenario == "became_running") provider.pushKV("running", true);
    if (scenario == "became_stopped") provider.pushKV("running", false);
    if (scenario == "identity_change") provider.pushKV("provider_id", std::string(64, 'c'));
    snapshot.pushKV("provider", provider);
    if (scenario == "malformed") snapshot.pushKV("safety", UniValue{UniValue::VOBJ});
    if (scenario == "wallet_change") panel->setWalletModel(nullptr);
    if (scenario == "privacy") panel->setPrivacy(true);
    const bool abort = scenario == "read_error" || scenario == "malformed" || scenario == "wallet_change" ||
        scenario == "identity_change" || scenario == "privacy";
    int reviews{0};
    QTimer review;
    review.setInterval(0);
    connect(&review, &QTimer::timeout, [&] {
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            ++reviews;
            dialog->done(scenario == "decline" || abort ? QMessageBox::No : QMessageBox::Yes);
        }
    });
    review.start();
    auto reply = std::move(pending);
    pending = {};
    reply(snapshot, scenario == "read_error" ? QStringLiteral("injected status failure") : QString{});
    if (abort) {
        if (scenario == "read_error" || scenario == "malformed")
            QTRY_VERIFY(status->text().contains("could not be verified"));
        else if (scenario == "identity_change")
            QTRY_VERIFY(status->text().contains("identity changed"));
        else QCoreApplication::processEvents();
        QCOMPARE(reviews, 0);
        QVERIFY(mutations.empty());
        return;
    }
    const bool stopped = scenario == "stopped" || scenario == "became_stopped";
    const auto write = scenario == "runtime" ? "setpaymasterruntimesettings" : "setpaymasterpolicy";
    if (scenario == "decline") {
        QTRY_COMPARE(reviews, 1);
        QVERIFY(mutations.empty());
        QVERIFY(save->isEnabled());
        QVERIFY(!paid->isChecked() && sponsored->isChecked());
        QVERIFY(status->text().contains("Saving was cancelled"));
    } else {
        const QStringList expected = stopped ? QStringList{write} : QStringList({"setpaymasterenabled", write, "setpaymasterenabled", "startpaymaster"});
        QTRY_COMPARE(mutations.size(), expected.size());
        QCOMPARE(mutations, expected);
        QCOMPARE(reviews, stopped ? 0 : 1);
        QCOMPARE(provider.find_value("running").get_bool(), !stopped);
    }
    QVERIFY(provider.find_value("autostart").isTrue());
}

void PaymasterWidgetTests::paymasterOperatorWorkTransitions()
{
    QFETCH(QString, theme);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    panel->resize(760, 860);
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("service_state", "active");
    auto pool = provider.find_value("pool");
    pool.pushKV("reserved", 12); // Historical committed entries are not current work.
    UniValue activity{UniValue::VOBJ};
    for (const auto* key : {"active_payments", "capacity_requests", "reserved_outputs", "pending_confirmations"}) activity.pushKV(key, 0);
    QStringList commands;
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        commands << QString::fromStdString(command);
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        throw std::runtime_error("Unexpected process-display RPC");
    });
    auto* headline = panel->findChild<QLabel*>("paymasterOperatorHeadline");
    auto* header = panel->findChild<QLabel*>("paymasterProviderStatus");
    auto* hint = panel->findChild<QLabel*>("paymasterOperatorHint");
    auto* action = panel->findChild<QPushButton*>("paymasterOperatorNextAction");
    auto* pause = panel->findChild<QPushButton*>("paymasterOperatorPause");
    QVERIFY(headline && header && hint && action && pause);
    const auto observe = [&] {
        pool.pushKV("activity", activity);
        provider.pushKV("pool", pool);
        snapshot.pushKV("provider", provider);
        snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
        commands.clear();
        panel->refreshStatus();
        QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo", "getpaymasterfinancestatus"}));
        QCOMPARE(header->text(), headline->text());
        QVERIFY(pause->isEnabled());
    };
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Provider is running"));
    provider.pushKV("service_state", "drain_only");
    provider.pushKV("last_service_error", "");
    observe();
    QCOMPARE(headline->text(), QStringLiteral("New payments temporarily paused"));
    QCOMPARE(action->text(), QStringLiteral("Check current status"));
    QVERIFY(hint->text().contains("saved limits"));
    commands.clear();
    action->click();
    QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo", "getpaymasterfinancestatus"}));
    activity.pushKV("active_payments", 1);
    observe();
    QCOMPARE(headline->text(), QStringLiteral("New payments temporarily paused"));
    provider.pushKV("last_service_error", "PAYMASTER_SAFETY_LIMIT_EXHAUSTED");
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Spending limits need attention"));
    provider.pushKV("last_service_error", "PAYMASTER_UNKNOWN_FAILURE");
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Status needs review"));
    provider.pushKV("service_state", "active");
    provider.pushKV("last_service_error", "");
    activity.pushKV("active_payments", 0);
    activity.pushKV("capacity_requests", 1);
    activity.pushKV("reserved_outputs", 2);
    observe();
    QCOMPARE(headline->text(), QString::fromUtf8("Provider is running · customer work open"));
    QVERIFY(hint->text().contains("Independent free reserves"));
    QCOMPARE(action->text(), QStringLiteral("View payment activity"));
    activity.pushKV("capacity_requests", 0);
    activity.pushKV("active_payments", 1);
    observe();
    QCOMPARE(headline->text(), QString::fromUtf8("Provider is running · customer work open"));
    auto* model_status = panel->findChild<QLabel*>("paymasterLive_user_paid");
    QVERIFY(model_status);
    QVERIFY(model_status->text().contains("accepting requests"));
    QVERIFY(hint->text().contains("Open-offer limit per recipient: 2"));
    provider.pushKV("service_state", "drain_only");
    provider.pushKV("last_service_error", "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING");
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Payment reserves in use"));
    QVERIFY(!hint->text().contains("Synchronization"));
    provider.pushKV("service_state", "waiting_for_readiness");
    provider.pushKV("last_service_error", "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING");
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Payment reserves in use"));
    provider.pushKV("last_service_error", "PAYMASTER_PROVIDER_SYNCING");
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Waiting for the node"));
    UniValue prerequisites{UniValue::VOBJ};
    prerequisites.pushKV("txindex_synced", true);
    prerequisites.pushKV("chain_height", 100);
    prerequisites.pushKV("txindex_height", 99);
    provider.pushKV("prerequisites", prerequisites);
    observe();
    QCOMPARE(headline->text(), QString::fromUtf8("Provider is running · checking the latest block"));
    QVERIFY(hint->text().contains("New requests and reserve refills wait"));
    QCOMPARE(action->text(), QStringLiteral("View progress"));
    prerequisites.pushKV("txindex_height", 97);
    provider.pushKV("prerequisites", prerequisites);
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Waiting for the node"));
    prerequisites.pushKV("txindex_height", 99);
    prerequisites.pushKV("txindex_synced", false);
    provider.pushKV("prerequisites", prerequisites);
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Waiting for the node"));
    provider.pushKV("prerequisites", UniValue{UniValue::VOBJ});
    provider.pushKV("service_state", "error");
    provider.pushKV("last_service_error", "PAYMASTER_SUBMIT_BINDING_MISMATCH");
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Status needs review"));
    provider.pushKV("service_state", "active");
    provider.pushKV("last_service_error", "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING");
    provider.pushKV("ready", false);
    UniValue errors{UniValue::VARR};
    errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    provider.pushKV("readiness_errors", errors);
    activity.pushKV("active_payments", 0);
    activity.pushKV("reserved_outputs", 0);
    activity.pushKV("pending_confirmations", 2);
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Waiting for reserve confirmations"));
    QCOMPARE(action->text(), QStringLiteral("View progress"));
    provider.pushKV("ready", true);
    provider.pushKV("readiness_errors", UniValue{UniValue::VARR});
    activity.pushKV("pending_confirmations", 0);
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Provider is running"));
    provider.pushKV("service_state", "manual");
    provider.pushKV("last_service_error", "");
    activity.pushKV("active_payments", 1);
    observe();
    QCOMPARE(headline->text(), QString::fromUtf8("Running in manual mode · customer work open"));
    QVERIFY(hint->text().contains("Manual processing"));
    QVERIFY(!hint->text().contains("continues automatically"));
    provider.pushKV("service_state", "error");
    provider.pushKV("last_service_error", "PAYMASTER_FUTURE_CONFIRMATION_ERROR");
    observe();
    QCOMPARE(headline->text(), QStringLiteral("Status needs review"));

    provider.pushKV("service_state", "replenishing_liquidity");
    provider.pushKV("last_service_error", "PAYMASTER_MAINTENANCE_FEE_EXCEEDED");
    activity.pushKV("active_payments", 0);
    UniValue planned;
    QVERIFY(planned.read(R"([{"state":"pending_creation","error":"","confirmations":0,"required_confirmations":1}])"));
    provider.pushKV("active_operations", planned);
    observe();
    auto* task_status = panel->findChild<QLabel*>("paymasterTaskStatus");
    auto* progress = panel->findChild<QProgressBar*>("paymasterTaskProgress");
    auto* review = panel->findChild<QPushButton*>("paymasterContinueTask");
    auto* limits = panel->findChild<QPushButton*>("paymasterMaintenanceLimitsToggle");
    QVERIFY(task_status && progress && review && limits);
    QVERIFY(task_status->text().contains("estimated fee exceeds"));
    QVERIFY(progress->isHidden());
    QVERIFY(!review->isHidden());
    QCOMPARE(review->text(), QStringLiteral("Review refill cost limit"));
    QVERIFY(headline->text() != QStringLiteral("Status needs review"));
    review->click();
    QVERIFY(limits->isChecked());
    for (const auto& command : commands) QVERIFY(command.startsWith(QStringLiteral("get")));

    for (const char* reason : {"PAYMASTER_POOL_WAITING_DGB", "PAYMASTER_POOL_WAITING_FUNDS"}) {
        provider.pushKV("last_service_error", reason);
        provider.pushKV("ready", false);
        provider.pushKV("pool_ready", false);
        auto liquidity = provider.find_value("liquidity");
        liquidity.pushKV("maintenance_state", "replenishing_liquidity");
        liquidity.pushKV("operational_dgb", PaymasterLiquiditySlotStatus(0, 0, 1, 1));
        provider.pushKV("liquidity", liquidity);
        UniValue errors{UniValue::VARR};
        errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
        provider.pushKV("readiness_errors", errors);
        observe();
        QCOMPARE(headline->text(), QStringLiteral("Reserve refill needs wallet funds"));
        QVERIFY(hint->text().contains("outside the protected reserves"));
        QCOMPARE(action->text(), QStringLiteral("View funds and reserves"));
        QVERIFY(task_status->text().contains("no refill transaction has been created"));
        QVERIFY(progress->isHidden());
        auto* capital = panel->findChild<QLabel*>("paymasterOverviewLiquidityStatus");
        QVERIFY(capital && capital->text().contains("refill needs wallet funds"));
        commands.clear();
        action->click();
        for (const auto& command : commands) QVERIFY(command.startsWith(QStringLiteral("get")));
        auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
        QVERIFY(pages);
        QCOMPARE(CurrentPaymasterPage(pages)->objectName(), QStringLiteral("paymasterLiquidityPage"));
        // Core may serve independent confirmed slots while the refill target
        // remains incomplete. Keep the refill warning, not a provider outage.
        provider.pushKV("service_state", "active");
        provider.pushKV("ready", true);
        provider.pushKV("pool_ready", true);
        provider.pushKV("readiness_errors", UniValue{UniValue::VARR});
        observe();
        QCOMPARE(headline->text(), QString::fromUtf8("Provider is running · reserve refill pending"));
        QVERIFY(hint->text().contains("Confirmed free reserves are available for new payments"));
        QVERIFY(hint->text().contains("outside the protected reserves"));
        QVERIFY(model_status->text().contains("accepting requests"));
        QVERIFY(capital->text().contains("free payment reserves available; refill pending"));
        QVERIFY(task_status->text().contains("no refill transaction has been created"));
        commands.clear();
        action->click();
        for (const auto& command : commands) QVERIFY(command.startsWith(QStringLiteral("get")));
        provider.pushKV("service_state", "error");
        observe();
        QCOMPARE(headline->text(), QStringLiteral("Status needs review"));
        provider.pushKV("service_state", "replenishing_liquidity");
    }
}

void PaymasterWidgetTests::paymasterOperatorPollingPreservesDraftsAndThrottlesFinance()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("service_state", "active");
    snapshot.pushKV("provider", provider);
    QStringList commands;
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        commands << QString::fromStdString(command);
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        throw std::runtime_error("Unexpected polling RPC");
    });
    panel->show();
    panel->refreshStatus();
    auto* timer = panel->findChild<QTimer*>("paymasterSetupStatusTimer");
    auto* fee = panel->findChild<QSpinBox*>("paymasterPolicyFeeBps");
    QVERIFY(timer && fee);
    QCOMPARE(timer->interval(), 2000);
    fee->setValue(84);
    QVERIFY(timer->isActive()); // An offer draft must not freeze the Overview.
    const auto tick = [&] {
        commands.clear();
        QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        QCOMPARE(fee->value(), 84);
    };
    tick();
    QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo"}));
    UniValue activity{UniValue::VOBJ};
    for (const auto* key : {"active_payments", "capacity_requests", "reserved_outputs", "pending_confirmations"}) activity.pushKV(key, 0);
    activity.pushKV("active_payments", 1);
    auto pool = provider.find_value("pool");
    pool.pushKV("activity", activity);
    provider.pushKV("pool", pool);
    snapshot.pushKV("provider", provider);
    tick();
    QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo", "getpaymasterfinancestatus"}));
    tick();
    QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo"}));
    commands.clear();
    panel->refreshStatus();
    QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo", "getpaymasterfinancestatus"}));
    provider.pushKV("running", false);
    provider.pushKV("service_state", "stopped");
    snapshot.pushKV("provider", provider);
    tick();
    QCOMPARE(timer->interval(), 30000);
    panel->setPrivacy(true);
    QVERIFY(!timer->isActive());
    tick();
    QVERIFY(commands.isEmpty());
}

void PaymasterWidgetTests::paymasterOperatorBackgroundRefresh_data()
{
    QTest::addColumn<QString>("theme");
    QTest::newRow("dark") << QStringLiteral("dark");
    QTest::newRow("light") << QStringLiteral("light");
}

void PaymasterWidgetTests::paymasterOperatorBackgroundRefresh()
{
    QFETCH(QString, theme);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("service_state", "active");
    const auto update_snapshot = [&] {
        snapshot.pushKV("provider", provider);
        snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, GetTime()));
    };
    update_snapshot();
    QStringList commands;
    UniValue last_params;
    DigiDollarPaymasterWidget::RpcCallback pending;
    panel->setAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue& params, DigiDollarPaymasterWidget::RpcCallback callback) {
        QVERIFY(!pending); // Never overlap reads or mutations.
        commands << QString::fromStdString(command);
        last_params = params;
        pending = std::move(callback);
    });
    const auto reply = [&](const UniValue& result, const QString& error = {}) {
        QVERIFY(pending);
        auto callback = std::move(pending);
        pending = {};
        callback(result, error);
    };
    panel->resize(1100, 850);
    panel->show();
    panel->refreshStatus();
    reply(snapshot);
    reply(PaymasterOverviewFinance());
    auto* timer = panel->findChild<QTimer*>("paymasterSetupStatusTimer");
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* fee = panel->findChild<QSpinBox*>("paymasterPolicyFeeBps");
    auto* autostart = panel->findChild<QCheckBox*>("paymasterProviderAutostart");
    auto* headline = panel->findChild<QLabel*>("paymasterOperatorHeadline");
    auto* finance = panel->findChild<QLabel*>("paymasterOverviewFinanceStatus");
    QVERIFY(timer && pages && fee && autostart && headline && finance);
    timer->stop();
    fee->setValue(84);
    panel->activateWindow();
    autostart->setFocus();
    QCoreApplication::processEvents();
    const bool focused = autostart->hasFocus();
    const QString confirmed_finance = finance->text();
    QVERIFY(confirmed_finance.contains("All time"));
    struct EnabledProbe : QObject {
        int changes{0};
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::EnabledChange) ++changes;
            return false;
        }
    } probe;
    for (int i = 0; i < pages->count(); ++i) pages->widget(i)->installEventFilter(&probe);
    fee->installEventFilter(&probe);
    const auto tick = [&] {
        commands.clear();
        QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        timer->stop();
        QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo"}));
    };
    for (int i = 0; i < 3; ++i) {
        tick();
        QVERIFY(pages->currentWidget()->isEnabled() && fee->isEnabled());
        QCOMPARE(finance->text(), confirmed_finance);
        // A timer event during the in-flight read must not enqueue another.
        QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        QCOMPARE(commands.size(), 1);
        snapshot.pushKV("observed_at", GetTime() + i);
        reply(snapshot);
        QVERIFY(!pending);
        QCOMPARE(fee->value(), 84);
        QCOMPARE(headline->text(), QStringLiteral("Provider is running"));
        QCOMPARE(finance->text(), confirmed_finance);
        QCOMPARE(probe.changes, 0);
        if (focused) QVERIFY(autostart->hasFocus());
    }
    // Changed capital requires a finance continuation, also without page gates.
    auto pool = provider.find_value("pool");
    pool.pushKV("entries", 9);
    provider.pushKV("pool", pool);
    update_snapshot();
    tick();
    reply(snapshot);
    QCOMPARE(commands.back(), QStringLiteral("getpaymasterfinancestatus"));
    QVERIFY(pages->currentWidget()->isEnabled() && fee->isEnabled());
    QCOMPARE(finance->text(), confirmed_finance);
    reply(PaymasterOverviewFinance());
    QCOMPARE(probe.changes, 0);
    // Explicit user intent is serialized after the read, exactly once. It
    // must not save an unrelated offer draft or execute during the observation.
    tick();
    autostart->click();
    QCOMPARE(commands.size(), 1);
    QVERIFY(!pages->currentWidget()->isEnabled());
    autostart->click();
    QCOMPARE(commands.size(), 1);
    reply(snapshot);
    QCOMPARE(commands.back(), QStringLiteral("setpaymasterruntimesettings"));
    QCOMPARE(last_params[0].size(), size_t{1});
    QVERIFY(last_params[0].find_value("autostart").isTrue());
    UniValue saved{UniValue::VOBJ};
    saved.pushKV("autostart", true);
    saved.pushKV("operation_mode", "automatic");
    saved.pushKV("running", true);
    reply(saved);
    provider.pushKV("autostart", true);
    update_snapshot();
    reply(snapshot);
    reply(PaymasterOverviewFinance());
    QCOMPARE(commands.count("setpaymasterruntimesettings"), 1);
    QCOMPARE(fee->value(), 84);
    QVERIFY(pages->currentWidget()->isEnabled());
    // Lost reads invalidate readiness; passive refresh never hides a failure.
    tick();
    reply({}, QStringLiteral("status response lost"));
    QVERIFY(headline->text().contains("unavailable", Qt::CaseInsensitive));
    panel->refreshStatus();
    reply(snapshot);
    reply(PaymasterOverviewFinance());
    tick();
    panel->setPrivacy(true);
    const QString private_finance = finance->text();
    reply(snapshot);
    QCOMPARE(finance->text(), private_finance);
    QVERIFY(!pending);
    panel->setWalletModel(nullptr);
    QCOMPARE(fee->value(), 50);
    QVERIFY(!pending);
    panel->setPrivacy(false);
    if (pending) {
        auto late = std::move(pending);
        pending = {};
        panel->setWalletModel(nullptr);
        const QString reset_headline = headline->text();
        const QString reset_finance = finance->text();
        late(snapshot, {}); // Discard a completion belonging to the previous load.
        QCOMPARE(headline->text(), reset_headline);
        QCOMPARE(finance->text(), reset_finance);
    }
}

void PaymasterWidgetTests::paymasterOverviewAutostart_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* name : {"enable", "disable", "running", "lost_saved", "lost_unsaved",
                             "malformed", "wallet_change", "privacy", "processing_draft", "settings_copy"})
        QTest::newRow(name) << QString::fromLatin1(name);
}

void PaymasterWidgetTests::paymasterOverviewAutostart()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    bool stored = scenario == "disable";
    provider.pushKV("autostart", stored);
    provider.pushKV("running", scenario == "running");
    snapshot.pushKV("provider", provider);
    int writes{0}, reads{0};
    UniValue sent;
    DigiDollarPaymasterWidget::RpcCallback pending;
    panel->setAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue& params, DigiDollarPaymasterWidget::RpcCallback done) {
        if (command == "setpaymasterruntimesettings") {
            ++writes; sent = params; pending = std::move(done);
        } else {
            ++reads;
            provider.pushKV("autostart", stored); snapshot.pushKV("provider", provider);
            if (command == "getpaymasteroperatorinfo") done(snapshot, {});
            else if (command == "getpaymasterinfo") done(provider, {});
            else done({}, QStringLiteral("fixture has no optional page data"));
        }
    });
    panel->setReadinessStatusForTesting(provider);
    panel->setMutationSnapshotsAvailableForTesting(true, true, true);
    panel->setOperatorStatusForTesting(snapshot);
    auto* control = panel->findChild<QCheckBox*>("paymasterProviderAutostart");
    auto* copy = panel->findChild<QCheckBox*>("paymasterSettingsAutostart");
    auto* status = panel->findChild<QLabel*>("paymasterAutostartStatus");
    auto* settings_status = panel->findChild<QLabel*>("paymasterSettingsAutostartStatus");
    auto* processing = panel->findChild<QComboBox*>("paymasterOperationMode");
    QVERIFY(control && copy && status && settings_status && processing);
    QCOMPARE(settings_status->text(), status->text());
    if (scenario == "privacy") {
        panel->setPrivacy(true);
        QVERIFY(!control->isEnabled() && !copy->isEnabled());
        QCOMPARE(writes, 0);
        return;
    }
    if (scenario == "processing_draft") processing->setCurrentIndex(processing->findData("manual"));
    (scenario == "settings_copy" ? copy : control)->setChecked(!stored);
    QTRY_COMPARE(writes, 1);
    QVERIFY(pending);
    QCOMPARE(sent.size(), size_t{1});
    QCOMPARE(sent[0].size(), size_t{1});
    QCOMPARE(sent[0].find_value("autostart").get_bool(), !stored);
    QVERIFY(sent[0].find_value("operation_mode").isNull());
    QVERIFY(!control->isEnabled() && !copy->isEnabled());
    UniValue result{UniValue::VOBJ};
    result.pushKV("operation_mode", "automatic");
    result.pushKV("autostart", !stored);
    result.pushKV("running", scenario == "running");
    auto finish = std::move(pending);
    if (scenario == "wallet_change") {
        panel->setWalletModel(nullptr); finish(result, {});
        QCoreApplication::processEvents();
        QVERIFY(!control->isChecked() && !control->isEnabled());
        return;
    }
    if (scenario == "lost_saved") { stored = !stored; finish({}, QStringLiteral("lost reply")); }
    else if (scenario == "lost_unsaved") finish({}, QStringLiteral("write failed"));
    else if (scenario == "malformed") { result.pushKV("autostart", "unknown"); finish(result, {}); }
    else { stored = !stored; finish(result, {}); }
    QTRY_VERIFY(reads > 0);
    QTRY_COMPARE(control->isChecked(), stored);
    QCOMPARE(copy->isChecked(), stored);
    QCOMPARE(settings_status->text(), status->text());
    QCOMPARE(writes, 1);
    if (scenario == "processing_draft") QCOMPARE(processing->currentData().toString(), QStringLiteral("manual"));
    if (scenario == "lost_unsaved" || scenario == "malformed") QVERIFY(status->text().contains("not saved"));
}

void PaymasterWidgetTests::paymasterOverviewRefill_data()
{
    QTest::addColumn<QString>("scenario");
    QTest::addColumn<QString>("theme");
    for (const char* name : {"enable", "disable", "approve", "decline", "lost_saved", "lost_unsaved",
                             "wallet_change", "draft_preserved", "blocked", "settings_copy", "stale_revision",
                             "new_policy", "approval_privacy", "approval_wallet", "unknown_offer", "unknown_fee",
                             "operator_read_error", "disable_unknown", "expired_offer", "overflow", "offer_changed", "high_fee"})
        QTest::newRow(name) << QString::fromLatin1(name) << QStringLiteral("dark");
    QTest::newRow("approve_light") << QStringLiteral("approve") << QStringLiteral("light");
}

void PaymasterWidgetTests::paymasterOverviewRefill()
{
    QFETCH(QString, scenario);
    QFETCH(QString, theme);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto liquidity = provider.find_value("liquidity");
    auto policy = liquidity.find_value("policy");
    const bool initially_on = scenario == "disable" || scenario == "disable_unknown" || scenario == "blocked";
    policy.pushKV("automatic_replenishment", initially_on);
    const bool needs_review = scenario == "approve" || scenario == "decline" || scenario.startsWith("approval_") || scenario == "new_policy" || scenario == "offer_changed" || scenario == "high_fee";
    policy.pushKV("paid_maintenance_approved", !needs_review);
    policy.pushKV("updated_at", scenario == "new_policy" ? 0 : 100);
    if (scenario == "overflow") policy.pushKV("target_operational_dgb", 16);
    auto offer = provider.find_value("policy");
    if (scenario == "unknown_offer") offer.pushKV("policy_hash", UniValue{});
    if (scenario == "unknown_fee") offer.pushKV("maximum_network_fee_dgb_satoshis", UniValue{});
    if (scenario == "overflow") offer.pushKV("maximum_network_fee_dgb_satoshis", MAX_MONEY);
    if (scenario == "high_fee") offer.pushKV("maximum_network_fee_dgb_satoshis", 50000000);
    provider.pushKV("policy", offer);
    if (scenario == "new_policy") liquidity.pushKV("policy_configured", false);
    liquidity.pushKV("policy", policy);
    UniValue observation;
    QVERIFY(observation.read(R"({"configured":true,"enabled":true,"paid_maintenance_approved":true,"state":"blocked","reason":"PAYMASTER_MAINTENANCE_LIMIT_EXHAUSTED","pending_transaction":false})"));
    liquidity.pushKV("automation_status", observation);
    provider.pushKV("liquidity", liquidity);
    snapshot.pushKV("provider", provider);
    int writes{0}, approvals{0};
    bool operator_unavailable{false};
    UniValue sent;
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "setpaymasterliquiditypolicy") {
            ++writes; sent = params;
            if (scenario == "offer_changed") {
                throw ProviderApplicationError("PAYMASTER_PROVIDER_POLICY_CHANGED");
            }
            if (scenario == "wallet_change") panel->setWalletModel(nullptr);
            if (scenario == "lost_unsaved" || scenario == "stale_revision") throw ProviderApplicationError("PAYMASTER_LIQUIDITY_POLICY_CHANGED");
            policy = params[0]; policy.pushKV("updated_at", 101);
            liquidity.pushKV("policy_configured", true);
            liquidity.pushKV("policy", policy);
            provider.pushKV("liquidity", liquidity); snapshot.pushKV("provider", provider);
            if (scenario == "lost_saved") throw std::runtime_error("lost response");
            return policy;
        }
        if (command == "getpaymasterliquiditystatus") return liquidity;
        if (command == "getpaymasteroperatorinfo") {
            if (operator_unavailable) throw std::runtime_error("injected provider read failure");
            return snapshot;
        }
        if (command == "getpaymasterinfo") return provider;
        throw std::runtime_error("optional fixture data unavailable");
    });
    panel->setReadinessStatusForTesting(provider);
    panel->setLiquidityStatusForTesting(liquidity);
    panel->setOperatorStatusForTesting(snapshot);
    panel->setMutationSnapshotsAvailableForTesting(true, true, true);
    auto* control = panel->findChild<QCheckBox*>("paymasterOverviewRefill");
    auto* copy = panel->findChild<QCheckBox*>("paymasterSettingsRefill");
    auto* status = panel->findChild<QLabel*>("paymasterOverviewRefillStatus");
    auto* target = panel->findChild<QSpinBox*>("paymasterOperationalDgbSlots");
    QVERIFY(control && copy && status && target);
    QCOMPARE(control->isChecked(), initially_on);
    if (scenario == "operator_read_error" || scenario == "disable_unknown") {
        // Establish the configured-provider page access through the real
        // successful observation path before failing its next read. The
        // narrow setters above intentionally do not complete onboarding.
        panel->refreshStatus();
        QVERIFY(control->isEnabled() && copy->isEnabled());
        operator_unavailable = true;
        panel->refreshStatus();
    }
    if (scenario == "disable_unknown") QVERIFY(control->isEnabled() && copy->isEnabled());
    if (scenario == "expired_offer") panel->expireOperatorStatusForTesting();
    if (scenario == "unknown_offer" || scenario == "unknown_fee" || scenario == "operator_read_error" || scenario == "expired_offer" || scenario == "overflow") {
        if (scenario != "overflow" && scenario != "expired_offer") QVERIFY(!control->isEnabled() && !copy->isEnabled());
        // Programmatic dispatch must fail closed too, even when no user click is possible.
        control->setChecked(true);
        QCOMPARE(writes, 0);
        QVERIFY(!control->isChecked() && !copy->isChecked());
        QVERIFY(!panel->findChild<QDialog*>("paymasterRefillApproval"));
        return;
    }
    if (scenario == "blocked") {
        QVERIFY(control->isChecked() && copy->isChecked());
        QVERIFY(status->text().contains("prerequisite") && status->text().contains("budget"));
        QCOMPARE(writes, 0);
        return;
    }
    if (scenario == "draft_preserved") target->setValue(5);
    QTimer approval;
    connect(&approval, &QTimer::timeout, panel.get(), [&] {
        auto* dialog = panel->findChild<QDialog*>("paymasterRefillApproval");
        if (!dialog || !dialog->isVisible()) return;
        ++approvals; approval.stop();
        QTimer::singleShot(1000, dialog, &QDialog::reject);
        if (scenario == "high_fee") {
            bool correct_capital{false};
            for (auto* label : dialog->findChildren<QLabel*>()) correct_capital |= label->text().contains("0.80000000 DGB");
            QVERIFY(correct_capital);
        }
        QCOMPARE(dialog->palette().color(QPalette::Window).name(),
                 theme == "dark" ? QStringLiteral("#0b2419") : QStringLiteral("#eef9f2"));
        const auto screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_REFILL_SCREENSHOT");
        if (!screenshot.isEmpty()) QVERIFY(dialog->grab().save(screenshot + "-" + theme + ".png"));
        if (scenario == "approval_privacy") { panel->setPrivacy(true); return; }
        if (scenario == "approval_wallet") { panel->setWalletModel(nullptr); return; }
        if (scenario == "offer_changed") {
            offer.pushKV("policy_hash", std::string(64, 'c'));
            provider.pushKV("policy", offer);
            snapshot.pushKV("provider", provider);
        }
        dialog->done(scenario == "decline" ? QDialog::Rejected : QDialog::Accepted);
    });
    approval.start(5);
    (scenario == "settings_copy" ? copy : control)->setChecked(!initially_on);
    if (scenario.startsWith("approval_")) {
        QCOMPARE(approvals, 1); QCOMPARE(writes, 0);
        QVERIFY(!panel->findChild<QDialog*>("paymasterRefillApproval"));
        return;
    }
    if (scenario == "decline") {
        QCOMPARE(approvals, 1); QCOMPARE(writes, 0);
        QVERIFY(!control->isChecked() && !copy->isChecked());
        return;
    }
    QTRY_COMPARE(writes, 1);
    QCOMPARE(sent.size(), initially_on ? size_t{2} : size_t{3});
    if (!initially_on) QCOMPARE(sent[2].get_str(), std::string(64, 'b'));
    QCOMPARE(sent[1].getInt<int64_t>(), scenario == "new_policy" ? int64_t{0} : int64_t{100});
    QCOMPARE(sent[0].find_value("target_operational_dgb").getInt<int>(), 1);
    QCOMPARE(sent[0].find_value("automatic_replenishment").get_bool(), !initially_on);
    QVERIFY(sent[0].find_value("paid_maintenance_approved").isTrue());
    QCOMPARE(approvals, needs_review ? 1 : 0);
    if (scenario == "wallet_change") {
        QVERIFY(!control->isEnabled());
        return;
    }
    const bool persisted = scenario != "lost_unsaved" && scenario != "stale_revision" && scenario != "offer_changed";
    QTRY_COMPARE(control->isChecked(), persisted ? !initially_on : initially_on);
    QCOMPARE(copy->isChecked(), control->isChecked());
    QCOMPARE(writes, 1);
    if (scenario == "draft_preserved") {
        QCOMPARE(target->value(), 5);
        QTimer::singleShot(0, [] {
            if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) dialog->done(QMessageBox::Yes);
        });
        auto* page = panel->findChild<QWidget*>("paymasterLiquidityPage");
        page->setEnabled(true);
        panel->findChild<QPushButton*>("paymasterSaveLiquidityPolicyPrimary")->click();
        QCOMPARE(writes, 2);
        QCOMPARE(sent[1].getInt<int64_t>(), int64_t{101});
        QCOMPARE(sent[0].find_value("target_operational_dgb").getInt<int>(), 5);
        QVERIFY(sent[0].find_value("automatic_replenishment").isTrue());
    }
}

void PaymasterWidgetTests::paymasterLiquidityObservationContract_data()
{
    QTest::addColumn<QString>("ingress");
    QTest::addColumn<QString>("payload");
    for (const char* source : {"direct", "operator", "refresh", "quick_error", "quick_malformed", "policy_reconcile", "target_reduction"}) {
        for (const char* value : {"complete", "false_targets", "missing_targets", "wrong_targets", "unknown_state", "missing_cost", "negative_count", "negative_reserved", "missing_planned", "standalone", "automation_off", "unknown_automation"}) {
            QTest::newRow(qPrintable(QStringLiteral("%1-%2").arg(QString::fromLatin1(source), QString::fromLatin1(value)))) << QString::fromLatin1(source) << QString::fromLatin1(value);
        }
    }
}

void PaymasterWidgetTests::paymasterLiquidityObservationContract()
{
    QFETCH(QString, ingress);
    QFETCH(QString, payload);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto* impl = static_cast<PaymasterWidgetImpl*>(panel.get());
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto status = provider.find_value("liquidity");
    auto policy = status.find_value("policy");
    policy.pushKV("updated_at", 100);
    policy.pushKV("automatic_replenishment", false);
    status.pushKV("policy", policy);
    provider.pushKV("liquidity", status);
    snapshot.pushKV("provider", provider);
    UniValue observed = status;
    int writes{0}, releases{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        if (command == "getpaymasterliquiditystatus") return observed;
        if (command == "getpaymasterpoolinfo") return PaymasterLiquidityPoolStatus();
        if (command == "rebalancepaymasterpool") { ++releases; return UniValue{UniValue::VOBJ}; }
        if (command == "setpaymasterliquiditypolicy") {
            ++writes;
            auto saved = params[0];
            saved.pushKV("updated_at", 101);
            observed.pushKV("policy", saved);
            if (ingress == QLatin1String("quick_error")) throw std::runtime_error("injected lost setter reply");
            return UniValue{UniValue::VOBJ}; // A malformed setter reply also requires readback.
        }
        throw std::runtime_error("Unexpected liquidity observation RPC");
    });
    panel->refreshStatus();
    QVERIFY(impl->hasCompleteMutationSnapshots());
    const auto replace = [](UniValue& object, const char* key, const UniValue& replacement) {
        UniValue next{UniValue::VOBJ};
        for (const auto& name : object.getKeys()) if (name != key) next.pushKV(name, object.find_value(name));
        if (!replacement.isNull()) next.pushKV(key, replacement);
        object = std::move(next);
    };
    if (payload == QLatin1String("false_targets")) observed.pushKV("targets_satisfy_provider_policy", false);
    if (payload == QLatin1String("missing_targets")) replace(observed, "targets_satisfy_provider_policy", {});
    if (payload == QLatin1String("wrong_targets")) observed.pushKV("targets_satisfy_provider_policy", "false");
    if (payload == QLatin1String("unknown_state")) observed.pushKV("maintenance_state", "future_state");
    if (payload == QLatin1String("missing_cost")) replace(observed, "maintenance_fee_spent_last_day_satoshis", {});
    if (payload == QLatin1String("missing_planned")) replace(observed, "maintenance_fee_planned_satoshis", {});
    if (payload == QLatin1String("negative_count") || payload == QLatin1String("negative_reserved") || payload == QLatin1String("standalone")) {
        auto counts = observed.find_value("operational_dgb");
        if (payload == QLatin1String("negative_count")) counts.pushKV("missing", -1);
        else if (payload == QLatin1String("negative_reserved")) counts.pushKV("reserved", -1);
        else replace(counts, "reserved", {});
        observed.pushKV("operational_dgb", counts);
    }
    if (payload == QLatin1String("automation_off") || payload == QLatin1String("unknown_automation")) {
        UniValue automation{UniValue::VOBJ};
        automation.pushKV("configured", true);
        automation.pushKV("enabled", false);
        automation.pushKV("paid_maintenance_approved", true);
        automation.pushKV("pending_transaction", false);
        automation.pushKV("reason", "");
        automation.pushKV("state", payload == QLatin1String("automation_off") ? "off" : "future_state");
        observed.pushKV("automation_status", automation);
    }
    const bool valid = payload == QLatin1String("complete") || payload == QLatin1String("false_targets") ||
        payload == QLatin1String("standalone") || payload == QLatin1String("automation_off");
    provider.pushKV("liquidity", observed);
    snapshot.pushKV("provider", provider);
    if (ingress == QLatin1String("operator")) {
        panel->refreshStatus();
    } else if (ingress == QLatin1String("refresh")) {
        impl->liquidity().refreshLiquidityStatus();
    } else if (ingress.startsWith(QLatin1String("quick_"))) {
        impl->liquidity().saveQuickRefill(true);
        QCOMPARE(writes, 1);
    } else if (ingress == QLatin1String("policy_reconcile")) {
        impl->liquidity().reconcileLiquidityPolicySave(policy, "injected lost setter reply");
    } else if (ingress == QLatin1String("target_reduction")) {
        impl->liquidity().liquidityPolicySaved(policy, true);
    } else {
        QCOMPARE(impl->liquidity().applyLiquidityStatus(observed), valid);
    }
    QCOMPARE(impl->liquidity().snapshotAvailable(), valid);
    QCOMPARE(impl->liquidity().targetsSatisfyProviderPolicy(), valid && payload != QLatin1String("false_targets"));
    if (!valid) {
        QVERIFY(!impl->hasCompleteMutationSnapshots());
        QVERIFY(impl->liquidity().overviewSnapshot().isNull());
        QCOMPARE(releases, 0); // Invalid target readback cannot start a release preview.
        const auto* costs = panel->findChild<QLabel*>("paymasterLiquidityMaintenanceCost");
        const auto* budget = panel->findChild<QLabel*>("paymasterLiquidityBudgetStatus");
        const auto* reserves = panel->findChild<QLabel*>("paymasterReserveState");
        const auto* save = panel->findChild<QPushButton*>("paymasterSaveLiquidityPolicyPrimary");
        QVERIFY(costs && budget && reserves && save);
        QVERIFY(costs->text().contains("unavailable"));
        QVERIFY(budget->text().contains("unavailable"));
        QVERIFY(reserves->text().contains("unavailable"));
        QVERIFY(!budget->text().contains("0.00000000"));
        QVERIFY(!save->isEnabled());
        impl->liquidity().saveQuickRefill(true);
        QCOMPARE(writes, ingress.startsWith(QLatin1String("quick_")) ? 1 : 0);
        // A later complete observation restores normal status, including known zero.
        status.pushKV("maintenance_fee_reserved_satoshis", 0);
        status.pushKV("maintenance_fee_planned_satoshis", 0);
        status.pushKV("maintenance_fee_broadcast_satoshis", 0);
        QVERIFY(impl->liquidity().applyLiquidityStatus(status));
        QVERIFY(budget->text().contains("0.00000000"));
    }
}

void PaymasterWidgetTests::paymasterLiquidityUnavailableStillAllowsRevocation()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto* impl = static_cast<PaymasterWidgetImpl*>(panel.get());
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto status = provider.find_value("liquidity");
    auto policy = status.find_value("policy");
    policy.pushKV("updated_at", 100);
    status.pushKV("policy", policy);
    provider.pushKV("liquidity", status);
    snapshot.pushKV("provider", provider);
    int writes{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        if (command == "setpaymasterliquiditypolicy") {
            ++writes;
            if (!params[0].find_value("automatic_replenishment").isFalse()) throw std::runtime_error("New authority is forbidden while unavailable");
            auto saved = params[0];
            saved.pushKV("updated_at", 101);
            status.pushKV("policy", saved);
            provider.pushKV("liquidity", status);
            snapshot.pushKV("provider", provider);
            return saved;
        }
        throw std::runtime_error("Unexpected liquidity revocation RPC");
    });
    panel->refreshStatus();
    QVERIFY(impl->hasCompleteMutationSnapshots());
    QVERIFY(!impl->liquidity().applyLiquidityStatus(UniValue{UniValue::VOBJ}));
    auto* control = panel->findChild<QCheckBox*>("paymasterOverviewRefill");
    QVERIFY(control && control->isChecked() && control->isEnabled());
    control->setChecked(false);
    QCOMPARE(writes, 1);
    QVERIFY(!control->isChecked());
}

void PaymasterWidgetTests::paymasterCapitalOverview_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* scenario : {"ready", "surplus_wrong_pool", "pending", "reserved", "sponsored",
                                 "unsaved_targets", "partial_history", "zero_income", "finance_error",
                                 "malformed_finance", "negative_capital", "wrong_provider"})
        QTest::newRow(scenario) << QString::fromLatin1(scenario);
}

void PaymasterWidgetTests::paymasterCapitalOverview()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    UniValue snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto liquidity = provider.find_value("liquidity");
    auto finance = PaymasterOverviewFinance();
    if (scenario == QLatin1String("surplus_wrong_pool")) {
        liquidity.pushKV("admission_dgb", PaymasterLiquiditySlotStatus(4, 0, 0, 3));
        liquidity.pushKV("operational_dgb", PaymasterLiquiditySlotStatus(0, 0, 1, 1));
    } else if (scenario == QLatin1String("pending")) {
        liquidity.pushKV("operational_dgb", PaymasterLiquiditySlotStatus(0, 1, 0, 1));
    } else if (scenario == QLatin1String("reserved")) {
        auto slot = PaymasterLiquiditySlotStatus(0, 0, 0, 1);
        slot.pushKV("reserved", 1);
        liquidity.pushKV("operational_dgb", slot);
    } else if (scenario == QLatin1String("sponsored")) {
        auto policy = provider.find_value("policy");
        UniValue models{UniValue::VARR};
        models.push_back("sponsored");
        policy.pushKV("funding_models", models);
        provider.pushKV("policy", policy);
        auto targets = liquidity.find_value("policy");
        targets.pushKV("target_admission_carriers", 0);
        targets.pushKV("target_operational_carriers", 0);
        liquidity.pushKV("policy", targets);
        liquidity.pushKV("admission_carriers", PaymasterLiquiditySlotStatus(0, 0, 0, 0));
        liquidity.pushKV("operational_carriers", PaymasterLiquiditySlotStatus(0, 0, 0, 0));
    }
    provider.pushKV("liquidity", liquidity);
    snapshot.pushKV("provider", provider);
    if (scenario == QLatin1String("partial_history")) finance.pushKV("history_partially_reconstructable", true);
    if (scenario == QLatin1String("zero_income")) {
        UniValue summaries, totals;
        QVERIFY(totals.read(R"({"service_fee_income_cents":0,"dgb_operating_cost_satoshis":0,"successful_transfers":0})"));
        summaries.setObject();
        summaries.pushKV("all", totals);
        finance.pushKV("period_summaries", summaries);
    }
    if (scenario == QLatin1String("malformed_finance")) finance = UniValue{UniValue::VOBJ};
    if (scenario == QLatin1String("negative_capital")) {
        auto capital = finance.find_value("pool_capital");
        capital.pushKV("dgb_available_satoshis", -1);
        finance.pushKV("pool_capital", capital);
    }
    if (scenario == QLatin1String("wrong_provider")) finance.pushKV("provider_id", std::string(64, 'b'));
    QStringList commands;
    UniValue finance_params;
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        commands << QString::fromStdString(command);
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasterfinancestatus") {
            finance_params = params;
            if (scenario == QLatin1String("finance_error")) throw std::runtime_error("injected read failure");
            return finance;
        }
        throw std::runtime_error("Unexpected dashboard RPC");
    });
    panel->refreshStatus();
    QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo", "getpaymasterfinancestatus"}));
    QCOMPARE(finance_params[0].find_value("period").get_str(), std::string("all"));
    QVERIFY(finance_params[0].find_value("include_events").isFalse());
    const auto metric = [&](const char* name) { return panel->findChild<QLabel*>(QStringLiteral("paymasterCapital_") + name); };
    auto* status = panel->findChild<QLabel*>("paymasterOverviewFinanceStatus");
    auto* pool_status = panel->findChild<QLabel*>("paymasterOverviewLiquidityStatus");
    QVERIFY(status && pool_status && metric("operational_dgb") && metric("dgb_available"));
    auto* income_card = panel->findChild<QWidget*>("paymasterOverviewFinanceCard");
    auto* capital_card = panel->findChild<QWidget*>("paymasterOverviewLiquidityCard");
    auto* payout_hint = panel->findChild<QLabel*>("paymasterEarningsWithdrawalHint");
    QVERIFY(income_card && capital_card && payout_hint);
    auto* funds = panel->findChild<QWidget*>("paymasterLiquidityPage");
    QVERIFY(funds && funds->isAncestorOf(payout_hint));
    QVERIFY(income_card->isAncestorOf(metric("carrier_earned")));
    QVERIFY(income_card->isAncestorOf(metric("carrier_withdrawable")));
    QVERIFY(capital_card->isAncestorOf(metric("carrier_base")));

    if (scenario == QLatin1String("finance_error") || scenario == QLatin1String("malformed_finance") ||
        scenario == QLatin1String("negative_capital") || scenario == QLatin1String("wrong_provider")) {
        QCOMPARE(status->property("statusKind").toString(), QStringLiteral("action"));
        QVERIFY(status->text().contains("unavailable"));
        QVERIFY(!metric("dgb_available")->text().contains("5"));
    } else {
        QCOMPARE(status->property("statusKind").toString(), scenario == QLatin1String("partial_history") ? QStringLiteral("action") : QStringLiteral("neutral"));
        QVERIFY(status->text().contains("All time · confirmed"));
        QVERIFY(metric("dgb_available")->text().contains("Available: 5 DGB"));
        QVERIFY(metric("dgb_reserved")->text().contains("In use: 1 DGB"));
        QVERIFY(metric("dgb_pending")->text().contains("Awaiting confirmation: 0.5 DGB"));
        QVERIFY(metric("income")->text().contains(" DD"));
        QVERIFY(metric("costs")->text().contains(" DGB"));
        QVERIFY(metric("carrier_base")->text().contains("4.00 DD"));
        QVERIFY(metric("carrier_earned")->text().contains("0.25 DD"));
        QVERIFY(metric("carrier_withdrawable")->text().contains("0.20 DD"));
        QVERIFY(metric("carrier_withdrawable")->text().contains("Below payout minimum"));
        QCOMPARE(metric("maintenance_pending")->property("statusKind").toString(), QStringLiteral("waiting"));
    }
    if (scenario == QLatin1String("surplus_wrong_pool")) {
        QVERIFY(pool_status->property("statusKind").toString() != QLatin1String("ready"));
        QCOMPARE(metric("operational_dgb")->property("statusKind").toString(), QStringLiteral("error"));
    } else if (scenario == QLatin1String("pending") || scenario == QLatin1String("reserved")) {
        QVERIFY(pool_status->property("statusKind").toString() != QLatin1String("ready"));
        QCOMPARE(metric("operational_dgb")->property("statusKind").toString(), QStringLiteral("waiting"));
    } else {
        QCOMPARE(pool_status->property("statusKind").toString(), QStringLiteral("ready"));
    }
    if (scenario == QLatin1String("sponsored"))
        QCOMPARE(metric("operational_carriers")->property("statusKind").toString(), QStringLiteral("neutral"));
    if (scenario == QLatin1String("unsaved_targets")) {
        auto* target = panel->findChild<QSpinBox*>("paymasterOperationalDgbSlots");
        QVERIFY(target);
        target->setValue(16);
        QVERIFY(metric("operational_dgb")->text().contains("1 / 1 ready"));
        QCOMPARE(pool_status->property("statusKind").toString(), QStringLiteral("ready"));
        QCOMPARE(commands.size(), 2); // Editing is not an authorization or RPC.
    }
}

void PaymasterWidgetTests::paymasterOverviewFinanceWalletAndPrivacyBinding()
{
    for (bool close_wallet : {false, true}) {
        std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
        DigiDollarPaymasterWidget::RpcCallback pending;
        QString command;
        panel->setAsyncRpcExecutorForTesting([&](const std::string& method, const UniValue&, DigiDollarPaymasterWidget::RpcCallback callback) {
            QVERIFY(!pending);
            command = QString::fromStdString(method);
            pending = std::move(callback);
        });
        panel->refreshStatus();
        QCOMPARE(command, QStringLiteral("getpaymasteroperatorinfo"));
        auto provider_callback = std::move(pending);
        pending = {};
        provider_callback(GuidedOperatorSnapshot(), {});
        QVERIFY(pending);
        QCOMPARE(command, QStringLiteral("getpaymasterfinancestatus"));
        if (close_wallet) panel->setWalletModel(nullptr);
        else panel->setPrivacy(true);
        auto finance_callback = std::move(pending);
        pending = {};
        finance_callback(PaymasterOverviewFinance(), {});
        QVERIFY(!pending);
        auto* capital = panel->findChild<QWidget*>("paymasterOverviewCapitalDetails");
        auto* status = panel->findChild<QLabel*>("paymasterOverviewFinanceStatus");
        QVERIFY(capital && status);
        QVERIFY(!status->text().contains("1.25"));
        if (close_wallet) {
            for (auto* label : capital->findChildren<QLabel*>()) QVERIFY(!label->text().contains("5"));
        } else {
            QVERIFY(capital->isHidden());
            QVERIFY(panel->findChild<QWidget*>("paymasterOverviewFinanceDetails")->isHidden());
        }
    }
}

void PaymasterWidgetTests::paymasterFinanceReconciliationReadRetry_data()
{
    QTest::addColumn<QString>("stream");
    QTest::addColumn<bool>("wallet_change");
    for (const char* stream : {"overview", "page", "export"}) {
        QTest::newRow(stream) << QString::fromLatin1(stream) << false;
        QTest::newRow(qPrintable(QString::fromLatin1(stream) + "_wallet_change")) << QString::fromLatin1(stream) << true;
    }
}

void PaymasterWidgetTests::paymasterFinanceReconciliationReadRetry()
{
    QFETCH(QString, stream);
    QFETCH(bool, wallet_change);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString filename = directory.filePath(QStringLiteral("finance.csv"));
    panel->setFinanceExportFilenameForTesting(filename);
    bool fail_next{stream == QLatin1String("overview")};
    int failures{0};
    QStringList commands;
    std::vector<std::string> parameters;
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue& params) -> UniValue {
        commands.push_back(QString::fromStdString(method));
        parameters.push_back(params.write());
        if (method == "getpaymasteroperatorinfo") return GuidedOperatorSnapshot();
        if (method != "getpaymasterfinancestatus") throw std::runtime_error("Unexpected mutation during finance retry");
        if (fail_next) {
            fail_next = false;
            ++failures;
            UniValue error{UniValue::VOBJ};
            error.pushKV("code", -4);
            error.pushKV("message", "History is catching up"); // Prose does not select the retry policy.
            UniValue data{UniValue::VOBJ};
            data.pushKV("paymaster_code", "PAYMASTER_FINANCE_RECONCILING");
            data.pushKV("disposition", "retry_before_execution");
            error.pushKV("data", std::move(data));
            throw error;
        }
        return params[0].find_value("include_events").isTrue() ? FinanceTestSnapshot() : PaymasterOverviewFinance();
    });
    panel->refreshStatus();
    if (stream != QLatin1String("overview")) {
        auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
        auto* page = panel->findChild<QScrollArea*>("paymasterFinancesPage");
        QVERIFY(tabs && page);
        fail_next = stream == QLatin1String("page");
        tabs->setCurrentWidget(page);
        if (stream == QLatin1String("export")) {
            auto* export_button = panel->findChild<QPushButton*>("paymasterFinanceExport");
            QVERIFY(export_button && export_button->isEnabled());
            fail_next = true;
            export_button->click();
        }
    }
    QCOMPARE(failures, 1);
    auto* status = panel->findChild<QLabel*>(stream == QLatin1String("overview")
        ? "paymasterOverviewFinanceStatus" : "paymasterFinanceHistoryStatus");
    QVERIFY(status);
    QVERIFY(status->text().contains(QStringLiteral("Reconciling financial history")));
    const int after_failure = commands.size();
    const std::string failed_params = parameters.back();
    QCOMPARE(commands.back(), QStringLiteral("getpaymasterfinancestatus"));
    // Reconciliation is delayed and only repeats the same read. A wallet
    // switch must invalidate that pending work before it accesses the wallet.
    QTest::qWait(50);
    QCOMPARE(commands.size(), after_failure);
    if (wallet_change) {
        panel->setWalletModel(nullptr);
        QTest::qWait(350);
        QCOMPARE(commands.size(), after_failure);
        QVERIFY(!QFile::exists(filename));
    } else {
        QTRY_COMPARE_WITH_TIMEOUT(commands.size(), after_failure + 1, 3000);
        QCOMPARE(commands.back(), QStringLiteral("getpaymasterfinancestatus"));
        QCOMPARE(QString::fromStdString(parameters.back()), QString::fromStdString(failed_params));
        QCOMPARE(failures, 1);
        QVERIFY(!status->text().contains(QStringLiteral("Reconciling financial history")));
        if (stream == QLatin1String("export")) QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(filename), 3000);
    }
}

void PaymasterWidgetTests::paymasterStopAndRelease_data()
{
    QTest::addColumn<QString>("decision");
    QTest::addColumn<bool>("retire");
    for (const char* decision : {"cancel_stop", "stop_only", "cancel_release", "release", "blocked", "bad_receipt", "privacy", "wallet_change"})
        QTest::newRow(decision) << QString::fromLatin1(decision) << false;
    for (const char* decision : {"recovery_release", "recovery_cancel", "recovery_blocked", "recovery_bad_receipt", "recovery_changed"}) {
        QTest::newRow(decision) << QString::fromLatin1(decision) << false;
        QTest::newRow(qPrintable(QStringLiteral("retire_") + decision)) << QString::fromLatin1(decision) << true;
    }
    for (const char* decision : {"cancel_stop", "cancel_release", "release", "blocked", "bad_receipt", "privacy", "wallet_change", "stop_error", "bad_stop",
                                "balance_error", "bad_dgb", "bad_dd", "backup_cancelled", "empty_pool",
                                "uncreated_release", "uncreated_cancel", "uncreated_bad_receipt", "uncreated_missing_count"})
        QTest::newRow(qPrintable(QStringLiteral("retire_") + decision)) << QString::fromLatin1(decision) << true;
}

void PaymasterWidgetTests::paymasterStopAndRelease()
{
    QFETCH(QString, decision);
    QFETCH(bool, retire);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    UniValue backup_status;
    QVERIFY(backup_status.read(R"({"required":true,"reminder_updated_at":1,"last_successful_backup_at":0,"external_backup_acknowledged_at":0})"));
    provider.pushKV("backup_status", backup_status);
    snapshot.pushKV("provider", provider);
    QStringList writes;
    int previews{0}, executions{0}, balance_reads{0}, backup_requests{0};
    panel->setProviderBackupRequestHandler([&] { ++backup_requests; }); // cancelled file dialog: no acknowledgement
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue& params) {
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        if (method == "stoppaymaster") {
            if (decision == "stop_error") throw std::runtime_error("Provider busy");
            if (!params[0].find_value("persistent").isTrue() || !params[0].find_value("pause_setup").isTrue())
                throw std::runtime_error("Stop must be persistent");
            writes << QStringLiteral("stop");
            auto provider = snapshot.find_value("provider");
            provider.pushKV("enabled", false);
            provider.pushKV("running", false);
            provider.pushKV("autostart", false);
            provider.pushKV("start_requested", false);
            provider.pushKV("service_state", "stopped");
            provider.pushKV("ready", false);
            provider.pushKV("active_operations", UniValue{UniValue::VARR});
            UniValue errors{UniValue::VARR};
            errors.push_back("PAYMASTER_SAFETY_LIMIT_EXHAUSTED");
            errors.push_back("PAYMASTER_PROVIDER_NOT_ENABLED");
            provider.pushKV("readiness_errors", errors);
            snapshot.pushKV("provider", provider);
            snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
            UniValue result{UniValue::VOBJ}; result.pushKV("running", decision == "bad_stop"); return result;
        }
        if (method == "releasepaymastercapital") {
            const bool execute = params.size() > 0 && params[0].find_value("execute").isTrue();
            execute ? ++executions : ++previews;
            const bool recovery = params.size() > 0 && params[0].find_value("recovery").isTrue();
            const bool cancel_uncreated = params.size() > 0 && params[0].find_value("cancel_uncreated").isTrue();
            if (cancel_uncreated != (retire && !recovery))
                throw std::runtime_error("Only ordinary retirement reviews cancellation of uncreated funding");
            if (decision.startsWith(QLatin1String("recovery_"))) {
                if (!recovery) throw std::runtime_error("PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED");
                if (decision == QLatin1String("recovery_blocked")) throw std::runtime_error("PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
                if (execute && decision == QLatin1String("recovery_changed")) throw std::runtime_error("PAYMASTER_CAPITAL_RECOVERY_CHECKPOINT_CHANGED");
            }
            if (decision == QLatin1String("blocked")) throw std::runtime_error("PAYMASTER_CAPITAL_RESERVED");
            if (execute && params[0].find_value("plan_id").get_str() != std::string(64, 'c'))
                throw std::runtime_error("Unreviewed release plan");
            if (execute) {
                writes << QStringLiteral("release");
                auto provider = snapshot.find_value("provider");
                auto liquidity = PaymasterLiquidityStatus("waiting_for_maintenance_approval", true, false, 1);
                auto policy = liquidity.find_value("policy");
                policy.pushKV("automatic_replenishment", false);
                policy.pushKV("paid_maintenance_approved", false);
                liquidity.pushKV("policy", policy);
                provider.pushKV("liquidity", liquidity);
                snapshot.pushKV("provider", provider);
            }
            UniValue result{UniValue::VOBJ};
            result.pushKV("executed", execute);
            result.pushKV("plan_id", std::string(64, execute && decision == QLatin1String("bad_receipt") ? 'd' : 'c'));
            result.pushKV("pool_entries", decision == "empty_pool" ? 0 : 8);
            result.pushKV("dgb_satoshis", decision == "empty_pool" ? 0 : 100000000);
            result.pushKV("dd_cents", decision == "empty_pool" ? 0 : 425);
            result.pushKV("network_fee_satoshis", 0);
            if (decision != "uncreated_missing_count")
                result.pushKV("uncreated_maintenance", decision.startsWith("uncreated_")
                    ? (execute && decision == "uncreated_bad_receipt" ? 2 : 1) : 0);
            result.pushKV("recovery_release", recovery && !(execute && decision == "recovery_bad_receipt"));
            return result;
        }
        if (method == "getbalances") {
            ++balance_reads;
            if (decision == "balance_error") throw std::runtime_error("Balance unavailable");
            UniValue result;
            result.read(R"({"mine":{"trusted":12.00000001,"untrusted_pending":0.5,"immature":3,"used":0.2}})");
            if (decision == "bad_dgb") result.read(R"({"mine":{"trusted":-1,"untrusted_pending":0,"immature":0}})");
            return result;
        }
        if (method == "getdigidollarbalance") {
            if (params.size() != 2 || params[0].get_str() != "" || params[1].getInt<int>() != 0)
                throw std::runtime_error("Pending DD must be included");
            UniValue result;
            result.read(R"({"confirmed":1234,"unconfirmed":50,"total":1284})");
            if (decision == "bad_dd") result.pushKV("total", 1283);
            return result;
        }
        throw std::runtime_error("Unexpected stop RPC");
    });
    panel->refreshStatus();
    auto* button = panel->findChild<QPushButton*>(retire ? "paymasterOperatorRetire" : "paymasterOperatorStop");
    auto* status = panel->findChild<QLabel*>("paymasterStopStatus");
    QVERIFY(button && status && button->isEnabled());
    bool default_checked_correctly{false}, reviewed{false};
    QTimer answer;
    connect(&answer, &QTimer::timeout, panel.get(), [&] {
        if (auto* dialog = panel->findChild<QDialog*>("paymasterStopDialog"); dialog && dialog->isVisible()) {
            auto* release = dialog->findChild<QCheckBox*>("paymasterStopReleaseAll");
            if (retire) {
                QVERIFY(!release);
                auto* notice = dialog->findChild<QLabel*>("paymasterRetirementReleaseNotice");
                QVERIFY(notice && notice->text().contains("approve the exact release separately"));
                default_checked_correctly = true;
            } else {
                QVERIFY(release && release->isEnabled());
                default_checked_correctly = !release->isChecked();
                release->click();
                QVERIFY(release->isChecked());
                release->click();
                QVERIFY(!release->isChecked());
                release->setChecked(decision != QLatin1String("stop_only"));
            }
            dialog->done(decision == QLatin1String("cancel_stop") ? QDialog::Rejected : QDialog::Accepted);
        } else if (auto* review = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            QVERIFY(review->text().contains(decision == "empty_pool" ? "0.00 DD" : "4.25 DD"));
            if (decision.startsWith(QLatin1String("recovery_"))) {
                QVERIFY(review->text().contains("permanently retires this provider identity"));
                QVERIFY(review->text().contains("normal Send pages"));
            }
            reviewed = true;
            if (decision.startsWith("uncreated_")) {
                QVERIFY(review->text().contains("Also cancel 1 reserve-funding task"));
                QVERIFY(review->text().contains("Signed work is not cancelled"));
            }
            if (decision == QLatin1String("privacy")) panel->setPrivacy(true);
            if (decision == QLatin1String("wallet_change")) panel->setWalletModel(nullptr);
            review->done(decision == QLatin1String("cancel_release") || decision == QLatin1String("recovery_cancel") ||
                         decision == QLatin1String("uncreated_cancel") ? QMessageBox::No : QMessageBox::Yes);
        }
    });
    answer.start(10);
    button->click();
    answer.stop();
    QVERIFY(default_checked_correctly);
    QCOMPARE(writes.count(QStringLiteral("stop")), decision == "cancel_stop" || decision == "stop_error" ? 0 : 1);
    const bool approved = QStringList{"release", "bad_receipt", "balance_error", "bad_dgb", "bad_dd", "backup_cancelled", "empty_pool", "recovery_release", "recovery_bad_receipt", "recovery_changed", "uncreated_release", "uncreated_bad_receipt"}.contains(decision);
    QCOMPARE(executions, approved ? 1 : 0);
    const bool stop_confirmed = !QStringList{"cancel_stop", "stop_only", "stop_error", "bad_stop"}.contains(decision);
    QCOMPARE(previews, stop_confirmed ? (decision.startsWith(QLatin1String("recovery_")) ? 2 : 1) : 0);
    if (approved) QVERIFY(reviewed);
    if (decision == QLatin1String("release")) QVERIFY(status->text().contains(retire ? "Review the remaining funds" : "all reviewed pool capital"));
    if (decision == QLatin1String("bad_receipt")) QVERIFY(status->text().contains("unclear"));
    if (decision == "uncreated_bad_receipt") QVERIFY(status->text().contains("unclear"));
    if (decision == "uncreated_missing_count") {
        QVERIFY(!reviewed);
        QVERIFY(status->text().contains("preview is invalid"));
    }
    if (decision == QLatin1String("blocked")) QVERIFY(status->text().contains("capital was not released"));
    if (decision == QLatin1String("recovery_release")) QVERIFY(status->text().contains("identity permanently retired"));
    if (decision == QLatin1String("recovery_bad_receipt")) QVERIFY(status->text().contains("unclear"));
    if (decision == QLatin1String("recovery_changed")) {
        QVERIFY(status->text().contains("No capital release was confirmed"));
        QVERIFY(!status->text().contains("PAYMASTER_"));
    }
    if (decision == QLatin1String("recovery_blocked")) {
        QVERIFY(status->text().contains("capital was not released"));
        QVERIFY(!status->text().contains("PAYMASTER_"));
    }
    if (decision == "stop_error" || decision == "bad_stop") QVERIFY(status->text().contains("Stop not confirmed"));
    const bool balance_review = retire && approved && decision != "bad_receipt" &&
        decision != "recovery_bad_receipt" && decision != "recovery_changed" && decision != "uncreated_bad_receipt";
    QCOMPARE(balance_reads, balance_review ? 1 : 0);
    auto* summary = panel->findChild<QGroupBox*>("paymasterRetirementSummary");
    auto* balances = panel->findChild<QLabel*>("paymasterRetirementBalances");
    QVERIFY(summary && balances);
    QCOMPARE(summary->isHidden(), !balance_review);
    if (balance_review) {
        if (decision == "balance_error" || decision == "bad_dgb" || decision == "bad_dd") {
            QVERIFY(balances->text().contains("could not be verified"));
            QVERIFY(status->text().contains("incomplete"));
        } else {
            QVERIFY(balances->text().contains("12.00000001 DGB"));
            QVERIFY(balances->text().contains("12.34 DD"));
            QVERIFY(balances->text().contains("0.50 DD"));
            QVERIFY(balances->text().contains("DGB excluded by address-reuse avoidance"));
        }
    }
    if (decision == "backup_cancelled") {
        auto* backup = panel->findChild<QPushButton*>("paymasterRetirementBackup");
        QVERIFY(backup && backup->isEnabled());
        backup->click();
        QCOMPARE(backup_requests, 1);
        QVERIFY(panel->findChild<QLabel*>("paymasterRetirementBackupStatus")->text().contains("still recommended"));
        QCOMPARE(writes, QStringList({"stop", "release"}));
    }
    if (decision == "release") {
        QVERIFY(status->text().contains(retire ? "Provider stopped and pool capital released" : "all reviewed pool capital"));
        auto resumed = GuidedOperatorSnapshot();
        auto running = resumed.find_value("provider");
        running.pushKV("running", true);
        running.pushKV("service_state", "active");
        resumed.pushKV("provider", running);
        resumed.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(running, 0, 100));
        panel->setOperatorStatusForTesting(resumed);
        QVERIFY(status->isHidden());
        QVERIFY(status->text().isEmpty());
        QVERIFY(summary->isHidden());
        panel->setPrivacy(true);
        panel->setPrivacy(false);
        QVERIFY(status->isHidden()); // Toggling privacy must not resurrect it.
        QVERIFY(status->text().isEmpty());
    }

    if (retire && QStringList{"empty_pool", "balance_error", "cancel_release", "blocked", "uncreated_release", "uncreated_cancel"}.contains(decision)) {
        auto* headline = panel->findChild<QLabel*>("paymasterOperatorHeadline");
        QCOMPARE(headline->text(), QStringLiteral("Paymaster is stopped"));
        QCOMPARE(panel->findChild<QLabel*>("paymasterLifecycleStatus")->text(), headline->text());
        QVERIFY(!panel->findChild<QLabel*>("paymasterOperatorHint")->text().contains("reserves and limits are retained"));
        QVERIFY(panel->findChild<QLabel*>("paymasterLive_user_paid")->text().contains("provider stopped"));
        QVERIFY(panel->findChild<QPushButton*>("paymasterLifecycleStart")->isEnabled());
        QVERIFY(!panel->findChild<QPushButton*>("paymasterOperatorStop")->isEnabled());
        if (executions == 1) {
            auto* capital = panel->findChild<QLabel*>("paymasterOverviewLiquidityStatus");
            QVERIFY(capital->text().contains("Refill off"));
            QCOMPARE(capital->property("statusKind").toString(), QStringLiteral("neutral"));
        }
    }

}

void PaymasterWidgetTests::paymasterHomeStartIsSeparateFromSettings()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    QTimer::singleShot(0, [] {
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) dialog->button(QMessageBox::Yes)->click();
    });
    panel->findChild<QPushButton*>("paymasterChooseExpertSetup")->click();
    int calls{0};
    panel->setRpcExecutorForTesting([&](const std::string&, const UniValue&) {
        ++calls;
        return UniValue{UniValue::VOBJ};
    });
    auto* start = panel->findChild<QPushButton*>("paymasterOperatorStart");
    auto* settings_start = panel->findChild<QPushButton*>("paymasterLifecycleStart");
    auto* next = panel->findChild<QPushButton*>("paymasterOperatorNextAction");
    auto* overview = panel->findChild<QWidget*>("paymasterOverviewPage");
    QVERIFY(start && next && overview && overview->isAncestorOf(start));
    QVERIFY(settings_start);
    QVERIFY(!start->isEnabled());
    QVERIFY(!settings_start->isEnabled());
    auto snapshot = GuidedOperatorSnapshot();
    panel->setOperatorStatusForTesting(snapshot);
    QVERIFY(start->isEnabled());
    QVERIFY(settings_start->isEnabled());
    QVERIFY(next->isHidden()); // No duplicate Start button.
    UniValue diagnostics;
    QVERIFY(diagnostics.read(R"([{"code":"PAYMASTER_BACKUP_REQUIRED","state":"action_required","action":"backup_wallet","area":"wallet"}])"));
    snapshot.pushKV("diagnostics", diagnostics);
    panel->setOperatorStatusForTesting(snapshot);
    QVERIFY(start->isEnabled()); // Reminder is not a readiness gate.
    QVERIFY(next->isHidden()); // Start remains the single primary action.
    QVERIFY(panel->findChild<QPushButton*>("paymasterOverviewBackupNow"));
    QTimer answer;
    connect(&answer, &QTimer::timeout, panel.get(), [&] {
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
            dialog->done(QMessageBox::Cancel);
    });
    answer.start(10);
    start->click();
    settings_start->click();
    answer.stop();
    QCOMPARE(calls, 0);
    for (const char* scenario : {"locked", "not_ready", "no_identity", "running", "unknown"}) {
        auto current = snapshot;
        auto provider = current.find_value("provider");
        if (std::string(scenario) == "locked") provider.pushKV("wallet_locked", true);
        if (std::string(scenario) == "not_ready") provider.pushKV("ready", false);
        if (std::string(scenario) == "no_identity") provider.pushKV("provider_id", "");
        if (std::string(scenario) == "running") {
            provider.pushKV("running", true);
            provider.pushKV("service_state", "active");
        }
        if (std::string(scenario) == "unknown") current.pushKV("schema_version", 999);
        current.pushKV("provider", provider);
        panel->setOperatorStatusForTesting(current);
        if (std::string(scenario) == "running") {
            auto* headline = panel->findChild<QLabel*>("paymasterOperatorHeadline");
            QVERIFY(headline && headline->text().contains("running", Qt::CaseInsensitive));
            QVERIFY(!headline->text().contains("backup", Qt::CaseInsensitive));
            QVERIFY(!panel->findChild<QPushButton*>("paymasterOperatorPause")->isHidden());
            const auto screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_PAGES_SCREENSHOT");
            if (!screenshot.isEmpty()) {
                panel->setRpcExecutorForTesting([current](const std::string& command, const UniValue&) {
                    if (command == "getpaymasteroperatorinfo") return current;
                    if (command == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
                    if (command == "getpaymasterinfo") return current.find_value("provider");
                    if (command == "getpaymasterliquiditystatus") return current.find_value("provider").find_value("liquidity");
                    if (command == "getpaymastersafetystatus") return current.find_value("safety");
                    return UniValue{UniValue::VOBJ};
                });
                panel->refreshStatus();
                panel->setReadinessStatusForTesting(provider);
                panel->setLiquidityStatusForTesting(provider.find_value("liquidity"));
                QTimer::singleShot(0, [] {
                    if (auto* confirm = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) confirm->done(QMessageBox::Yes);
                });
                panel->findChild<QPushButton*>("paymasterChooseExpertSetup")->click();
                auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
                panel->setObjectName("paymasterWidget");
                panel->resize(820, 720);
                for (const auto* theme : {"dark", "light"}) {
                    QFile css(QString(":/css/") + theme);
                    QVERIFY(css.open(QIODevice::ReadOnly));
                    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
                    for (const auto* page : {"paymasterOverviewPage", "paymasterLiquidityPage"}) {
                        SelectPaymasterPage(pages, panel->findChild<QWidget*>(page));
                        panel->show();
                        QVERIFY(QTest::qWaitForWindowExposed(panel.get()));
                        QCoreApplication::processEvents();
                        QVERIFY(panel->grab().save(screenshot + "-" + theme + "-" + page + ".png"));
                    }
                }
                pages->setCurrentWidget(overview);
                panel->hide();
            }
        }
        QVERIFY2(!start->isEnabled(), scenario);
        QVERIFY2(!settings_start->isEnabled(), scenario);
        start->click();
        settings_start->click();
        QCOMPARE(calls, 0);
    }
    panel->setOperatorStatusForTesting(snapshot);
    panel->setPrivacy(true);
    QVERIFY(!start->isEnabled());
    QVERIFY(!settings_start->isEnabled());
    QVERIFY(!panel->findChild<QPushButton*>("paymasterLifecyclePause")->isEnabled());
    QCOMPARE(calls, 0);
}

void PaymasterWidgetTests::paymasterRetirementLateResults_data()
{
    QTest::addColumn<QString>("phase");
    QTest::addColumn<bool>("wallet_change");
    for (const char* phase : {"stop", "preview", "execute", "dgb", "dd"}) {
        for (bool wallet_change : {false, true})
            QTest::newRow(qPrintable(QString::fromLatin1(phase) + (wallet_change ? "_wallet" : "_privacy")))
                << QString::fromLatin1(phase) << wallet_change;
    }
}

void PaymasterWidgetTests::paymasterRetirementLateResults()
{
    QFETCH(QString, phase);
    QFETCH(bool, wallet_change);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    DigiDollarPaymasterWidget::RpcCallback pending;
    QString command;
    UniValue parameters;
    QStringList calls;
    panel->setAsyncRpcExecutorForTesting([&](const std::string& method, const UniValue& params, DigiDollarPaymasterWidget::RpcCallback callback) {
        QVERIFY(!pending);
        command = QString::fromStdString(method);
        parameters = params;
        calls << command;
        pending = std::move(callback);
    });
    const auto reply = [&](const UniValue& result) {
        QVERIFY(pending);
        auto callback = std::move(pending); pending = {};
        callback(result, {});
    };
    panel->refreshStatus();
    QCOMPARE(command, QStringLiteral("getpaymasteroperatorinfo"));
    reply(GuidedOperatorSnapshot());
    QCOMPARE(command, QStringLiteral("getpaymasterfinancestatus"));
    reply(PaymasterOverviewFinance());
    QVERIFY(!pending);
    auto* retire = panel->findChild<QPushButton*>("paymasterOperatorRetire");
    QVERIFY(retire && retire->isEnabled());
    QTimer answer;
    connect(&answer, &QTimer::timeout, panel.get(), [&] {
        if (auto* dialog = panel->findChild<QDialog*>("paymasterStopDialog"); dialog && dialog->isVisible())
            dialog->accept();
        else if (auto* review = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
            review->done(QMessageBox::Yes);
    });
    answer.start(10);
    retire->click();
    for (const char* stage : {"stop", "preview", "execute", "dgb", "dd"}) {
        QVERIFY(pending);
        auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
        QVERIFY(tabs && tabs->isEnabled());
        const auto calls_before_clicks = calls;
        for (auto* button : tabs->findChildren<QPushButton*>()) {
            QVERIFY(!button->isEnabled());
            button->click();
        }
        QCOMPARE(calls, calls_before_clicks);
        UniValue result{UniValue::VOBJ};
        const QString current = QString::fromLatin1(stage);
        if (current == "stop") {
            QCOMPARE(command, QStringLiteral("stoppaymaster"));
            result.pushKV("running", false);
        } else if (current == "preview" || current == "execute") {
            QCOMPARE(command, QStringLiteral("releasepaymastercapital"));
            if (current == "execute") {
                QVERIFY(parameters[0].find_value("execute").isTrue());
                QCOMPARE(parameters[0].find_value("plan_id").get_str(), std::string(64, 'c'));
            }
            result.pushKV("executed", current == "execute");
            QVERIFY(parameters[0].find_value("cancel_uncreated").isTrue());
            result.pushKV("uncreated_maintenance", 0);
            result.pushKV("plan_id", std::string(64, 'c'));
            result.pushKV("pool_entries", 0);
            result.pushKV("dgb_satoshis", 0);
            result.pushKV("dd_cents", 0);
            result.pushKV("network_fee_satoshis", 0);
        } else if (current == "dgb") {
            QCOMPARE(command, QStringLiteral("getbalances"));
            QVERIFY(result.read(R"({"mine":{"trusted":12.3456,"untrusted_pending":0,"immature":0}})"));
        } else {
            QCOMPARE(command, QStringLiteral("getdigidollarbalance"));
            QVERIFY(result.read(R"({"confirmed":2345,"unconfirmed":0,"total":2345})"));
        }
        if (current == phase) {
            if (wallet_change) panel->setWalletModel(nullptr);
            else panel->setPrivacy(true);
            const auto count = calls.size();
            reply(result);
            QVERIFY(!pending);
            QCOMPARE(calls.size(), count); // no follow-on mutation, balance read or backup
            QVERIFY(panel->findChild<QGroupBox*>("paymasterRetirementSummary")->isHidden());
            QVERIFY(panel->findChild<QLabel*>("paymasterRetirementBalances")->text().isEmpty());
            QVERIFY(panel->findChild<QLabel*>("paymasterStopStatus")->isHidden());
            answer.stop();
            return;
        }
        reply(result);
    }
    QFAIL("Requested retirement boundary was not exercised");
}

void PaymasterWidgetTests::paymasterGuidedRestoreHasOneApproval_data()
{
    QTest::addColumn<QString>("decision");
    for (const char* decision : {"approve", "cancel", "privacy", "wallet_change",
             "repair_approve", "repair_cancel", "repair_privacy", "repair_wallet_change",
             "repair_changed_settings", "repair_changed_cost", "repair_lost_reply", "repair_write_failed", "repair_retry"})
        QTest::newRow(decision) << QString::fromLatin1(decision);
}

void PaymasterWidgetTests::paymasterGuidedRestoreHasOneApproval()
{
    QFETCH(QString, decision);
    const bool repair = decision.startsWith("repair_");
    const QString outcome = repair ? decision.mid(7) : decision;
    const bool approved = outcome != "cancel" && outcome != "privacy" && outcome != "wallet_change";
    const bool completes = outcome == "approve" || outcome == "lost_reply" || outcome == "retry";
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    UniValue snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("pool_ready", false);
    provider.pushKV("active_operations", UniValue{UniValue::VARR});
    if (repair) {
        provider.pushKV("enabled", false);
        provider.pushKV("ready", false);
        auto liquidity = provider.find_value("liquidity");
        auto policy = liquidity.find_value("policy");
        policy.pushKV("updated_at", 100);
        policy.pushKV("target_operational_carriers", 0);
        liquidity.pushKV("policy", policy);
        liquidity.pushKV("targets_satisfy_provider_policy", false);
        liquidity.pushKV("maintenance_state", "waiting_for_target_configuration");
        provider.pushKV("liquidity", liquidity);
        UniValue diagnostics;
        diagnostics.read(R"([{"code":"PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE","state":"action_required","severity":"warning","area":"liquidity","action":"review_liquidity"}])");
        snapshot.pushKV("diagnostics", diagnostics);
    }
    snapshot.pushKV("provider", provider);
    const auto saved_policy = provider.find_value("liquidity").find_value("policy");
    int previews{0}, executions{0}, confirmations{0}, writes{0}, starts{0}, enables{0};
    UniValue write_params;
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "setpaymasterliquiditypolicy") {
            ++writes;
            write_params = params;
            UniValue expected = saved_policy;
            expected.pushKV("target_operational_carriers", 1);
            for (const auto& key : params[0].getKeys()) {
                if (params[0].find_value(key).write() != expected.find_value(key).write())
                    throw std::runtime_error("Restore changed an unrelated setting");
            }
            if (outcome == "write_failed") throw std::runtime_error("Write failed");
            auto liquidity = provider.find_value("liquidity");
            auto persisted = params[0];
            persisted.pushKV("updated_at", 101);
            liquidity.pushKV("policy", persisted);
            liquidity.pushKV("targets_satisfy_provider_policy", true);
            provider.pushKV("liquidity", liquidity);
            snapshot.pushKV("provider", provider);
            if (outcome == "lost_reply") throw std::runtime_error("Reply lost after durable write");
            return persisted;
        }
        if (command == "setpaymasterenabled") {
            ++enables;
            provider.pushKV("enabled", true);
            snapshot.pushKV("provider", provider);
            UniValue result{UniValue::VOBJ}; result.pushKV("enabled", true); return result;
        }
        if (command == "startpaymaster") {
            ++starts;
            if (!params[0].find_value("wait_for_readiness").isTrue()) throw std::runtime_error("Missing reviewed deferred start");
            UniValue result{UniValue::VOBJ}; result.pushKV("start_requested", true); return result;
        }
        if (command != "preparepaymasterpool") throw std::runtime_error("Unexpected guided operation");
        if (params[0].find_value("operational_carrier_slots").getInt<int>() != 1)
            throw ProviderApplicationError("PAYMASTER_USER_PAID_REQUIRES_CARRIER_POOL", "reconcile", RPC_INVALID_PARAMETER);
        const bool execute = params[0].find_value("execute").isTrue();
        execute ? ++executions : ++previews;
        if (outcome == "retry" && previews == 1)
            throw ProviderApplicationError("PAYMASTER_USER_PAID_REQUIRES_CARRIER_POOL", "reconcile", RPC_INVALID_PARAMETER);
        UniValue result;
        result.read(R"({"accepted":false,"cancelled":false,"executed":false,"preparation":[],
            "maximum_fee_satoshis":50000000,"maximum_total_fee_satoshis":50000000,
            "admission_dgb_slots":3,"operational_dgb_slots":1,"admission_carrier_slots":3,"operational_carrier_slots":1,
            "missing_admission_dgb_slots":0,"missing_operational_dgb_slots":0,
            "missing_admission_carrier_slots":0,"missing_operational_carrier_slots":1,
            "admission_dgb_satoshis_each":10000000,"operational_dgb_satoshis_each":20000000,"carrier_cents_each":100,
            "total_output_satoshis":0,"total_carrier_cents":100})");
        const std::string plan(64, writes ? 'd' : 'c');
        result.pushKV("plan_id", plan);
        if (writes && outcome == "changed_cost") {
            result.pushKV("missing_admission_dgb_slots", 1);
            result.pushKV("total_output_satoshis", 10000000);
        }
        result.pushKV("accepted", execute);
        if (execute) {
            if (params[0].find_value("plan_id").get_str() != plan ||
                params[0].find_value("maximum_fee_satoshis").getInt<int64_t>() != 50000000)
                throw std::runtime_error("Reviewed scope changed");
            UniValue pending;
            pending.read(R"([{"state":"pending_creation","error":"","confirmations":0,"required_confirmations":1}])");
            provider.pushKV("active_operations", pending);
            snapshot.pushKV("provider", provider);
        }
        return result;
    });
    panel->refreshStatus();
    auto* restore = panel->findChild<QPushButton*>("paymasterRestoreTask");
    auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
    QVERIFY(restore && status);
    QVERIFY(restore->isEnabled());
    auto* primary = panel->findChild<QPushButton*>("paymasterOperatorNextAction");
    QVERIFY(primary);
    if (repair) {
        QVERIFY(primary->text().contains("Restore reserves and start"));
        QVERIFY(restore->isHidden());
        QVERIFY(panel->findChild<QPushButton*>("paymasterOverviewLiquidityAction")->isHidden());
    }
    QTimer response;
    response.setInterval(0);
    connect(&response, &QTimer::timeout, [&] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!dialog) return;
        ++confirmations;
        const QString review = dialog->text();
        const bool amounts_visible = review.contains("1.00 DD");
        QVERIFY(review.contains("0.50000000 DGB"));
        if (repair) {
            QVERIFY(review.contains(QString::fromUtf8("Payment reserves: 0 → 1")));
            QVERIFY(review.contains("Unchanged maintenance limits"));
            QVERIFY(review.contains("Start the provider automatically"));
            QCOMPARE(writes, 0);
        }
        if (outcome == "changed_settings") {
            auto changed = provider.find_value("policy"); changed.pushKV("fee_rate_bps", 75);
            provider.pushKV("policy", changed); snapshot.pushKV("provider", provider);
        }
        if (outcome == "privacy") panel->setPrivacy(true);
        if (outcome == "wallet_change") panel->setWalletModel(nullptr);
        dialog->button(approved ? QMessageBox::Yes : QMessageBox::Cancel)->click();
        response.stop();
        QVERIFY2(amounts_visible, qPrintable(dialog->text()));
    });
    response.start();
    QTimer::singleShot(5000, panel.get(), [] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) dialog->reject();
    });
    (repair ? primary : restore)->click();
    if (outcome == "retry") {
        auto* next = panel->findChild<QPushButton*>("paymasterContinueTask");
        QVERIFY(next && next->isEnabled());
        QVERIFY(next->text().contains("Restore required reserves"));
        QVERIFY(status->text().contains("too low to receive service fees"));
        QVERIFY(!status->text().contains("PAYMASTER_"));
        next->click();
    }
    QTRY_COMPARE(confirmations, 1);
    QCOMPARE(previews, outcome == "retry" ? 3 : repair && approved && outcome != "changed_settings" && outcome != "write_failed" ? 2 : 1);
    QCOMPARE(writes, repair && approved && outcome != "changed_settings" ? 1 : 0);
    if (writes) {
        QCOMPARE(write_params.size(), size_t{3});
        QCOMPARE(write_params[1].getInt<int64_t>(), saved_policy.find_value("updated_at").getInt<int64_t>());
        QCOMPARE(write_params[2].get_str(), std::string(64, 'b'));
    }
    QCOMPARE(executions, completes ? 1 : 0);
    QCOMPARE(starts, repair && completes ? 1 : 0);
    QCOMPARE(enables, repair && completes ? 1 : 0);
    if (outcome == "changed_settings") QVERIFY(status->text().contains("settings changed during review"));
    if (outcome == "changed_cost") QVERIFY(status->text().contains("funding requirement changed"));
    if (outcome == "write_failed") QVERIFY(status->text().contains("settings do not match"));
    if (completes) {
        QVERIFY(status->text().contains("No confirmation is pending"));
        QVERIFY(!status->text().contains("4/5"));
        QVERIFY(!restore->isEnabled());
        restore->click();
        QCOMPARE(executions, 1);
        provider.pushKV("pool_ready", true);
        provider.pushKV("active_operations", UniValue{UniValue::VARR});
        snapshot.pushKV("provider", provider);
        panel->refreshStatus();
        QVERIFY(status->text().contains("Task complete"));
        QVERIFY(restore->isEnabled());
    }
}

void PaymasterWidgetTests::paymasterGuidedCapitalTasks_data()
{
    QTest::addColumn<QString>("mode");
    QTest::addColumn<QString>("decision");
    for (const char* mode : {"all_excess", "release_slot", "rebalancepaymasterpool"})
        for (const char* decision : {"approve", "cancel", "lost_reply"})
            QTest::newRow((std::string(mode) + "-" + decision).c_str()) << QString::fromLatin1(mode) << QString::fromLatin1(decision);
    for (const char* decision : {"below_minimum", "zero_earnings", "one_cent_short", "minimum_error", "unknown_error",
                                 "known_code_text_only", "known_code_unstructured_rpc"})
        QTest::newRow(decision) << QStringLiteral("all_excess") << QString::fromLatin1(decision);
    for (const char* decision : {"fresh_selection", "selection_reordered", "empty_pool", "invalid_pool", "pool_read_error",
                                 "slot_unavailable_preview", "slot_unavailable_execute", "plan_changed", "target_zero"})
        QTest::newRow(decision) << QStringLiteral("release_slot") << QString::fromLatin1(decision);
    QTest::newRow("release-slot-wallet-selection") << QStringLiteral("release_slot") << QStringLiteral("wallet_selection");
    for (const char* decision : {"no_excess", "negative_preview", "carrier_preview", "missing_revision",
                                 "changed_receipt", "missing_txid", "excess_fee", "wrong_plan"})
        QTest::newRow(decision) << QStringLiteral("rebalancepaymasterpool") << QString::fromLatin1(decision);
}

void PaymasterWidgetTests::paymasterGuidedCapitalTasks()
{
    QFETCH(QString, mode);
    QFETCH(QString, decision);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    UniValue snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("active_operations", UniValue{UniValue::VARR});
    auto liquidity = provider.find_value("liquidity");
    auto policy = liquidity.find_value("policy");
    policy.pushKV("updated_at", decision == "missing_revision" ? UniValue{} : UniValue{1});
    liquidity.pushKV("policy", policy);
    const bool below_minimum = decision == QLatin1String("below_minimum") || decision == QLatin1String("zero_earnings") || decision == QLatin1String("one_cent_short");
    const qint64 earnings = decision == QLatin1String("below_minimum") ? 6 : decision == QLatin1String("zero_earnings") ? 0 : decision == QLatin1String("one_cent_short") ? 99 : 100;
    liquidity.pushKV("carrier_withdrawable_excess_cents", earnings);
    provider.pushKV("liquidity", liquidity);
    snapshot.pushKV("provider", provider);
    int previews{0}, executions{0}, approvals{0}, pauses{0}, selections{0}, pool_reads{0};
    auto current_pool = PaymasterLiquidityPoolStatus();
    UniValue current_entries{UniValue::VARR};
    auto current_reserve = current_pool.find_value("pool")[0];
    const bool replaced = decision == "fresh_selection" || decision == "selection_reordered";
    if (replaced) current_reserve.pushKV("txid", std::string(64, 'b'));
    if (decision == "empty_pool") current_reserve.pushKV("state", "reserved");
    current_entries.push_back(current_reserve);
    current_pool.pushKV("pool", current_entries);
    const QString release_error = decision == "plan_changed" ? QStringLiteral("PAYMASTER_CARRIER_WITHDRAWAL_PLAN_CHANGED") :
        decision == "target_zero" ? QStringLiteral("PAYMASTER_OPERATIONAL_CARRIER_TARGET_ALREADY_ZERO") :
        QStringLiteral("PAYMASTER_CARRIER_SLOT_NOT_RELEASABLE");
    const bool blocked_preview = decision == "slot_unavailable_preview" || decision == "target_zero";
    const bool blocked_execute = decision == "slot_unavailable_execute" || decision == "plan_changed";
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasterpoolinfo") {
            ++pool_reads;
            if (decision == "pool_read_error") throw std::runtime_error("Reserve read unavailable");
            if (decision == "invalid_pool") return UniValue{UniValue::VOBJ};
            return current_pool;
        }
        if (command == "stoppaymaster") {
            ++pauses;
            if (!params[0].find_value("persistent").isTrue() || !params[0].find_value("pause_setup").isTrue())
                throw std::runtime_error("Capital release did not pause safely");
            provider.pushKV("running", false);
            provider.pushKV("enabled", false);
            snapshot.pushKV("provider", provider);
            UniValue result{UniValue::VOBJ}; result.pushKV("running", false); return result;
        }
        if (command == "rebalancepaymasterpool") {
            const auto& options = params[0];
            const bool execute = options.find_value("execute").isTrue();
            execute ? ++executions : ++previews;
            if (!options.find_value("dgb_only").isTrue() ||
                options.find_value("expected_liquidity_updated_at").getInt<int64_t>() != 1 ||
                options.find_value("maximum_fee_satoshis").getInt<int64_t>() <= 0 ||
                (execute && options.find_value("plan_id").get_str() != std::string(64, 'e')))
                throw std::runtime_error("DGB release lost its exact scope or plan");
            UniValue result{UniValue::VOBJ};
            result.pushKV("executed", execute);
            result.pushKV("plan_id", std::string(64, 'e'));
            result.pushKV("maximum_network_fee_satoshis", options.find_value("maximum_fee_satoshis"));
            result.pushKV("maximum_total_fee_satoshis", decision == "no_excess" ? UniValue{0} : options.find_value("maximum_fee_satoshis"));
            result.pushKV("retired_admission_dgb_slots", decision == "no_excess" ? 0 : 1);
            result.pushKV("retired_operational_dgb_slots", 0);
            result.pushKV("retired_admission_carrier_slots", decision == "carrier_preview" ? 1 : 0);
            result.pushKV("retired_operational_carrier_slots", 0);
            result.pushKV("retired_dgb_satoshis", decision == "no_excess" ? 0 : decision == "negative_preview" ? -1 :
                execute && decision == "changed_receipt" ? 10000001 : 10000000);
            result.pushKV("retired_carrier_cents", 0);
            if (execute) {
                if (decision != "missing_txid") result.pushKV("dgb_txid", std::string(64, 'd'));
                result.pushKV("network_fee_satoshis", decision == "excess_fee" ? options.find_value("maximum_fee_satoshis").getInt<int64_t>() + 1 : 1000);
                if (decision == "wrong_plan") result.pushKV("plan_id", std::string(64, 'c'));
            }
            if (execute && decision == "lost_reply") throw std::runtime_error("Connection lost after acceptance");
            return result;
        }
        if (command != "withdrawpaymastercarrier") throw std::runtime_error("Unexpected capital RPC");
        const bool execute = params[0].find_value("execute").isTrue();
        execute ? ++executions : ++previews;
        if (mode == "release_slot" && !execute &&
            params[0].find_value("txid").get_str() != current_reserve.find_value("txid").get_str())
            throw std::runtime_error("The review used a cached or different reserve");
        if ((!execute && blocked_preview) || (execute && blocked_execute))
            throw ProviderApplicationError(release_error.toStdString().c_str());
        if (decision == "known_code_text_only")
            throw std::runtime_error("PAYMASTER_CARRIER_SLOT_NOT_RELEASABLE");
        if (decision == "known_code_unstructured_rpc")
            throw JSONRPCError(RPC_WALLET_ERROR, "PAYMASTER_CARRIER_SLOT_NOT_RELEASABLE");
        if (decision == QLatin1String("minimum_error"))
            throw std::runtime_error("PAYMASTER_CARRIER_WITHDRAWAL_PREVIEW_FAILED: Amount below minimum DigiDollar output. Minimum: 100 cents");
        if (decision == QLatin1String("unknown_error"))
            throw std::runtime_error("PAYMASTER_TEST_WITHDRAWAL_FAILURE");
        if (execute && params[0].find_value("plan_id").get_str() != std::string(64, 'e'))
            throw std::runtime_error("Plan was not bound");
        UniValue result{UniValue::VOBJ};
        result.pushKV("executed", execute);
        result.pushKV("mode", mode.toStdString());
        result.pushKV("plan_id", std::string(64, 'e'));
        result.pushKV("source_carriers", 1);
        result.pushKV("expires_at", QDateTime::currentSecsSinceEpoch() + 600);
        result.pushKV("withdrawable_excess_cents", 100);
        result.pushKV("retained_carrier_cents", 100);
        result.pushKV("estimated_network_fee_satoshis", 1000);
        result.pushKV("operational_carrier_target", 0);
        if (execute && mode == QLatin1String("all_excess")) {
            result.pushKV("txid", std::string(64, 'f'));
            UniValue work;
            work.read(R"([{"kind":"withdrawal","state":"pending_confirmation","confirmations":0,"required_confirmations":1}])");
            provider.pushKV("active_operations", work);
            snapshot.pushKV("provider", provider);
        }
        if (execute && decision == QLatin1String("lost_reply")) throw std::runtime_error("Connection lost after acceptance");
        return result;
    });
    panel->refreshStatus();
    // A non-empty old selector must never bypass the current pool read.
    panel->setLiquidityPoolForTesting(PaymasterLiquidityPoolStatus());
    auto* action = panel->findChild<QPushButton*>(mode == QLatin1String("all_excess") ? "paymasterWithdrawTask" : mode == QLatin1String("rebalancepaymasterpool") ? "paymasterFinanceReviewDgb" : "paymasterReleaseTask");
    QVERIFY(action);
    auto* hint = panel->findChild<QLabel*>("paymasterEarningsWithdrawalHint");
    auto* expert_preview = panel->findChild<QPushButton*>("paymasterPreviewCarrierExcess");
    QVERIFY(hint && expert_preview);
    if (below_minimum) {
        QVERIFY(!action->isEnabled());
        QVERIFY(!expert_preview->isEnabled());
        QVERIFY(!hint->isHidden());
        QVERIFY(hint->text().contains(QString::number(earnings / 100.0, 'f', 2) + " DD"));
        QVERIFY(hint->text().contains("Minimum payout: 1.00 DD"));
        action->click();
        QCOMPARE(previews, 0);
        QCOMPARE(executions, 0);
        panel->setPrivacy(true);
        QVERIFY(hint->isHidden());
        QVERIFY(hint->text().isEmpty());
        QVERIFY(action->toolTip().isEmpty());
        panel->setPrivacy(false);
        panel->setWalletModel(nullptr);
        QVERIFY(hint->isHidden());
        QVERIFY(!hint->text().contains("0.06 DD"));
        return;
    }
    QVERIFY(action->isEnabled());
    if (mode == "rebalancepaymasterpool" && (decision == "no_excess" || decision == "negative_preview" ||
        decision == "carrier_preview" || decision == "missing_revision")) {
        action->click();
        auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
        QVERIFY(status);
        if (decision == "no_excess") QVERIFY(status->text().contains("No excess DGB is available"));
        else QVERIFY(!panel->findChild<QPushButton*>("paymasterTaskErrorToggle")->isHidden());
        QCOMPARE(previews, decision == "missing_revision" ? 0 : 1);
        QCOMPARE(executions, 0);
        QCOMPARE(pauses, 0);
        return;
    }
    if (decision == QLatin1String("minimum_error") || decision == QLatin1String("unknown_error") ||
        decision == "known_code_text_only" || decision == "known_code_unstructured_rpc") {
        action->click();
        auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
        QVERIFY(status);
        if (decision == QLatin1String("minimum_error")) {
            QVERIFY(status->text().contains("at least 1.00 DD"));
            QVERIFY(status->text().contains("No withdrawal was submitted"));
        } else {
            QVERIFY(!status->text().contains("PAYMASTER_TEST_WITHDRAWAL_FAILURE"));
            auto* details = panel->findChild<QLabel*>("paymasterTaskErrorDetails");
            QVERIFY(details && details->isHidden());
            QVERIFY(details->text().contains(decision == "unknown_error" ? "PAYMASTER_TEST_WITHDRAWAL_FAILURE" : "PAYMASTER_CARRIER_SLOT_NOT_RELEASABLE"));
            auto* retry = panel->findChild<QPushButton*>("paymasterContinueTask");
            QVERIFY(retry && retry->isEnabled());
            QCOMPARE(retry->text(), QStringLiteral("Check current status"));
            const int reads_before = pool_reads;
            retry->click();
            QCOMPARE(pool_reads, reads_before);
        }
        QCOMPARE(previews, 1);
        QCOMPARE(executions, 0);
        QCOMPARE(pauses, 0);
        return;
    }
    QTimer response;
    response.setInterval(0);
    connect(&response, &QTimer::timeout, [&] {
        if (auto* choose = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            ++selections;
            if (decision == "selection_reordered") {
                auto* reserves = panel->findChild<QComboBox*>("paymasterReleaseCarrierSelection");
                if (reserves) {
                    reserves->clear();
                    reserves->addItem("A different reserve", QString(QString(64, 'c') + ":7"));
                }
            }
            if (decision == QLatin1String("wallet_selection")) {
                response.stop();
                panel->setWalletModel(nullptr);
            }
            choose->accept();
            return;
        }
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            response.stop();
            ++approvals;
            dialog->button(decision == QLatin1String("cancel") ? QMessageBox::Cancel : QMessageBox::Yes)->click();
        }
    });
    response.start();
    action->click();
    if (mode == "rebalancepaymasterpool" && (decision == "changed_receipt" || decision == "missing_txid" ||
        decision == "excess_fee" || decision == "wrong_plan")) {
        QTRY_COMPARE(approvals, 1);
        QTRY_COMPARE(executions, 1);
        response.stop();
        QCOMPARE(previews, 1);
        QVERIFY(panel->findChild<QLabel*>("paymasterTaskStatus")->text().contains("did not confirm this exact task"));
        return;
    }
    if (decision == "empty_pool" || decision == "invalid_pool" || decision == "pool_read_error" || blocked_preview || blocked_execute) {
        auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
        auto* details = panel->findChild<QLabel*>("paymasterTaskErrorDetails");
        auto* more = panel->findChild<QPushButton*>("paymasterTaskErrorToggle");
        auto* retry = panel->findChild<QPushButton*>("paymasterContinueTask");
        QVERIFY(status && details && more && retry);
        QTRY_VERIFY(!more->isHidden());
        response.stop();
        QVERIFY(!status->text().contains("PAYMASTER_"));
        QVERIFY(details->isHidden());
        if (blocked_preview || blocked_execute || decision == "empty_pool") {
            QVERIFY(details->text().contains(release_error));
            QCOMPARE(retry->text(), QStringLiteral("Refresh reserves"));
        }
        QCOMPARE(previews, blocked_preview || blocked_execute ? 1 : 0);
        QCOMPARE(executions, blocked_execute ? 1 : 0);
        QCOMPARE(pauses, blocked_execute ? 1 : 0);
        QCOMPARE(approvals, blocked_execute ? 1 : 0);
        QVERIFY(pool_reads >= 1);
        if (decision == "empty_pool") {
            const int reads_before = pool_reads;
            retry->click();
            QTRY_VERIFY(pool_reads > reads_before);
            QCOMPARE(previews, 0);
            QCOMPARE(executions, 0);
            QCOMPARE(pauses, 0);
            QCOMPARE(approvals, 0);
            QCOMPARE(retry->text(), QStringLiteral("Refresh reserves"));
        }
        if (decision == "slot_unavailable_preview") {
            const QString capture = qEnvironmentVariable("DIGIBYTE_PAYMASTER_RELEASE_SCREENSHOT");
            if (!capture.isEmpty()) {
                panel->setObjectName("paymasterWidget");
                QFile css(":/css/dark");
                QVERIFY(css.open(QIODevice::ReadOnly));
                panel->setStyleSheet(QString::fromUtf8(css.readAll()));
                panel->resize(1000, 700);
                panel->show();
                QVERIFY(QTest::qWaitForWindowExposed(panel.get()));
                QVERIFY(panel->grab().save(capture));
            }
            more->click();
            QVERIFY(!details->isHidden());
            const int reads_before = pool_reads;
            retry->click();
            QTRY_VERIFY(pool_reads > reads_before);
            QCOMPARE(previews, 1);
            QCOMPARE(executions, 0);
            QCOMPARE(pauses, 0);
            panel->setPrivacy(true);
            QVERIFY(details->text().isEmpty());
        } else {
            panel->setWalletModel(nullptr);
            QVERIFY(details->text().isEmpty());
        }
        return;
    }
    if (decision == QLatin1String("wallet_selection")) {
        QTRY_COMPARE(selections, 1);
        QCOMPARE(previews, 0);
        QCOMPARE(executions, 0);
        QCOMPARE(pauses, 0);
        return;
    }
    QTRY_COMPARE(approvals, 1);
    QCOMPARE(previews, 1);
    QCOMPARE(executions, decision == QLatin1String("cancel") ? 0 : 1);
    QCOMPARE(pauses, mode == QLatin1String("release_slot") && decision != QLatin1String("cancel") ? 1 : 0);
    if (decision != QLatin1String("cancel") && mode == QLatin1String("all_excess")) {
        auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
        QVERIFY(status->text().contains("0/1"));
        QVERIFY(!action->isEnabled());
        panel->refreshStatus();
        QCOMPARE(executions, 1);
        provider.pushKV("active_operations", UniValue{UniValue::VARR});
        snapshot.pushKV("provider", provider);
        panel->refreshStatus();
        QVERIFY(status->text().contains("Task complete"));
    }
}

void PaymasterWidgetTests::paymasterFundsOperatorPresentation_data()
{
    paymasterFinanceOperatorPresentation_data();
}

void PaymasterWidgetTests::paymasterFundsOperatorPresentation()
{
    QFETCH(QString, theme);
    QFETCH(int, width);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    if (width == 760) {
        QFont font = panel->font(); font.setPointSize(17); panel->setFont(font);
    }
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto pool = provider.find_value("pool");
    pool.pushKV("complete_operational_slots", 3);
    provider.pushKV("pool", pool);
    provider.pushKV("liquidity", PaymasterLiquidityStatus("ready", true, true, 0));
    snapshot.pushKV("provider", provider);
    QStringList commands;
    bool finance_failure{false};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        commands << QString::fromStdString(command);
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasterfinancestatus") return finance_failure ? UniValue{} : PaymasterOverviewFinance();
        throw std::runtime_error("Unexpected funds-page RPC");
    });
    auto* page = panel->findChild<QScrollArea*>("paymasterLiquidityPage");
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    QVERIFY(page && pages);
    SelectPaymasterPage(pages, page);
    panel->refreshStatus();
    QCOMPARE(commands, QStringList({"getpaymasteroperatorinfo", "getpaymasterfinancestatus"}));
    panel->resize(width, 940);
    panel->show();
    QVERIFY(QTest::qWaitForWindowExposed(panel.get()));
    panel->findChild<QTimer*>("paymasterSetupStatusTimer")->stop();
    const auto value = [&](const char* name) { return panel->findChild<QLabel*>(QStringLiteral("paymasterFunds_") + name); };
    QVERIFY(value("capacity") && value("target") && value("earnings"));
    QCOMPARE(value("capacity")->text(), QStringLiteral("3"));
    QVERIFY(value("target")->text().contains("1 payment"));
    QCOMPARE(value("dgb_available")->text(), QStringLiteral("5 DGB"));
    QCOMPARE(value("carrier_base")->text(), QStringLiteral("4.00 DD"));
    QCOMPARE(value("earnings")->text(), QStringLiteral("0.06 DD"));
    auto* withdraw = panel->findChild<QPushButton*>("paymasterWithdrawTask");
    QVERIFY(withdraw && !withdraw->isEnabled());
    auto* hint = panel->findChild<QLabel*>("paymasterEarningsWithdrawalHint");
    QVERIFY(hint && hint->isVisibleTo(page) && hint->text().contains("1.00 DD"));
    auto* advanced = panel->findChild<QPushButton*>("paymasterAdvancedLiquidityToggle");
    auto* counts = panel->findChild<QPushButton*>("paymasterCapacityDetailsToggle");
    auto* release = panel->findChild<QPushButton*>("paymasterReleaseTask");
    QVERIFY(advanced && counts && release && !release->isVisibleTo(page));
    const int reads = commands.size();
    counts->click();
    advanced->click();
    QVERIFY(release->isVisibleTo(page));
    QCOMPARE(commands.size(), reads); // Expanding details never queries or mutates Core.
    QCOMPARE(value("operational_dgb_target")->text(), QStringLiteral("1"));
    // Editing future capacity must not change the current saved-target table.
    panel->findChild<QSpinBox*>("paymasterOperationalDgbSlots")->setValue(2);
    QCOMPARE(value("operational_dgb_target")->text(), QStringLiteral("1"));
    QVERIFY(value("target")->text().contains("1 payment"));
    QCoreApplication::processEvents();
    QCOMPARE(page->horizontalScrollBar()->maximum(), 0);
    for (auto* label : page->findChildren<QLabel*>()) {
        if (label->isVisible() && label->wordWrap())
            QVERIFY2(label->height() >= label->heightForWidth(label->width()), qPrintable(label->objectName() + ": " + label->text()));
    }
    const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_FUNDS_LAYOUT_SCREENSHOT");
    if (!screenshot.isEmpty()) QVERIFY(page->widget()->grab().save(screenshot + "-" + QTest::currentDataTag() + ".png"));
    finance_failure = true;
    panel->refreshStatus();
    QCOMPARE(value("dgb_available")->text(), QStringLiteral("—"));
    QCOMPARE(value("carrier_base")->text(), QStringLiteral("—"));
    panel->setPrivacy(true);
    for (auto* label : page->findChildren<QLabel*>())
        if (label->objectName().startsWith("paymasterFunds_")) QCOMPARE(label->text(), QStringLiteral("—"));
    panel->setPrivacy(false);
    panel->setWalletModel(nullptr);
    QCOMPARE(value("capacity")->text(), QStringLiteral("—"));
}

void PaymasterWidgetTests::paymasterFinanceOperatorPresentation_data()
{
    QTest::addColumn<QString>("theme");
    QTest::addColumn<int>("width");
    for (const char* theme : {"dark", "light"})
        for (int width : {760, 1360})
            QTest::newRow((std::string(theme) + "-" + std::to_string(width)).c_str()) << QString::fromLatin1(theme) << width;
}

void PaymasterWidgetTests::paymasterFinanceOperatorPresentation()
{
    QFETCH(QString, theme);
    QFETCH(int, width);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    if (width == 760) {
        QFont font = panel->font(); font.setPointSize(17); panel->setFont(font);
    }
    UniValue finance = FinanceTestSnapshot();
    // Reproduce the operator's example: most costs belong to reserves, not
    // customer payments. Every displayed total must reconcile in native units.
    UniValue totals;
    QVERIFY(totals.read(R"({"service_fee_income_cents":42,"dgb_operating_cost_satoshis":743065000,"successful_transfers":14})"));
    for (const auto& key : totals.getKeys()) finance.pushKV(key, totals.find_value(key));
    finance.pushKV("average_service_fee_cents", 3);
    finance.pushKV("user_paid_transfers", 14);
    finance.pushKV("public_sponsored_transfers", 0);
    finance.pushKV("restricted_sponsored_transfers", 0);
    finance.pushKV("estimated_result_usd", -3.295325);
    finance.pushKV("valuation_time", 1791468248);
    UniValue models;
    QVERIFY(models.read(R"({"user_paid":{"successful_transfers":14,"service_fee_income_cents":42,"dgb_operating_cost_satoshis":140000000},"public_sponsored":{"successful_transfers":0,"service_fee_income_cents":0,"dgb_operating_cost_satoshis":0},"restricted_sponsored":{"successful_transfers":0,"service_fee_income_cents":0,"dgb_operating_cost_satoshis":0}})"));
    finance.pushKV("model_breakdown", models);
    auto summaries = finance.find_value("period_summaries");
    UniValue today_totals, week_totals;
    QVERIFY(today_totals.read(R"({"service_fee_income_cents":0,"dgb_operating_cost_satoshis":38600000,"successful_transfers":0})"));
    QVERIFY(week_totals.read(R"({"service_fee_income_cents":36,"dgb_operating_cost_satoshis":460305000,"successful_transfers":12})"));
    summaries.pushKV("today", today_totals);
    summaries.pushKV("7d", week_totals);
    summaries.pushKV("30d", totals);
    summaries.pushKV("all", totals);
    finance.pushKV("period_summaries", summaries);
    int finance_calls{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterfinancestatus") {
            ++finance_calls;
            auto result = finance;
            result.pushKV("period", params[0].find_value("period"));
            return result;
        }
        return GuidedOperatorSnapshot();
    });
    panel->refreshStatus();
    auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* page = panel->findChild<QScrollArea*>("paymasterFinancesPage");
    auto* period = panel->findChild<QComboBox*>("paymasterFinancePeriod");
    QVERIFY(tabs && page && period);
    tabs->setCurrentWidget(page);
    panel->resize(width, 940);
    panel->show();
    QVERIFY(QTest::qWaitForWindowExposed(panel.get()));
    const auto value = [&](const char* key) { return panel->findChild<QLabel*>(QStringLiteral("paymasterFinance_") + QLatin1String(key)); };
    for (const char* key : {"income", "costs", "transfers", "average", "maintenance_costs", "user_paid_costs", "total_costs", "carrier_base", "carrier_withdrawable"}) QVERIFY(value(key));
    QCOMPARE(value("income")->text(), QStringLiteral("0.42 DD"));
    QCOMPARE(value("costs")->text(), QStringLiteral("7.43065 DGB"));
    QCOMPARE(value("transfers")->text(), QStringLiteral("14"));
    QVERIFY(value("average")->text().contains("0.03 DD"));
    QCOMPARE(value("user_paid_costs")->text(), QStringLiteral("1.4"));
    QCOMPARE(value("maintenance_costs")->text(), QStringLiteral("6.03065"));
    QCOMPARE(value("total_costs")->text(), QStringLiteral("7.43065"));
    QCOMPARE(value("carrier_base")->text(), QStringLiteral("4.00 DD"));
    QCOMPARE(value("carrier_withdrawable")->text(), QStringLiteral("0.20 DD"));
    auto* estimate = panel->findChild<QLabel*>("paymasterFinanceResultEstimate");
    QVERIFY(estimate);
    QCOMPARE(estimate->text(), QStringLiteral("≈ -3.30 USD"));
    auto* comparison = panel->findChild<QPushButton*>("paymasterFinanceCompareToggle");
    auto* valuation = panel->findChild<QPushButton*>("paymasterFinanceValuationToggle");
    QVERIFY(comparison && valuation);
    const int calls_before_disclosure = finance_calls;
    comparison->setFocus();
    QTest::keyClick(comparison, Qt::Key_Space);
    QVERIFY(comparison->isChecked());
    valuation->click();
    QVERIFY(valuation->isChecked());
    QCoreApplication::processEvents();
    QCOMPARE(finance_calls, calls_before_disclosure); // Disclosure never polls Core.
    QCOMPARE(page->horizontalScrollBar()->maximum(), 0);
    for (auto* label : page->findChildren<QLabel*>()) {
        if (!label->isVisible()) continue;
        if (label->wordWrap()) QVERIFY2(label->height() >= label->heightForWidth(label->width()), qPrintable(label->objectName() + ": " + label->text()));
    }
    const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_FINANCE_LAYOUT_SCREENSHOT");
    if (!screenshot.isEmpty()) QVERIFY(page->widget()->grab().save(screenshot + "-" + QTest::currentDataTag() + ".png"));

    // New-period replies must not show the old figures under the new heading.
    DigiDollarPaymasterWidget::RpcCallback pending;
    panel->setAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, DigiDollarPaymasterWidget::RpcCallback callback) {
        if (command == "getpaymasterfinancestatus") pending = std::move(callback);
        else callback(GuidedOperatorSnapshot(), {});
    });
    period->setCurrentIndex(period->findData("today"));
    QVERIFY(pending);
    QCOMPARE(value("income")->text(), QStringLiteral("—"));
    QCOMPARE(value("maintenance_costs")->text(), QStringLiteral("—"));
    QCOMPARE(estimate->text(), QStringLiteral("No estimate loaded"));
    auto today = finance;
    today.pushKV("period", "today");
    today.pushKV("service_fee_income_cents", 0);
    today.pushKV("dgb_operating_cost_satoshis", 38600000);
    today.pushKV("successful_transfers", 0);
    for (const auto& key : models.getKeys()) {
        UniValue empty;
        QVERIFY(empty.read(R"({"successful_transfers":0,"service_fee_income_cents":0,"dgb_operating_cost_satoshis":0})"));
        models.pushKV(key, empty);
    }
    today.pushKV("model_breakdown", models);
    for (const auto* key : {"oracle_price_micro_usd", "valuation_time", "estimated_result_usd"}) today.pushKV(key, UniValue{});
    auto finish = std::move(pending);
    finish(today, {});
    QTRY_COMPARE(value("income")->text(), QStringLiteral("0.00 DD"));
    QCOMPARE(value("maintenance_costs")->text(), QStringLiteral("0.386"));
    QVERIFY(value("average")->text().contains("No confirmed payments"));
    QCOMPARE(estimate->text(), QStringLiteral("Estimate unavailable"));
    QCOMPARE(value("carrier_base")->text(), QStringLiteral("4.00 DD")); // Current capital is independent of period.
    QCOMPARE(value("carrier_withdrawable")->text(), QStringLiteral("0.20 DD"));
    panel->setPrivacy(true);
    for (auto* label : page->findChildren<QLabel*>()) {
        if (!label->objectName().startsWith("paymasterFinance_")) continue;
        QVERIFY2(!label->text().contains(QRegularExpression("[0-9]")), qPrintable(label->objectName()));
        QVERIFY(label->toolTip().isEmpty());
        QVERIFY(label->accessibleName().isEmpty());
    }
    panel->setWalletModel(nullptr);
    QCOMPARE(value("income")->text(), QStringLiteral("—"));
    QCOMPARE(value("carrier_base")->text(), QStringLiteral("—"));
}

void PaymasterWidgetTests::paymasterGuidedTaskLayout_data()
{
    QTest::addColumn<QString>("theme");
    QTest::addColumn<int>("font_size");
    for (const char* theme : {"dark", "light"})
        for (int size : {11, 17})
            QTest::newRow((std::string(theme) + "-" + std::to_string(size)).c_str()) << QString::fromLatin1(theme) << size;
}

void PaymasterWidgetTests::paymasterGuidedTaskLayout()
{
    QFETCH(QString, theme);
    QFETCH(int, font_size);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    QFont font = panel->font(); font.setPointSize(font_size); panel->setFont(font);
    UniValue snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    UniValue work;
    QVERIFY(work.read(R"([{"kind":"withdrawal","state":"pending_confirmation","confirmations":0,"required_confirmations":1}])"));
    provider.pushKV("active_operations", work);
    snapshot.pushKV("provider", provider);
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        return command == "getpaymasterfinancestatus" ? PaymasterOverviewFinance() : snapshot;
    });
    panel->refreshStatus();
    panel->resize(760, 620);
    panel->show();
    QVERIFY(QTest::qWaitForWindowExposed(panel.get()));
    auto* scroll = panel->findChild<QScrollArea*>("paymasterOverviewPage");
    auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
    auto* action = panel->findChild<QPushButton*>("paymasterOperatorNextAction");
    QVERIFY(scroll && status && action);
    QCoreApplication::processEvents();
    QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);
    QVERIFY(status->text().contains("Withdraw earnings"));
    QVERIFY(status->text().contains("0/1"));
    QVERIFY(status->height() >= status->heightForWidth(status->width()));
    // Task progress stays outside the scrolling page and visible across destinations.
    QVERIFY(panel->rect().contains(QRect(status->mapTo(panel.get(), QPoint{}), status->size())));
    action->setFocus();
    QTest::keyClick(action, Qt::Key_Tab);
    QVERIFY(QApplication::focusWidget() && QApplication::focusWidget() != action);
    const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_TASK_SCREENSHOT");
    if (!screenshot.isEmpty()) QVERIFY(panel->grab().save(screenshot + "-" + QTest::currentDataTag() + ".png"));
    auto* budget_details = panel->findChild<QWidget*>("paymasterOverviewBudgetDetails");
    auto* spent = panel->findChild<QLabel*>("paymasterBudget_user_paid_day_spent");
    auto* limit = panel->findChild<QLabel*>("paymasterBudget_user_paid_day_limit");
    auto* reserved = panel->findChild<QLabel*>("paymasterBudget_user_paid_reserved");
    QVERIFY(budget_details && spent && limit && reserved);
    QVERIFY(!budget_details->isHidden());
    QVERIFY(spent->text().endsWith(" DGB"));
    QVERIFY(limit->text().endsWith(" DGB"));
    QVERIFY(reserved->text().endsWith(" DGB"));
    QVERIFY(reserved->alignment().testFlag(Qt::AlignRight));
    scroll->ensureWidgetVisible(budget_details);
    QCoreApplication::processEvents();
    QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);
    for (auto* label : budget_details->findChildren<QLabel*>()) {
        if (!label->isVisible()) continue;
        if (label->wordWrap()) QVERIFY(label->height() >= label->heightForWidth(label->width()));
        else QVERIFY(label->width() >= label->sizeHint().width());
    }
    if (!screenshot.isEmpty()) QVERIFY(panel->grab().save(screenshot + "-budget-" + QTest::currentDataTag() + ".png"));
    auto* dashboard = panel->findChild<QWidget*>("paymasterOverviewDashboard");
    QVERIFY(dashboard);
    panel->resize(1200, 900);
    QCoreApplication::processEvents();
    if (!screenshot.isEmpty()) QVERIFY(dashboard->grab().save(screenshot + "-cards-" + QTest::currentDataTag() + ".png"));
    panel->setWalletModel(nullptr);
    auto broken = GuidedOperatorSnapshot();
    auto stopped = broken.find_value("provider");
    stopped.pushKV("enabled", false); stopped.pushKV("ready", false); stopped.pushKV("pool_ready", false);
    stopped.pushKV("active_operations", UniValue{UniValue::VARR});
    auto liquidity = stopped.find_value("liquidity");
    auto policy = liquidity.find_value("policy"); policy.pushKV("target_operational_carriers", 0);
    liquidity.pushKV("policy", policy); liquidity.pushKV("targets_satisfy_provider_policy", false);
    stopped.pushKV("liquidity", liquidity); broken.pushKV("provider", stopped);
    UniValue diagnostics;
    QVERIFY(diagnostics.read(R"([{"code":"PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE","state":"action_required","severity":"warning","area":"liquidity","action":"review_liquidity"}])"));
    broken.pushKV("diagnostics", diagnostics);
    panel->setRpcExecutorForTesting([&](const std::string&, const UniValue&) { return broken; });
    // This layout fixture supplies its wallet through the test RPC transport.
    // A real nullptr wallet intentionally disables the entire production panel.
    panel->setEnabled(true);
    panel->refreshStatus();
    scroll->verticalScrollBar()->setValue(0);
    QCoreApplication::processEvents();
    QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);
    QVERIFY(action->isVisible() && action->isEnabled());
    QVERIFY(action->text().contains("Restore reserves and start"));
    QVERIFY(panel->findChild<QPushButton*>("paymasterOverviewLiquidityAction")->isHidden());
    QVERIFY(panel->findChild<QPushButton*>("paymasterRestoreTask")->isHidden());
    if (!screenshot.isEmpty()) QVERIFY(panel->grab().save(screenshot + "-repair-" + QTest::currentDataTag() + ".png"));
    auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    QVERIFY(tabs && settings->isEnabled());
    tabs->setCurrentWidget(settings);
    SelectPaymasterPage(tabs, panel->findChild<QWidget*>("paymasterLiquidityPage"));
    QVERIFY(tabs->currentWidget()->isVisible());
    panel->setPrivacy(true);
    QVERIFY(budget_details->isHidden());
    QVERIFY(spent->text().isEmpty());
    QVERIFY(limit->text().isEmpty());
    QVERIFY(reserved->text().isEmpty());
}


void PaymasterWidgetTests::paymasterNodeConnectionEditor_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* value : {"unchanged", "override", "all_locked_dark", "all_locked_light", "all_locked_onion_dark", "mixed_sources", "pending_restart", "incomplete", "save", "edit_after_preview", "core_conflict", "wallet_change", "privacy", "close_pending"})
        QTest::newRow(value) << QString::fromLatin1(value);
}

void PaymasterWidgetTests::paymasterNodeConnectionEditor()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    if (scenario.startsWith("all_locked_")) {
        QFile css(QStringLiteral(":/css/") + scenario.section('_', -1));
        QVERIFY(css.open(QIODevice::ReadOnly));
        panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    }
    auto snapshot = GuidedOperatorSnapshot();
    UniValue settings;
    QVERIFY(settings.read(R"({"paymasterbind":["127.0.0.1:18450"],"paymasterendpoint":"127.0.0.1:18450",
        "digidollar":1,"paymaster":1,"txindex":1,"v2transport":1,"prune":0,"maxconnections":125,
        "paymastermaxoutbound":1,"paymastermaxinbound":16})"));
    if (scenario.contains("onion")) settings.pushKV("paymasterendpoint", "pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion:12025");
    snapshot.pushKV("node_settings", settings);
    if (scenario == "override" || scenario.startsWith("all_locked_")) {
        UniValue overrides{UniValue::VOBJ}; overrides.pushKV("paymasterbind", "command_line");
        overrides.pushKV("paymasterendpoint", "command_line");
        if (scenario.startsWith("all_locked_"))
            for (const auto& key : settings.getKeys()) overrides.pushKV(key, "command_line");
        snapshot.pushKV("node_setting_overrides", overrides);
    }
    UniValue node{UniValue::VOBJ}, fields{UniValue::VOBJ};
    for (const auto& key : settings.getKeys()) {
        const bool locked = snapshot.find_value("node_setting_overrides").find_value(key).isStr();
        UniValue field{UniValue::VOBJ};
        field.pushKV("value", settings.find_value(key));
        field.pushKV("configured_value", settings.find_value(key));
        field.pushKV("source", locked ? "command_line" : "default");
        field.pushKV("editable", !locked);
        field.pushKV("reason", locked ? "command_line" : "");
        field.pushKV("restart_required", false);
        fields.pushKV(key, field);
    }
    if (scenario == "mixed_sources") {
        for (const auto& item : {std::make_pair("digidollar", "command_line"), std::make_pair("paymaster", "settings_json"), std::make_pair("txindex", "forced")}) {
            auto field = fields.find_value(item.first);
            field.pushKV("editable", false);
            field.pushKV("source", item.second);
            field.pushKV("reason", item.second);
            fields.pushKV(item.first, field);
        }
        auto field = fields.find_value("v2transport");
        field.pushKV("editable", false);
        field.pushKV("source", "loaded_configuration");
        field.pushKV("reason", "included file: included.conf");
        fields.pushKV("v2transport", field);
    } else if (scenario == "pending_restart") {
        auto field = fields.find_value("paymasterendpoint");
        field.pushKV("configured_value", "pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion:12025");
        field.pushKV("restart_required", true);
        field.pushKV("source", "loaded_configuration");
        fields.pushKV("paymasterendpoint", field);
        field = fields.find_value("digidollar");
        field.pushKV("value", 0);
        field.pushKV("restart_required", true);
        fields.pushKV("digidollar", field);
    } else if (scenario == "incomplete") {
        auto field = fields.find_value("paymaster");
        field.pushKV("source", UniValue{});
        fields.pushKV("paymaster", field);
    }
    node.pushKV("network", "regtest"); node.pushKV("target", "node.conf"); node.pushKV("fields", fields);
    int previews{0}, writes{0};
    panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasteroperatorinfo") return snapshot;
        if (command == "getpaymasternodeconfig") return node;
        if (command == "preparepaymasternodeconfig") {
            ++previews;
            if (params[0].getKeys().size() != 1 || params[0].find_value("maxconnections").getInt<int>() != 130)
                throw std::runtime_error("Unchanged settings were submitted");
            if (scenario == "core_conflict") throw std::runtime_error("PAYMASTER_CONFIG_OVERRIDE: maxconnections (command line)");
            if (scenario == "wallet_change") panel->setWalletModel(nullptr);
            if (scenario == "privacy") panel->setPrivacy(true);
            if (scenario == "close_pending") {
                if (auto* editor = panel->findChild<QWidget*>("paymasterNodeConfigEditor")) delete editor;
            }
            UniValue result{UniValue::VOBJ}; result.pushKV("plan_id", std::string(64, 'c')); result.pushKV("settings", params[0]); return result;
        }
        if (command == "applypaymasternodeconfig") {
            ++writes;
            if (params[0].find_value("plan_id").get_str() != std::string(64, 'c') ||
                params[0].find_value("settings").find_value("maxconnections").getInt<int>() != 130)
                throw std::runtime_error("Unreviewed configuration");
            UniValue result{UniValue::VOBJ}; result.pushKV("applied", true); result.pushKV("backup", "node.conf.bak"); return result;
        }
        return UniValue{UniValue::VOBJ};
    });
    panel->refreshStatus();
    int opened{0};
    QTimer interact;
    interact.setInterval(0);
    connect(&interact, &QTimer::timeout, [&] {
        auto* dialog = panel->findChild<QWidget*>("paymasterNodeConfigEditor");
        if (!dialog) return;
        interact.stop(); ++opened;
        auto* bind = dialog->findChild<QPlainTextEdit*>("paymasterNode_paymasterbind");
        auto* total = dialog->findChild<QSpinBox*>("paymasterNode_maxconnections");
        auto* preview = dialog->findChild<QPushButton*>("paymasterNodePreview");
        auto* save = dialog->findChild<QPushButton*>("paymasterNodeSave");
        auto* status = dialog->findChild<QLabel*>("paymasterNodeConfigStatus");
        QVERIFY(preview && save && status);
        for (const auto& group : {std::make_pair("paymasterNodeAddresses", "paymasterNode_paymasterendpoint"),
                                  std::make_pair("paymasterNodeFeatures", "paymasterNode_digidollar"),
                                  std::make_pair("paymasterNodeCapacity", "paymasterNode_maxconnections")}) {
            auto* section = dialog->findChild<QGroupBox*>(group.first);
            QVERIFY(section && section->isAncestorOf(dialog->findChild<QWidget*>(group.second)));
        }
        for (const auto* label : dialog->findChildren<QLabel*>()) {
            QVERIFY(!label->text().contains("command_line"));
            QVERIFY(!label->text().contains("loaded_configuration"));
        }
        if (scenario == "mixed_sources") {
            QVERIFY(dialog->findChild<QLabel*>("paymasterNodeSource_digidollar")->text().contains("Start command / BAT"));
            QVERIFY(dialog->findChild<QLabel*>("paymasterNodeSource_paymaster")->text().contains("settings.json"));
            QVERIFY(dialog->findChild<QLabel*>("paymasterNodeSource_txindex")->text().contains("Runtime override"));
            QVERIFY(dialog->findChild<QLabel*>("paymasterNodeSource_v2transport")->text().contains("Configuration file"));
            QVERIFY(total && total->isEnabled());
            QCOMPARE(previews, 0);
            return;
        }
        if (scenario == "pending_restart") {
            auto* pending = dialog->findChild<QLabel*>("paymasterNodePending_paymasterendpoint");
            QVERIFY(pending && pending->text().contains("Running now: 127.0.0.1:18450"));
            QVERIFY(pending->text().contains("restart required"));
            QVERIFY(dialog->findChild<QLineEdit*>("paymasterNode_paymasterendpoint")->text().contains(".onion:12025"));
            QVERIFY(dialog->findChild<QLabel*>("paymasterNodePending_digidollar")->text().contains("Running now: No"));
            QCOMPARE(previews, 0);
            return;
        }
        if (scenario == "incomplete") {
            QVERIFY(!preview->isEnabled());
            QVERIFY(!save->isEnabled());
            QVERIFY(status->text().contains("incomplete"));
            return;
        }
        if (scenario.startsWith("all_locked_")) {
            QVERIFY(!bind && !total);
            QVERIFY(preview->isHidden() && save->isHidden());
            QCOMPARE(dialog->findChild<QLabel*>("paymasterNode_digidollar")->text(), QStringLiteral("Yes"));
            QCOMPARE(dialog->findChild<QLabel*>("paymasterNode_maxconnections")->text(), QStringLiteral("125"));
            auto* scroll = panel->findChild<QScrollArea*>("paymasterConnectionPage");
            QVERIFY(scroll && scroll->isAncestorOf(dialog));
            const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_NODE_SCREENSHOT");
            panel->resize(1180, 900);
            panel->show();
            QCoreApplication::processEvents();
            for (const auto& size : {QSize(1180, 900), QSize(650, 780)}) {
                panel->resize(size);
                QCoreApplication::processEvents();
                QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);
                for (auto* label : dialog->findChildren<QLabel*>()) {
                    if (label->isVisible() && label->wordWrap())
                        QTRY_VERIFY2(label->height() >= label->heightForWidth(label->width()), qPrintable(label->text()));
                }
                for (auto* section : dialog->findChildren<QGroupBox*>()) {
                    auto* rows = qobject_cast<QFormLayout*>(section->layout());
                    QVERIFY(rows);
                    for (int row = 0; row < rows->rowCount(); ++row) {
                        auto* label = rows->itemAt(row, QFormLayout::LabelRole)->widget();
                        auto* field = rows->itemAt(row, QFormLayout::FieldRole)->widget();
                        QVERIFY(!label->geometry().intersects(field->geometry()));
                    }
                }
                if (!screenshot.isEmpty()) {
                    QVERIFY(dialog->grab().save(screenshot + "-" + scenario + "-" + QString::number(size.width()) + ".png"));
                    scroll->verticalScrollBar()->setValue(0);
                    QVERIFY(panel->grab().save(screenshot + "-page-" + scenario + "-" + QString::number(size.width()) + ".png"));
                }
            }
            QCOMPARE(previews, 0);
            return;
        }
        QVERIFY(total);
        if (scenario == "override") {
            QVERIFY(!bind);
            auto* fixed = dialog->findChild<QLabel*>("paymasterNode_paymasterbind");
            QVERIFY(fixed && fixed->isEnabled());
            QCOMPARE(fixed->text(), QStringLiteral("127.0.0.1:18450"));
        } else {
            QVERIFY(bind);
            QCOMPARE(bind->toPlainText(), QStringLiteral("127.0.0.1:18450"));
        }
        QVERIFY(!save->isEnabled());
        if (scenario == "override") {
            const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_NODE_SCREENSHOT");
            if (!screenshot.isEmpty()) QVERIFY(dialog->grab().save(screenshot + "-override.png"));
            QVERIFY(dialog->findChild<QLabel*>("paymasterNodeSourceHelp")->text().contains("BAT/shortcut"));
        }
        if (scenario != "unchanged" && scenario != "override") total->setValue(130);
        preview->click();
        if (scenario == "wallet_change" || scenario == "privacy" || scenario == "close_pending") return;
        if (scenario == "unchanged" || scenario == "override") {
            QCOMPARE(previews, 0);
            QVERIFY(status->text().contains("No settings changed"));
        } else if (scenario == "core_conflict") {
            QVERIFY(status->text().contains("start argument"));
            QVERIFY(!save->isEnabled());
            QCOMPARE(total->value(), 130);
        } else {
            QVERIFY(save->isEnabled());
            if (scenario == "edit_after_preview") {
                total->setValue(140);
                QVERIFY(!save->isEnabled());
            } else {
                save->click();
                QVERIFY(status->text().contains("Configuration saved"));
            }
        }

    });
    interact.start();
    QTimer::singleShot(5000, panel.get(), [&] {
        if (auto* dialog = panel->findChild<QDialog*>("paymasterNodeConnectionDialog")) dialog->reject();
    });
    auto* button = panel->findChild<QPushButton*>("paymasterReviewConnection");
    QVERIFY(button); button->click();
    QTRY_COMPARE(opened, 1);
    QCOMPARE(writes, scenario == "save" ? 1 : 0);
}

void PaymasterWidgetTests::paymasterProviderCommandLocksPages()
{
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    DigiDollarPaymasterWidget::RpcCallback pending;
    QStringList commands;
    panel->setAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, DigiDollarPaymasterWidget::RpcCallback callback) {
        QVERIFY(!pending);
        commands << QString::fromStdString(command);
        pending = std::move(callback);
    });
    auto* tabs = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    QVERIFY(tabs);
    const auto assert_locked = [&] {
        QVERIFY(tabs->isEnabled());
        QVERIFY(panel->findChild<QListWidget*>("paymasterNavigation")->isEnabled());
        const auto before = commands;
        for (auto* button : tabs->findChildren<QPushButton*>()) {
            QVERIFY2(!button->isEnabled(), qPrintable(button->objectName()));
            button->click();
        }
        QCOMPARE(commands, before);
    };
    const auto reply = [&](const UniValue& result, const QString& error = {}) {
        QVERIFY(pending);
        auto callback = std::move(pending);
        pending = {};
        callback(result, error);
    };
    panel->refreshStatus();
    assert_locked();
    reply(GuidedOperatorSnapshot());
    QCOMPARE(commands.back(), QStringLiteral("getpaymasterfinancestatus"));
    assert_locked(); // Still locked across the serialized follow-up read.
    reply(PaymasterOverviewFinance());
    QVERIFY(tabs->isEnabled());
    auto* connection = panel->findChild<QPushButton*>("paymasterReviewConnection");
    QVERIFY(connection && connection->isEnabled());

    panel->resize(1100, 800);
    panel->show();
    QCoreApplication::processEvents();

    struct VisibilityProbe : QObject {
        int changes{0};
        int paints{0};
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::Hide || event->type() == QEvent::Show ||
                event->type() == QEvent::HideToParent || event->type() == QEvent::ShowToParent) ++changes;
            if (event->type() == QEvent::Paint) ++paints;
            return false;
        }
    } probe;
    auto* budgets = panel->findChild<QWidget*>("paymasterOverviewBudgetDetails");
    auto* pause = panel->findChild<QPushButton*>("paymasterOperatorPause");
    QVERIFY(budgets);
    budgets->installEventFilter(&probe);
    panel->findChild<QLabel*>("paymasterOperatorHeadline")->installEventFilter(&probe);
    if (pause) pause->installEventFilter(&probe);
    panel->refreshStatus();
    assert_locked();
    QCOMPARE(probe.changes, 0); // A valid snapshot must not be hidden and rebuilt.
    QVERIFY(tabs->updatesEnabled());
    // The old paint freeze left a blank page when a slow read overlapped
    // navigation or a window expose. Exercise real paint events before reply.
    auto* navigation = panel->findChild<QListWidget*>("paymasterNavigation");
    navigation->setCurrentRow(2);
    QCoreApplication::processEvents();
    const int previous_paints = probe.paints;
    navigation->setCurrentRow(0);
    panel->resize(1050, 760);
    QCoreApplication::processEvents();
    QVERIFY(probe.paints > previous_paints);
    QVERIFY(tabs->currentWidget()->isVisible());
    QVERIFY(tabs->updatesEnabled());
    probe.changes = 0;
    assert_locked();
    reply(GuidedOperatorSnapshot());
    QCOMPARE(probe.changes, 0);
    assert_locked();
    reply(PaymasterOverviewFinance());
    QCOMPARE(probe.changes, 0);
    QVERIFY(tabs->isEnabled() && tabs->updatesEnabled());
    panel->refreshStatus();
    assert_locked();
    reply(UniValue{}, QStringLiteral("injected status failure"));
    QVERIFY(tabs->isEnabled()); // Errors must not leave the page locked.
    QVERIFY(tabs->updatesEnabled());

    panel->refreshStatus();
    assert_locked();
    auto late = std::move(pending);
    pending = {};
    panel->setWalletModel(nullptr);
    // The fake transport represents a newly selected wallet; nullptr itself
    // deliberately disables the whole widget in production.
    panel->setEnabled(true);
    panel->setAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, DigiDollarPaymasterWidget::RpcCallback callback) {
        QVERIFY(!pending);
        commands << QString::fromStdString(command);
        pending = std::move(callback);
    });
    panel->refreshStatus();
    assert_locked();
    late(GuidedOperatorSnapshot(), {});
    assert_locked(); // Previous wallet must not unlock the new wallet's call.
    reply(GuidedOperatorSnapshot());
    assert_locked();
    reply(PaymasterOverviewFinance());
    QVERIFY(tabs->isEnabled());

    auto* impl = static_cast<PaymasterWidgetImpl*>(panel.get());
    for (const bool error_handler : {false, true}) {
        const auto throwing_handler = [&] {
            impl->call("must_not_run_after_exception", {}, false);
            throw std::runtime_error("injected completion failure");
        };
        impl->call("completion_exception", {}, false, nullptr,
            [&](const UniValue&) { throwing_handler(); }, false,
            [&](const QString&) { throwing_handler(); });
        QVERIFY(impl->busy() && impl->rpcActive());
        reply(UniValue{}, error_handler ? QStringLiteral("injected backend error") : QString{});
        QVERIFY(!impl->busy() && !impl->rpcActive());
        QCOMPARE(impl->rpcHandlerDepth(), 0);
        QVERIFY(!impl->hasCompleteMutationSnapshots());
        QVERIFY(!pending);
        QVERIFY(!commands.contains(QStringLiteral("must_not_run_after_exception")));
        QVERIFY(connection->isEnabled());
        // A later explicit refresh still works and is issued exactly once.
        panel->refreshStatus();
        reply(GuidedOperatorSnapshot());
        reply(PaymasterOverviewFinance());
        QVERIFY(!impl->busy() && !impl->rpcActive());
    }

    impl->call("wallet_change_exception", {}, false, nullptr,
        [&](const UniValue&) {
            panel->setWalletModel(nullptr);
            throw std::runtime_error("injected wallet change");
        });
    reply(UniValue{});
    QCOMPARE(impl->rpcHandlerDepth(), 0);
    QVERIFY(!impl->busy() && !impl->rpcActive());

    QPointer<DigiDollarPaymasterWidget> guard{panel.get()};
    impl->call("destruction_exception", {}, false, nullptr,
        [&](const UniValue&) {
            panel.reset();
            throw std::runtime_error("injected destruction");
        });
    reply(UniValue{});
    QVERIFY(!guard);
}

void PaymasterWidgetTests::paymasterPreparationFeeRecovery()
{
    for (const QString outcome : {QStringLiteral("preview"), QStringLiteral("preview_error"), QStringLiteral("decline"), QStringLiteral("signed_race"), QStringLiteral("wallet_change")}) {
        std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
        auto snapshot = GuidedOperatorSnapshot();
        UniValue step;
        QVERIFY(step.read(R"({"plan_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","asset":"dd_carrier","state":"pending_creation","error":"PAYMASTER_POOL_FEE_LIMIT","maximum_fee_satoshis":20000000})"));
        UniValue steps{UniValue::VARR}; steps.push_back(step);
        auto provider = snapshot.find_value("provider");
        provider.pushKV("preparation", steps);
        provider.pushKV("ready", false);
        provider.pushKV("last_service_error", "PAYMASTER_POOL_PREPARATION_PENDING");
        snapshot.pushKV("provider", provider);
        snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
        int cancels{0}, previews{0}, executions{0}, approvals{0};
        panel->setRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
            if (command == "getpaymasteroperatorinfo") return snapshot;
            if (command == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
            if (command != "preparepaymasterpool") throw std::runtime_error("Unexpected recovery mutation");
            if (params[0].find_value("cancel").isTrue()) {
                ++cancels;
                if (params[0].find_value("plan_id").get_str() != std::string(64, 'a')) throw std::runtime_error("Wrong cancelled plan");
                auto returned = step;
                returned.pushKV("state", outcome == "signed_race" ? "pending_confirmation" : "cancelled");
                if (outcome == "signed_race") returned.pushKV("txid", std::string(64, 'b'));
                UniValue records{UniValue::VARR}; records.push_back(returned);
                UniValue result{UniValue::VOBJ}; result.pushKV("plan_id", std::string(64, 'a'));
                result.pushKV("cancelled", outcome != "signed_race"); result.pushKV("preparation", records);
                return result;
            }
            if (params[0].find_value("execute").isTrue()) ++executions;
            ++previews;
            if (params[0].find_value("maximum_fee_satoshis").getInt<int64_t>() != 30000000) throw std::runtime_error("Wrong replacement fee");
            if (outcome == "preview_error") throw std::runtime_error("injected preview unavailable");
            UniValue result;
            result.read(R"({"accepted":false,"cancelled":false,"executed":false,"preparation":[],
                "maximum_fee_satoshis":30000000,"maximum_total_fee_satoshis":30000000,
                "admission_dgb_slots":3,"operational_dgb_slots":1,"admission_carrier_slots":3,"operational_carrier_slots":1,
                "missing_admission_dgb_slots":0,"missing_operational_dgb_slots":0,
                "missing_admission_carrier_slots":0,"missing_operational_carrier_slots":1,
                "admission_dgb_satoshis_each":10000000,"operational_dgb_satoshis_each":20000000,"carrier_cents_each":100,
                "total_output_satoshis":0,"total_carrier_cents":100})");
            result.pushKV("plan_id", std::string(64, 'c'));
            return result;
        });
        panel->refreshStatus();
        auto pool = PaymasterLiquidityPoolStatus(); pool.pushKV("preparation", steps);
        panel->setLiquidityPoolForTesting(pool);
        panel->setMutationSnapshotsAvailableForTesting(true, true, true);
        panel->setOperatorStatusForTesting(snapshot);
        auto* next = panel->findChild<QPushButton*>("paymasterOperatorNextAction");
        QVERIFY(next && next->text().contains("Review setup fee"));
        bool opened{false};
        QTimer answer;
        connect(&answer, &QTimer::timeout, panel.get(), [&] {
            if (auto* review = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                ++approvals;
                review->done(QMessageBox::No);
                return;
            }
            auto* dialog = panel->findChild<QDialog*>("paymasterReviewPreparationFee");
            if (!dialog || !dialog->isVisible()) return;
            opened = true;
            auto* fee = dialog->findChild<QLineEdit*>("paymasterReplacementSetupFee");
            QVERIFY(fee && fee->text() == "0.20000000");
            fee->setText("0.30000000");
            if (outcome == "wallet_change") panel->setWalletModel(nullptr);
            outcome == "decline" ? dialog->reject() : dialog->accept();
        });
        answer.start(5);
        next->click();
        QVERIFY(opened);
        QTest::qWait(30);
        QCOMPARE(cancels, outcome == "preview" || outcome == "preview_error" || outcome == "signed_race" ? 1 : 0);
        QCOMPARE(previews, outcome == "preview" || outcome == "preview_error" ? 1 : 0);
        QCOMPARE(approvals, outcome == "preview" ? 1 : 0);
        QCOMPARE(executions, 0);
    }
}

namespace {
UniValue PaymasterStartWithoutReserves()
{
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("start_requested", true);
    provider.pushKV("ready", false);
    provider.pushKV("pool_ready", false);
    provider.pushKV("service_state", "waiting_for_readiness");
    provider.pushKV("active_operations", UniValue{UniValue::VARR});
    provider.pushKV("preparation", UniValue{UniValue::VARR});
    auto pool = provider.find_value("pool");
    pool.pushKV("admission_carriers", 0);
    pool.pushKV("operational_carriers", 0);
    pool.pushKV("complete_operational_slots", 0);
    provider.pushKV("pool", pool);
    auto liquidity = provider.find_value("liquidity");
    auto policy = liquidity.find_value("policy");
    policy.pushKV("automatic_replenishment", false);
    policy.pushKV("paid_maintenance_approved", false);
    liquidity.pushKV("policy", policy);
    liquidity.pushKV("maintenance_state", "waiting_for_maintenance_approval");
    liquidity.pushKV("admission_carriers", PaymasterLiquiditySlotStatus(0, 0, 3, 3));
    liquidity.pushKV("operational_carriers", PaymasterLiquiditySlotStatus(0, 0, 1, 1));
    provider.pushKV("liquidity", liquidity);
    UniValue errors{UniValue::VARR};
    errors.push_back("PAYMASTER_ADMISSION_CARRIERS_MISSING");
    errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    provider.pushKV("readiness_errors", errors);
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
    return snapshot;
}
}

void PaymasterWidgetTests::paymasterStartIntentNeedsReserveApproval()
{
    using Phase = PaymasterOperationController::Phase;
    auto snapshot = PaymasterStartWithoutReserves();
    const auto observe = [](const UniValue& current) {
        PaymasterOperationController controller;
        controller.reset(1);
        controller.observe(current, 1, 100);
        return controller;
    };
    auto controller = observe(snapshot);
    QCOMPARE(controller.phase, Phase::Blocked);
    QVERIFY(controller.startNeedsReserveApproval());
    QCOMPARE(controller.error, QStringLiteral("PAYMASTER_POOL_PREPARATION_REQUIRED"));
    QVERIFY(controller.begin(QStringLiteral("Restore and start"), 1));
    QVERIFY(!controller.begin(QStringLiteral("Duplicate"), 1));
    for (const auto* key : {"pending", "reserved"}) {
        auto current = snapshot;
        auto provider = current.find_value("provider");
        auto liquidity = provider.find_value("liquidity");
        auto counts = liquidity.find_value("operational_carriers");
        counts.pushKV(key, 1);
        liquidity.pushKV("operational_carriers", counts);
        provider.pushKV("liquidity", liquidity);
        current.pushKV("provider", provider);
        auto waiting = observe(current);
        QVERIFY(!waiting.startNeedsReserveApproval());
        QCOMPARE(waiting.phase, Phase::Waiting);
        QVERIFY(!waiting.begin(QStringLiteral("Duplicate"), 1));
    }
    for (const auto* state : {"pending_creation", "pending_confirmation", "conflict", "unknown"}) {
        auto current = snapshot;
        auto provider = current.find_value("provider");
        UniValue step{UniValue::VOBJ}, work{UniValue::VARR};
        step.pushKV("state", state); work.push_back(step);
        // Either journal alone is sufficient to prevent a new preparation.
        for (const auto* journal : {"preparation", "active_operations"}) {
            auto working = provider; working.pushKV(journal, work);
            current.pushKV("provider", working);
            QVERIFY(!observe(current).startNeedsReserveApproval());
        }
    }
    for (const auto* guard : {"enabled", "wallet_locked"}) {
        auto current = snapshot;
        auto provider = current.find_value("provider");
        provider.pushKV(guard, std::string{guard} == "wallet_locked");
        current.pushKV("provider", provider);
        QCOMPARE(observe(current).error, std::string{guard} == "enabled"
            ? QStringLiteral("PAYMASTER_PROVIDER_DISABLED") : QStringLiteral("PAYMASTER_WALLET_LOCKED"));
    }
    auto provider = snapshot.find_value("provider");
    provider.pushKV("liquidity", UniValue{UniValue::VOBJ});
    snapshot.pushKV("provider", provider);
    QVERIFY(!observe(snapshot).startNeedsReserveApproval()); // Incomplete data cannot authorize a new task.
}

void PaymasterWidgetTests::paymasterPreparationContinuesAfterRefresh_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* name : {"fee_recovery", "start_only", "decline", "wallet_change", "privacy"})
        QTest::newRow(name) << QString::fromLatin1(name);
}

void PaymasterWidgetTests::paymasterPreparationContinuesAfterRefresh()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = PaymasterStartWithoutReserves();
    auto provider = snapshot.find_value("provider");
    UniValue step;
    QVERIFY(step.read(R"({"plan_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "kind":"preparation","asset":"dd_carrier","state":"pending_creation","error":"PAYMASTER_POOL_FEE_LIMIT",
        "maximum_fee_satoshis":20000000,"diagnostic":"estimated fee 0.3703 DGB exceeds approved setup limit 0.20 DGB"})"));
    UniValue steps{UniValue::VARR}; steps.push_back(step);
    if (scenario != "start_only") {
        provider.pushKV("preparation", steps);
        provider.pushKV("active_operations", steps);
        snapshot.pushKV("provider", provider);
        snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
    }
    DigiDollarPaymasterWidget::RpcCallback pending;
    std::string command;
    UniValue params;
    int cancellations{0}, previews{0}, executions{0}, starts{0}, approvals{0};
    panel->setAsyncRpcExecutorForTesting([&](const std::string& name, const UniValue& args, DigiDollarPaymasterWidget::RpcCallback callback) {
        QVERIFY(!pending);
        command = name; params = args; pending = std::move(callback);
        if (name == "preparepaymasterpool") {
            if (args[0].find_value("cancel").isTrue()) ++cancellations;
            else if (args[0].find_value("execute").isTrue()) ++executions;
            else ++previews;
        } else if (name == "startpaymaster") ++starts;
        else QVERIFY(name == "getpaymasteroperatorinfo" || name == "getpaymasterfinancestatus");
    });
    const auto reply = [&](const UniValue& value) {
        QVERIFY(pending);
        auto callback = std::move(pending); pending = {};
        callback(value, {});
    };
    const auto finish_refresh = [&] {
        QCOMPARE(command, std::string{"getpaymasteroperatorinfo"});
        reply(snapshot);
        if (pending) {
            QCOMPARE(command, std::string{"getpaymasterfinancestatus"});
            reply(PaymasterOverviewFinance());
        }
    };
    panel->refreshStatus(); finish_refresh();
    auto* next = panel->findChild<QPushButton*>("paymasterOperatorNextAction");
    auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
    auto* progress = panel->findChild<QProgressBar*>("paymasterTaskProgress");
    QVERIFY(next && next->isEnabled() && status && progress);
    if (scenario == "start_only") {
        QVERIFY(status->text().contains("No reserve transaction is pending"));
        QVERIFY(progress->isHidden());
        QVERIFY(next->text().contains("Restore reserves and start"));
    } else {
        QVERIFY(next->text().contains("Review setup fee"));
        QTimer::singleShot(0, panel.get(), [&] {
            auto* dialog = panel->findChild<QDialog*>("paymasterReviewPreparationFee");
            QVERIFY(dialog);
            auto* fee = dialog->findChild<QLineEdit*>("paymasterReplacementSetupFee");
            QVERIFY(fee); fee->setText("0.50000000");
            QVERIFY(dialog->findChild<QCheckBox*>()->isChecked());
            dialog->accept();
        });
    }
    next->click();
    QCOMPARE(command, std::string{"preparepaymasterpool"});
    if (scenario != "start_only") {
        QVERIFY(params[0].find_value("cancel").isTrue());
        QCOMPARE(params[0].find_value("plan_id").get_str(), std::string(64, 'a'));
        UniValue cancelled{UniValue::VOBJ};
        cancelled.pushKV("plan_id", std::string(64, 'a'));
        cancelled.pushKV("cancelled", true);
        cancelled.pushKV("preparation", UniValue{UniValue::VARR});
        provider.pushKV("preparation", UniValue{UniValue::VARR});
        provider.pushKV("active_operations", UniValue{UniValue::VARR});
        snapshot.pushKV("provider", provider);
        snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
        reply(cancelled);
        // The next preview must already be in the same serialized RPC chain.
        QVERIFY(pending);
        QCOMPARE(command, std::string{"preparepaymasterpool"});
    }
    QCOMPARE(previews, 1);
    QVERIFY(!params[0].find_value("execute").isTrue());
    const int64_t ceiling{50000000};
    QCOMPARE(params[0].find_value("maximum_fee_satoshis").getInt<int64_t>(), ceiling);
    UniValue preview;
    QVERIFY(preview.read(R"({"accepted":false,"cancelled":false,"executed":false,"preparation":[],
        "admission_dgb_slots":3,"operational_dgb_slots":1,"admission_carrier_slots":3,"operational_carrier_slots":1,
        "missing_admission_dgb_slots":0,"missing_operational_dgb_slots":0,
        "missing_admission_carrier_slots":3,"missing_operational_carrier_slots":1,
        "admission_dgb_satoshis_each":10000000,"operational_dgb_satoshis_each":20000000,"carrier_cents_each":100,
        "total_output_satoshis":0,"total_carrier_cents":400})"));
    preview.pushKV("plan_id", std::string(64, 'c'));
    preview.pushKV("maximum_fee_satoshis", ceiling);
    preview.pushKV("maximum_total_fee_satoshis", ceiling);
    reply(preview);
    // Beat the queued approval dialog with a real delayed status read.
    panel->refreshStatus();
    QVERIFY(pending);
    QTest::qWait(30);
    QVERIFY(!QApplication::activeModalWidget());
    QCOMPARE(executions, 0);
    if (scenario == "wallet_change" || scenario == "privacy") {
        scenario == "privacy" ? panel->setPrivacy(true) : panel->setWalletModel(nullptr);
        reply(snapshot);
        QTest::qWait(30);
        QVERIFY(!QApplication::activeModalWidget());
        QCOMPARE(executions, 0); QCOMPARE(starts, 0);
        return;
    }
    finish_refresh();
    QTimer answer;
    answer.setInterval(5);
    connect(&answer, &QTimer::timeout, panel.get(), [&] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!dialog) return;
        ++approvals;
        QVERIFY(dialog->text().contains("4.00 DD"));
        QVERIFY(dialog->text().contains("Start the provider automatically"));
        dialog->done(scenario == "decline" ? QMessageBox::No : QMessageBox::Yes);
        answer.stop();
    });
    answer.start();
    QTRY_COMPARE(approvals, 1);
    if (scenario == "decline") {
        QCOMPARE(executions, 0); QCOMPARE(starts, 0);
        panel->refreshStatus(); finish_refresh();
        QVERIFY(status->text().contains("No reserve transaction is pending"));
        QVERIFY(progress->isHidden());
        return;
    }
    QCOMPARE(executions, 1);
    QCOMPARE(command, std::string{"preparepaymasterpool"});
    QVERIFY(params[0].find_value("execute").isTrue());
    QCOMPARE(params[0].find_value("plan_id").get_str(), std::string(64, 'c'));
    QCOMPARE(params[0].find_value("maximum_fee_satoshis").getInt<int64_t>(), ceiling);
    next->click(); QCOMPARE(executions, 1);
    auto accepted = preview; accepted.pushKV("accepted", true);
    reply(accepted);
    QCOMPARE(command, std::string{"startpaymaster"});
    QVERIFY(params[0].find_value("wait_for_readiness").isTrue());
    UniValue start{UniValue::VOBJ}; start.pushKV("start_requested", true);
    reply(start);
    step.pushKV("plan_id", std::string(64, 'c'));
    step.pushKV("txid", std::string(64, 'd'));
    step.pushKV("state", "pending_confirmation"); step.pushKV("error", "");
    step.pushKV("maximum_fee_satoshis", ceiling);
    step.pushKV("confirmations", 0); step.pushKV("required_confirmations", 1);
    steps.clear(); steps.setArray(); steps.push_back(step);
    provider.pushKV("active_operations", steps); provider.pushKV("preparation", steps);
    auto liquidity = provider.find_value("liquidity");
    const auto saved_policy = liquidity.find_value("policy");
    liquidity.pushKV("maintenance_state", "waiting_for_liquidity_confirmation");
    liquidity.pushKV("admission_carriers", PaymasterLiquiditySlotStatus(0, 3, 0, 3));
    liquidity.pushKV("operational_carriers", PaymasterLiquiditySlotStatus(0, 1, 0, 1));
    provider.pushKV("liquidity", liquidity);
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
    finish_refresh();
    QVERIFY(status->text().contains("0/1"));
    QVERIFY(!progress->isHidden());
    provider.pushKV("pool_ready", true); provider.pushKV("ready", true);
    provider.pushKV("running", true); provider.pushKV("start_requested", false);
    provider.pushKV("service_state", "active");
    provider.pushKV("active_operations", UniValue{UniValue::VARR});
    provider.pushKV("preparation", UniValue{UniValue::VARR});
    provider.pushKV("readiness_errors", UniValue{UniValue::VARR});
    const auto ready_provider = GuidedOperatorSnapshot().find_value("provider");
    provider.pushKV("pool", ready_provider.find_value("pool"));
    liquidity = ready_provider.find_value("liquidity");
    liquidity.pushKV("policy", saved_policy);
    provider.pushKV("liquidity", liquidity);
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("diagnostics", DigiDollar::Paymaster::OperatorDiagnostics(provider, 0, 100));
    panel->refreshStatus(); finish_refresh();
    QVERIFY(status->text().contains("5/5"));
    QVERIFY(progress->isHidden());
    QCOMPARE(cancellations, scenario == "start_only" ? 0 : 1);
    QCOMPARE(previews, 1); QCOMPARE(executions, 1); QCOMPARE(starts, 1);
}

void PaymasterWidgetTests::paymasterReservePresets_data()
{
    QTest::addColumn<QString>("theme");
    QTest::newRow("dark") << QStringLiteral("dark");
    QTest::newRow("light") << QStringLiteral("light");
}

void PaymasterWidgetTests::paymasterReserveReduction_data()
{
    QTest::addColumn<QString>("theme");
    QTest::addColumn<QString>("decision");
    for (const auto* theme : {"dark", "light"}) {
        for (const auto* decision : {"cancel", "approve", "blocked", "changed", "bad_receipt", "lost_reply", "wallet_change", "privacy",
                                    "increased_fee", "bad_fee", "fee_limit", "wallet_limit", "busy", "busy_preview", "busy_timeout", "busy_changed", "busy_wallet", "busy_privacy", "untrusted_busy"})
            QTest::newRow(qPrintable(QString::fromLatin1(theme) + '-' + decision)) << QString::fromLatin1(theme) << QString::fromLatin1(decision);
    }
}

void PaymasterWidgetTests::paymasterReserveReduction()
{
    QFETCH(QString, theme);
    QFETCH(QString, decision);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto liquidity = provider.find_value("liquidity");
    auto saved = liquidity.find_value("policy");
    saved.pushKV("paid_maintenance_approved", false);
    saved.pushKV("updated_at", 100);
    int available{3};
    const auto update = [&](const UniValue& policy) {
        liquidity.pushKV("policy", policy);
        liquidity.pushKV("policy_configured", true);
        for (const auto& pair : {std::pair{"admission_dgb", "target_admission_dgb"}, {"operational_dgb", "target_operational_dgb"},
                                {"admission_carriers", "target_admission_carriers"}, {"operational_carriers", "target_operational_carriers"}}) {
            auto slot = liquidity.find_value(pair.first);
            const int ready = QString::fromLatin1(pair.first).startsWith("admission") ? available * 3 : available;
            slot.pushKV("ready", ready);
            slot.pushKV("target", policy.find_value(pair.second));
            slot.pushKV("counted_toward_target", ready);
            liquidity.pushKV(pair.first, slot);
        }
        auto pool = provider.find_value("pool");
        pool.pushKV("complete_operational_slots", available);
        pool.pushKV("admission_dgb", available * 3); pool.pushKV("admission_carriers", available * 3);
        pool.pushKV("operational_dgb", available); pool.pushKV("operational_carriers", available);
        provider.pushKV("pool", pool);
        provider.pushKV("liquidity", liquidity);
        snapshot.pushKV("provider", provider);
    };
    for (const auto* key : {"target_admission_dgb", "target_admission_carriers"}) saved.pushKV(key, 9);
    for (const auto* key : {"target_operational_dgb", "target_operational_carriers"}) saved.pushKV(key, 3);
    update(saved);
    int saves{0}, previews{0}, executions{0};
    bool exact_binding{true};
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue& params) {
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method == "getpaymasterliquiditystatus") return liquidity;
        if (method == "getpaymasterfinancestatus") {
            auto finance = PaymasterOverviewFinance();
            auto capital = finance.find_value("pool_capital");
            capital.pushKV("dgb_available_satoshis", available == 3 ? 150000000 : 50000000);
            capital.pushKV("carrier_base_cents", available == 3 ? 1200 : 400);
            capital.pushKV("dgb_reserved_satoshis", 0); capital.pushKV("dgb_pending_satoshis", 0);
            capital.pushKV("pending_maintenance_transactions", 0);
            finance.pushKV("pool_capital", capital);
            return finance;
        }
        if (method == "setpaymasterliquiditypolicy") {
            ++saves;
            saved = params[0]; saved.pushKV("updated_at", 101); update(saved);
            return saved;
        }
        if (method == "rebalancepaymasterpool") {
            const auto& options = params[0];
            const bool execute = options.find_value("execute").isTrue();
            execute ? ++executions : ++previews;
            const int64_t proposed_fee = decision == "increased_fee" || (decision == "fee_limit" && previews > 1) ? 75000000 : 50000000;
            exact_binding &= options.find_value("expected_liquidity_updated_at").getInt<int>() == 101 &&
                options.find_value("admission_dgb_slots").getInt<int>() == 3 && options.find_value("operational_dgb_slots").getInt<int>() == 1 &&
                options.find_value("admission_carrier_slots").getInt<int>() == 3 && options.find_value("operational_carrier_slots").getInt<int>() == 1 &&
                options.find_value("dgb_only").isFalse() && options.find_value("maximum_fee_satoshis").getInt<int64_t>() == (execute ? proposed_fee : 50000000) &&
                options.find_value("recommend_fee").isTrue() == !execute;
            if (decision == "blocked") throw std::runtime_error("PAYMASTER_REBALANCE_ACTIVE_RESERVATIONS");
            if (execute && decision == "changed") throw ProviderApplicationError("PAYMASTER_LIQUIDITY_POLICY_CHANGED");
            if (!execute && decision == "busy_preview" && previews == 1) throw ProviderApplicationError("PAYMASTER_PROVIDER_BUSY", "retry_before_execution");
            if (execute && decision.startsWith("busy") && decision != "busy_preview" && (executions == 1 || decision == "busy_timeout")) {
                if (decision == "busy_wallet") QTimer::singleShot(50, panel.get(), [&] { panel->setWalletModel(nullptr); });
                if (decision == "busy_privacy") QTimer::singleShot(50, panel.get(), [&] { panel->setPrivacy(true); });
                throw ProviderApplicationError("PAYMASTER_PROVIDER_BUSY", "retry_before_execution");
            }
            if (execute && decision == "untrusted_busy") throw std::runtime_error("PAYMASTER_PROVIDER_BUSY");
            if (execute && decision == "busy_changed") throw ProviderApplicationError("PAYMASTER_POOL_PLAN_CHANGED");
            if (execute && decision == "fee_limit" && executions == 1) throw ProviderApplicationError("PAYMASTER_RETIREMENT_FEE_LIMIT");
            if (execute && decision == "wallet_limit") throw ProviderApplicationError("PAYMASTER_RETIREMENT_WALLET_FEE_LIMIT");
            UniValue result;
            result.read(R"({"executed":false,"retired_admission_dgb_slots":6,"retired_operational_dgb_slots":2,
                "retired_admission_carrier_slots":6,"retired_operational_carrier_slots":2,"retired_dgb_satoshis":100000000,
                "retired_carrier_cents":800,"maximum_network_fee_satoshis":50000000,"maximum_total_fee_satoshis":100000000})");
            result.pushKV("plan_id", std::string(64, 'c'));
            result.pushKV("maximum_network_fee_satoshis", proposed_fee);
            result.pushKV("maximum_total_fee_satoshis", 2 * proposed_fee);
            result.pushKV("estimated_dgb_fee_satoshis", 100000);
            result.pushKV("estimated_dd_fee_satoshis", decision == "bad_fee" ? 90000000 : proposed_fee == 75000000 ? 60000000 : 12000000);
            result.pushKV("wallet_maximum_fee_satoshis", 1000000000);
            if (execute) {
                if (options.find_value("plan_id").get_str() != std::string(64, 'c')) throw std::runtime_error("Wrong release plan");
                available = 1; update(saved);
                if (decision == "lost_reply") throw std::runtime_error("Lost response after execution");
                result.pushKV("executed", true);
                result.pushKV("dd_txid", std::string(64, 'd')); result.pushKV("dgb_txid", std::string(64, 'e'));
                result.pushKV("dd_network_fee_satoshis", 12000000); result.pushKV("network_fee_satoshis", 100000);
                if (decision == "bad_receipt") result.pushKV("plan_id", std::string(64, 'f'));
            }
            return result;
        }
        throw std::runtime_error("Unexpected reserve reduction RPC");
    });
    panel->refreshStatus();
    auto* preset = panel->findChild<QComboBox*>("paymasterReservePreset");
    auto* save = panel->findChild<QPushButton*>("paymasterSaveLiquidityPolicyPrimary");
    auto* state = panel->findChild<QLabel*>("paymasterReserveState");
    auto* overview_target = panel->findChild<QLabel*>("paymasterCapital_refill_target");
    auto* overview_available = panel->findChild<QLabel*>("paymasterCapital_complete_slots");
    auto* release = panel->findChild<QPushButton*>("paymasterReviewExcessReserves");
    QVERIFY(preset && save && state && overview_target && overview_available && release);
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    SelectPaymasterPage(pages, panel->findChild<QWidget*>("paymasterLiquidityPage"));
    panel->resize(1000, 800);
    panel->show();
    preset->setCurrentIndex(preset->findData(1));
    bool reviewed{false};
    int approvals{0};
    QTimer answer;
    connect(&answer, &QTimer::timeout, panel.get(), [&] {
        if (auto* review = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            ++approvals;
            const bool higher = decision == "increased_fee" || (decision == "fee_limit" && approvals > 1);
            reviewed = review->text().contains("8.00 DD") && review->text().contains(higher ? "1.50000000 DGB total" : "1.00000000 DGB total") &&
                review->text().contains("Estimated fees:") && review->text().contains("one-time release fees") &&
                review->text().contains("Cancel keeps the smaller target");
            if (const auto path = qEnvironmentVariable("DIGIBYTE_PAYMASTER_RELEASE_REVIEW_SCREENSHOT"); !path.isEmpty() && decision == "increased_fee")
                review->grab().save(path + "-" + theme + ".png");
            if (decision == "wallet_change") panel->setWalletModel(nullptr);
            if (decision == "privacy") panel->setPrivacy(true);
            review->done(decision == "cancel" ? QMessageBox::No : QMessageBox::Yes);
        }
    });
    answer.start(10);
    save->click();
    QTRY_COMPARE(previews, decision == "busy_preview" ? 2 : 1);
    if (decision != "blocked" && decision != "bad_fee") QTRY_VERIFY(reviewed);
    if (decision == "busy" || decision == "busy_changed") QTRY_COMPARE(executions, 2);
    if (decision == "busy_timeout") QTRY_COMPARE(executions, 4);
    if (decision == "busy_wallet" || decision == "busy_privacy" || decision == "untrusted_busy") QTest::qWait(900);
    QCoreApplication::processEvents();
    answer.stop();
    QCOMPARE(saves, 1);
    QVERIFY(exact_binding);
    const bool executed = decision != "cancel" && decision != "blocked" && decision != "bad_fee" && decision != "wallet_change" && decision != "privacy";
    QCOMPARE(executions, decision == "busy_timeout" ? 4 : (decision == "busy" || decision == "busy_changed") ? 2 : executed ? 1 : 0);
    QCOMPARE(approvals, decision == "blocked" || decision == "bad_fee" ? 0 : 1);
    if (decision != "wallet_change" && decision != "privacy" && decision != "busy_wallet" && decision != "busy_privacy") {
        QCOMPARE(preset->currentData().toInt(), 1);
        QVERIFY(overview_target->text().contains("1 payment(s)"));
        QVERIFY(state->text().contains("Saved refill target: 1 payment(s)"));
        QVERIFY(overview_available->text().contains(QString::number(available)));
        QCOMPARE(release->isHidden(), available == 1);
        if (available == 3) QVERIFY(state->text().contains("Extra reserves remain"));
    }
    if (decision == "fee_limit" || decision == "busy_timeout" || decision == "busy_changed") {
        auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
        auto* next = panel->findChild<QPushButton*>("paymasterContinueTask");
        QVERIFY(status && next);
        QVERIFY(status->text().contains("No reserves were released by this attempt"));
        QVERIFY(next->text().contains("Recalculate fees"));
        if (decision == "fee_limit") {
            answer.start(10);
            next->click();
            QTRY_COMPARE(executions, 2);
            answer.stop();
            QVERIFY(reviewed);
            QCOMPARE(approvals, 2);
            QCOMPARE(previews, 2);
            QCOMPARE(saves, 1);
            QVERIFY(exact_binding);
        }
    }
    if (decision == "wallet_limit") {
        auto* status = panel->findChild<QLabel*>("paymasterTaskStatus");
        auto* next = panel->findChild<QPushButton*>("paymasterContinueTask");
        QVERIFY(status && next);
        QVERIFY(status->text().contains("wallet-wide transaction limit"));
        QCOMPARE(next->text(), QStringLiteral("Check current status"));
        next->click();
        QCOMPARE(executions, 1);
        QCOMPARE(saves, 1);
    }
    if (decision == "cancel") {
        if (const auto path = qEnvironmentVariable("DIGIBYTE_PAYMASTER_REDUCTION_SCREENSHOT"); !path.isEmpty()) {
            panel->findChild<QGroupBox*>("paymasterAutomaticLiquidityPolicy")->grab().save(path + "-funds-" + theme + ".png");
            pages->setCurrentWidget(panel->findChild<QWidget*>("paymasterOverviewPage"));
            panel->findChild<QWidget*>("paymasterOverviewLiquidityCard")->grab().save(path + "-overview-" + theme + ".png");
        }
        answer.start(10);
        release->click();
        QTRY_COMPARE(previews, 2);
        QCoreApplication::processEvents();
        answer.stop();
        QCOMPARE(executions, 0);
        QCOMPARE(saves, 1); // A later release review does not save any settings.
    }
}

void PaymasterWidgetTests::paymasterReservePresets()
{
    QFETCH(QString, theme);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName(QStringLiteral("paymasterWidget"));
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    auto snapshot = GuidedOperatorSnapshot();
    auto provider = snapshot.find_value("provider");
    auto liquidity = provider.find_value("liquidity");
    auto saved = liquidity.find_value("policy");
    saved.pushKV("target_admission_dgb", 9);
    saved.pushKV("target_operational_dgb", 3);
    saved.pushKV("target_admission_carriers", 9);
    saved.pushKV("target_operational_carriers", 3);
    saved.pushKV("paid_maintenance_approved", true);
    saved.pushKV("maximum_maintenance_fee_per_transaction_satoshis", 12345678);
    saved.pushKV("updated_at", 100);
    liquidity.pushKV("policy", saved);
    liquidity.pushKV("policy_configured", true);
    provider.pushKV("liquidity", liquidity);
    snapshot.pushKV("provider", provider);
    int writes{0};
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue&) {
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        ++writes;
        return UniValue{};
    });
    panel->refreshStatus();
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    auto* capital = panel->findChild<QWidget*>("paymasterLiquidityPage");
    auto* preset = panel->findChild<QComboBox*>("paymasterReservePreset");
    auto* manual = panel->findChild<QWidget*>("paymasterManualReserveTargets");
    auto* summary = panel->findChild<QLabel*>("paymasterLiquidityTargetSummary");
    auto* suggestion = panel->findChild<QLabel*>("paymasterRefillSuggestion");
    auto* admission = panel->findChild<QSpinBox*>("paymasterAdmissionDgbSlots");
    auto* operational = panel->findChild<QSpinBox*>("paymasterOperationalDgbSlots");
    auto* carriers = panel->findChild<QSpinBox*>("paymasterOperationalCarrierSlots");
    auto* fee = panel->findChild<QLineEdit*>("paymasterMaintenanceFeePerTransaction");
    auto* hour = panel->findChild<QLineEdit*>("paymasterMaintenanceFeePerHour");
    auto* day = panel->findChild<QLineEdit*>("paymasterMaintenanceFeePerDay");
    auto* approved = panel->findChild<QCheckBox*>("paymasterPaidMaintenanceApproved");
    auto* discard = panel->findChild<QPushButton*>("paymasterDiscardLiquidity");
    auto* save = panel->findChild<QPushButton*>("paymasterSaveLiquidityPolicyPrimary");
    QVERIFY(pages && capital && preset && manual && summary && suggestion && admission && operational && carriers && fee && hour && day && approved && discard && save);
    SelectPaymasterPage(pages, capital);
    panel->resize(560, 640);
    panel->show();
    QCOMPARE(preset->currentData().toInt(), 0);
    QVERIFY(manual->isVisibleTo(capital));
    QCOMPARE(fee->text(), QStringLiteral("0.12345678"));
    QVERIFY(suggestion->text().contains("below this suggestion"));
    preset->setCurrentIndex(preset->findData(3));
    QCOMPARE(admission->value(), 3);
    QCOMPARE(operational->value(), 3);
    QCOMPARE(carriers->value(), 3);
    QVERIFY(!manual->isVisibleTo(capital));
    QVERIFY(summary->text().contains("3 payment(s)"));
    QVERIFY(summary->text().contains("6.00 DD"));
    QCOMPARE(fee->text(), QStringLiteral("0.75000000"));
    QCOMPARE(hour->text(), QStringLiteral("3.00000000"));
    QCOMPARE(day->text(), QStringLiteral("15.00000000"));
    QCoreApplication::processEvents();
    if (const auto path = qEnvironmentVariable("DIGIBYTE_PAYMASTER_RESERVE_SCREENSHOT"); !path.isEmpty())
        panel->findChild<QGroupBox*>("paymasterAutomaticLiquidityPolicy")->grab().save(path + "-" + theme + ".png");
    QVERIFY(approved->isChecked()); // A proposal preserves the saved choice.
    QCOMPARE(writes, 0);
    panel->refreshStatus();
    QCOMPARE(preset->currentData().toInt(), 3);
    QCOMPARE(fee->text(), QStringLiteral("0.75000000"));
    auto* offer_fee = panel->findChild<QSpinBox*>("paymasterPolicyMaximumNetworkFee");
    auto* offer_user_paid = panel->findChild<QCheckBox*>("paymasterPolicyUserPaid");
    QVERIFY(offer_fee && offer_user_paid);
    offer_fee->setValue(COIN);
    offer_user_paid->setChecked(false);
    // Independent offer drafts must not change the reserve preset, its capital
    // review, or the funding model used by a reserve-only approval.
    QCOMPARE(preset->currentData().toInt(), 3);
    QVERIFY(summary->text().contains("0.9 DGB + 6.00 DD"));
    bool review_seen{false};
    QTimer::singleShot(0, [&] {
        if (auto* review = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            review_seen = review->text().contains("0.75") && review->text().contains("15") && review->text().contains("0.90000000");
            review->done(QMessageBox::No);
        }
    });
    save->click();
    QVERIFY(review_seen);
    QCOMPARE(writes, 0); // Cancelling a higher cost approval never saves.
    discard->click();
    QCOMPARE(preset->currentData().toInt(), 0);
    QCOMPARE(admission->value(), 9);
    QCOMPARE(fee->text(), QStringLiteral("0.12345678"));
    preset->setCurrentIndex(preset->findData(6));
    QCOMPARE(carriers->value(), 6);
    QCOMPARE(fee->text(), QStringLiteral("1.00000000"));
    QCOMPARE(hour->text(), QStringLiteral("4.00000000"));
    QCOMPARE(day->text(), QStringLiteral("20.00000000"));
    preset->setCurrentIndex(preset->findData(0));
    QVERIFY(manual->isVisibleTo(capital));
    carriers->setValue(2);
    QVERIFY(summary->text().contains("2 payment(s)"));
    QCOMPARE(operational->value(), 6); // Manual pairs are never coerced.
    QCOMPARE(preset->currentData().toInt(), 0);
    QTest::keyClick(preset, Qt::Key_Home);
    QCOMPARE(preset->currentData().toInt(), 1);
    QCOMPARE(operational->value(), 1);
    QCOMPARE(fee->text(), QStringLiteral("0.50000000"));
    QVERIFY(!manual->isVisibleTo(capital));
    QCOMPARE(writes, 0);
}

void PaymasterWidgetTests::paymasterRefillPresetsCoverCarrierFees()
{
    BasicTestingSetup test{ChainType::REGTEST};
    DigiDollarWallet calculator;
    CKey key;
    key.MakeNewKey(true);
    const auto script = DigiDollar::CreateDigiDollarP2TR(XOnlyPubKey(key.GetPubKey()), 100);
    for (int capacity : {1, 3, 6}) {
        // Price the actual DD output format with 1-DD input fragmentation,
        // DD/DGB change, metadata and one fee input. This is read-only sizing,
        // not signing or authorizing a transaction.
        const int carriers = 3 + capacity;
        CMutableTransaction transaction;
        transaction.SetDigiDollarType(DD_TX_TRANSFER);
        transaction.vin.resize(carriers + 2);
        for (int i = 0; i < carriers + 1; ++i)
            transaction.vout.emplace_back(1000000, script);
        transaction.vout.emplace_back(COIN, CScript() << OP_1 << std::vector<unsigned char>(32, 1));
        CScript metadata = CScript() << OP_RETURN << std::vector<unsigned char>{'D', 'D'} << CScriptNum(2);
        for (int i = 0; i < carriers + 1; ++i)
            metadata << CScriptNum(100);
        transaction.vout.emplace_back(0, metadata);
        const auto proposed = DigiDollar::Paymaster::SetupLiquidityPreset(true, capacity);
        const auto limit = proposed.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>();
        QVERIFY(calculator.CalculateTransactionFee(transaction) > 10000000);
        QVERIFY(calculator.CalculateTransactionFee(transaction) < limit);
        transaction.vin.resize(64);
        QVERIFY(calculator.CalculateTransactionFee(transaction) > limit);
        // Exceptional fragmentation cannot raise the finite proposal.
        QCOMPARE(proposed.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>(), limit);
    }
}

void PaymasterWidgetTests::paymasterLiquiditySaveAcrossRefresh_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* name : {"approve", "unapproved", "decline", "wallet_change", "privacy",
                             "lost_reply", "malformed_reply", "write_error", "read_error"})
        QTest::newRow(name) << QString::fromLatin1(name);
}

void PaymasterWidgetTests::paymasterLiquiditySaveAcrossRefresh()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = PaymasterStartWithoutReserves();
    auto provider = snapshot.find_value("provider");
    auto liquidity = provider.find_value("liquidity");
    auto saved = liquidity.find_value("policy");
    saved.pushKV("updated_at", 100);
    liquidity.pushKV("policy", saved);
    provider.pushKV("liquidity", liquidity);
    snapshot.pushKV("provider", provider);
    DigiDollarPaymasterWidget::RpcCallback pending;
    std::string command;
    UniValue params;
    int writes{0}, reads{0};
    panel->setAsyncRpcExecutorForTesting([&](const std::string& name, const UniValue& args, DigiDollarPaymasterWidget::RpcCallback callback) {
        QVERIFY(!pending);
        command = name; params = args; pending = std::move(callback);
        if (name == "setpaymasterliquiditypolicy") ++writes;
        else {
            QVERIFY(name == "getpaymasteroperatorinfo" || name == "getpaymasterfinancestatus" || name == "getpaymasterliquiditystatus");
            ++reads;
        }
    });
    const auto reply = [&](const UniValue& value, const QString& error = {}) {
        QVERIFY(pending);
        auto callback = std::move(pending); pending = {};
        callback(value, error);
    };
    const auto refresh_reply = [&] {
        QCOMPARE(command, std::string{"getpaymasteroperatorinfo"});
        reply(snapshot);
        if (pending) {
            QCOMPARE(command, std::string{"getpaymasterfinancestatus"});
            reply(PaymasterOverviewFinance());
        }
    };
    panel->refreshStatus(); refresh_reply();
    auto* automatic = panel->findChild<QCheckBox*>("paymasterAutomaticReplenishment");
    auto* approved = panel->findChild<QCheckBox*>("paymasterPaidMaintenanceApproved");
    auto* limits = panel->findChild<QPushButton*>("paymasterMaintenanceLimitsToggle");
    auto* fee = panel->findChild<QLineEdit*>("paymasterMaintenanceFeePerTransaction");
    auto* hour = panel->findChild<QLineEdit*>("paymasterMaintenanceFeePerHour");
    auto* day = panel->findChild<QLineEdit*>("paymasterMaintenanceFeePerDay");
    auto* save = panel->findChild<QPushButton*>("paymasterSaveLiquidityPolicyPrimary");
    auto* status = panel->findChild<QLabel*>("paymasterLiquidityPolicyStatus");
    auto* targets = panel->findChild<QLabel*>("paymasterLiquidityTargetSaveStatus");
    QVERIFY(automatic && approved && limits && fee && hour && day && save && status && targets);
    QVERIFY(!automatic->isChecked() && !approved->isChecked());
    QVERIFY(!save->isEnabled());
    automatic->click();
    QVERIFY(automatic->isChecked());
    QVERIFY(limits->isChecked());
    QVERIFY(!approved->isChecked()); // Showing the limits does not approve spending.
    QVERIFY(status->text().contains("permission for refill transactions"));
    if (scenario != "unapproved") approved->click();
    fee->setText("0.30000000"); hour->setText("0.70000000"); day->setText("2.40000000");
    panel->refreshStatus();
    QVERIFY(!save->isEnabled());
    refresh_reply(); // Old saved values must not overwrite the pending edit.
    QVERIFY(automatic->isChecked());
    QCOMPARE(approved->isChecked(), scenario != "unapproved");
    QCOMPARE(fee->text(), QStringLiteral("0.30000000"));
    QVERIFY(save->isEnabled());
    QVERIFY(targets->text().contains("Not saved"));
    const auto reads_before_review = reads;
    bool reviewed{false}, review_locked{false}, refresh_blocked{false};
    if (scenario != "unapproved") QTimer::singleShot(0, panel.get(), [&] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!dialog) return;
        reviewed = true;
        review_locked = !save->isEnabled() && !automatic->isEnabled();
        panel->refreshStatus();
        refresh_blocked = !pending && reads == reads_before_review;
        if (scenario == "wallet_change") panel->setWalletModel(nullptr);
        if (scenario == "privacy") panel->setPrivacy(true);
        // A broken lock must fail the test without leaving a nested dialog open.
        dialog->done(scenario == "decline" || !review_locked ? QMessageBox::Cancel : QMessageBox::Yes);
    });
    save->click();
    QCOMPARE(reviewed, scenario != "unapproved");
    if (reviewed) { QVERIFY(review_locked); QVERIFY(refresh_blocked); }
    if (scenario == "decline" || scenario == "wallet_change" || scenario == "privacy") {
        QCOMPARE(writes, 0);
        QVERIFY(!pending);
        if (scenario == "decline") {
            QVERIFY(save->isEnabled());
            QVERIFY(automatic->isChecked() && approved->isChecked());
            QVERIFY(targets->text().contains("Not saved"));
        }
        return;
    }
    QCOMPARE(command, std::string{"setpaymasterliquiditypolicy"});
    QCOMPARE(writes, 1);
    QVERIFY(params[0].find_value("automatic_replenishment").isTrue());
    QCOMPARE(params.size(), scenario == "unapproved" ? size_t{2} : size_t{3});
    if (scenario != "unapproved") QCOMPARE(params[2].get_str(), std::string(64, 'b'));
    QCOMPARE(params[0].find_value("paid_maintenance_approved").get_bool(), scenario != "unapproved");
    QCOMPARE(params[0].find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>(), int64_t{30000000});
    QCOMPARE(params[0].find_value("maximum_maintenance_fee_per_hour_satoshis").getInt<int64_t>(), int64_t{70000000});
    QCOMPARE(params[0].find_value("maximum_maintenance_fee_per_day_satoshis").getInt<int64_t>(), int64_t{240000000});
    save->click(); QCOMPARE(writes, 1);
    const bool failed = scenario == "write_error" || scenario == "read_error";
    if (!failed) {
        saved = params[0]; saved.pushKV("updated_at", 101);
        liquidity.pushKV("policy", saved);
        provider.pushKV("liquidity", liquidity);
        snapshot.pushKV("provider", provider);
    }
    if (scenario == "lost_reply" || failed) reply(UniValue{}, "injected lost or failed save");
    else if (scenario == "malformed_reply") reply(UniValue{UniValue::VOBJ});
    else reply(saved);
    if (scenario == "lost_reply" || scenario == "malformed_reply" || failed) {
        QCOMPARE(command, std::string{"getpaymasterliquiditystatus"});
        QCOMPARE(writes, 1); // Reconcile by reading; never repeat the write automatically.
        if (scenario == "read_error") reply(UniValue{}, "injected status unavailable");
        else reply(liquidity);
    }
    if (failed) {
        QVERIFY(!pending);
        QVERIFY(automatic->isChecked() && approved->isChecked());
        QCOMPARE(fee->text(), QStringLiteral("0.30000000"));
        QCOMPARE(hour->text(), QStringLiteral("0.70000000"));
        QCOMPARE(day->text(), QStringLiteral("2.40000000"));
        // A complete unchanged readback permits another reviewed save. A
        // failed readback leaves the current observation unavailable.
        QCOMPARE(save->isEnabled(), scenario != QLatin1String("read_error"));
        QVERIFY(status->text().contains("Your edits have been kept"));
        QVERIFY(status->text().contains("injected"));
        QVERIFY(targets->text().contains("Not saved"));
        if (scenario == QLatin1String("read_error")) {
            auto* impl = static_cast<PaymasterWidgetImpl*>(panel.get());
            QVERIFY(!impl->liquidity().snapshotAvailable());
            QVERIFY(!impl->hasCompleteMutationSnapshots());
            const int reads_before_retry = reads;
            save->click();
            impl->liquidity().saveLiquidityPolicy();
            QCOMPARE(writes, 1);
            QCOMPARE(reads, reads_before_retry);
            QVERIFY(!pending);
            panel->refreshStatus();
            QVERIFY(!save->isEnabled());
            refresh_reply();
            QVERIFY(!pending);
            QVERIFY(impl->hasCompleteMutationSnapshots());
            QVERIFY(save->isEnabled());
            QVERIFY(automatic->isChecked() && approved->isChecked());
            QCOMPARE(fee->text(), QStringLiteral("0.30000000"));
            QCOMPARE(hour->text(), QStringLiteral("0.70000000"));
            QCOMPARE(day->text(), QStringLiteral("2.40000000"));
            QVERIFY(targets->text().contains("Not saved"));
            QCOMPARE(writes, 1);
        }
        return;
    }
    refresh_reply();
    QVERIFY(automatic->isChecked());
    QCOMPARE(approved->isChecked(), scenario != "unapproved");
    QVERIFY(!save->isEnabled());
    QVERIFY(targets->text().contains("Saved"));
    QVERIFY(status->text().contains(scenario == "unapproved" ? "paid refill is not approved" : "automatic refill is on"));
    // A fresh view must load the canonical policy, not defaults from its form.
    std::unique_ptr<DigiDollarPaymasterWidget> reopened{CreatePaymasterWidget(nullptr)};
    reopened->setRpcExecutorForTesting([&](const std::string& name, const UniValue&) {
        if (name == "getpaymasteroperatorinfo") return snapshot;
        if (name == "getpaymasterfinancestatus") return PaymasterOverviewFinance();
        throw std::runtime_error("Opening settings must not mutate the wallet");
    });
    reopened->refreshStatus();
    QVERIFY(reopened->findChild<QCheckBox*>("paymasterAutomaticReplenishment")->isChecked());
    QCOMPARE(reopened->findChild<QCheckBox*>("paymasterPaidMaintenanceApproved")->isChecked(), scenario != "unapproved");
    QCOMPARE(reopened->findChild<QLineEdit*>("paymasterMaintenanceFeePerTransaction")->text(), QStringLiteral("0.30000000"));
    QCOMPARE(writes, 1);
}


void PaymasterWidgetTests::paymasterOfferPolicyTypedValues_data()
{
    QTest::addColumn<bool>("german");
    QTest::addColumn<QString>("outcome");
    for (bool german : {false, true}) {
        for (const char* outcome : {"saved", "stale_readback", "rpc_error", "invalid", "partial_draft", "sponsored_draft"}) {
            QTest::newRow(qPrintable(QStringLiteral("%1-%2").arg(german ? "de" : "en", outcome)))
                << german << QString::fromLatin1(outcome);
        }
    }
}

void PaymasterWidgetTests::paymasterOfferPolicyTypedValues()
{
    QFETCH(bool, german);
    QFETCH(QString, outcome);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    auto snapshot = GuidedOperatorSnapshot();
    auto old_provider = snapshot.find_value("provider");
    auto old_policy = old_provider.find_value("policy");
    old_policy.pushKV("maximum_user_paid_service_fee_cents", 0);
    old_policy.pushKV("policy_hash", std::string(64, 'a'));
    old_provider.pushKV("policy", old_policy);
    snapshot.pushKV("provider", old_provider);
    UniValue written;
    int writes{0};
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue& params) {
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method == "setpaymasterpolicy") {
            ++writes;
            written = params[0];
            if (outcome == "rpc_error" || outcome == "sponsored_draft") throw std::runtime_error("injected policy write failure");
            auto persisted = written;
            persisted.pushKV("policy_hash", std::string(64, 'b'));
            if (outcome != "stale_readback") {
                auto provider = snapshot.find_value("provider");
                provider.pushKV("policy", persisted);
                snapshot.pushKV("provider", provider);
            }
            return persisted;
        }
        return UniValue{UniValue::VOBJ};
    });
    panel->refreshStatus();
    auto* save = panel->findChild<QPushButton*>("savePaymasterPolicy");
    auto* summary = panel->findChild<QLabel*>("paymasterPolicySummary");
    auto* status = panel->findChild<QLabel*>("paymasterProviderStatus");
    QVERIFY(save && summary && status);
    const QLocale locale = german ? QLocale(QLocale::German) : QLocale::c();
    if (outcome == "partial_draft") {
        auto* amount = panel->findChild<QSpinBox*>("paymasterPolicyMinimumCents");
        QVERIFY(amount);
        amount->setLocale(locale);
        auto* editor = amount->findChild<QLineEdit*>();
        QVERIFY(editor);
        editor->selectAll();
        // A below-minimum intermediate value leaves the numeric value at
        // 100 cents. Text editing alone must mark it as a protected draft.
        QTest::keyClicks(editor, "0");
        const QString partial = editor->text();
        QVERIFY2(!amount->hasAcceptableInput(), qPrintable(partial));
        QCOMPARE(amount->value(), 100);
        panel->refreshStatus();
        QCOMPARE(editor->text(), partial);
        QVERIFY(summary->text().contains("Unsaved changes"));
        save->click();
        QCOMPARE(writes, 0);
        QCOMPARE(editor->text(), partial);
        return;
    }
    const std::vector<std::pair<const char*, int>> fields{
        {"paymasterPolicyFeeBps", 80},
        {"paymasterPolicyMaximumUserPaidServiceFeeCents", 37},
        {"paymasterPolicyMinimumCents", 125},
        {"paymasterPolicyMaximumCents", 234567},
        {"paymasterPolicyMaximumNetworkFee", 12345678},
    };
    for (const auto& [name, value] : fields) {
        auto* field = panel->findChild<QSpinBox*>(name);
        QVERIFY(field);
        field->setLocale(locale);
        auto* editor = field->findChild<QLineEdit*>();
        QVERIFY(editor);
        const bool dgb = QString::fromLatin1(name).endsWith("MaximumNetworkFee");
        QString text = QString::number(value / (dgb ? 100000000.0 : 100.0), 'f', dgb ? 8 : 2);
        editor->selectAll();
        QTest::keyClicks(editor, text);
        QVERIFY2(field->hasAcceptableInput(), qPrintable(QString::fromLatin1(name) + ": " + editor->text()));
        // Do not manually call interpretText: Save and normal keyboard focus
        // handling must commit the exact typed limits.
    }
    // Background refresh while the form is dirty must preserve all edits.
    panel->refreshStatus();
    auto* fee = panel->findChild<QSpinBox*>("paymasterPolicyFeeBps");
    if (outcome == "invalid") {
        auto* editor = fee->findChild<QLineEdit*>();
        const QStringList invalid{"0.801 %", "-0.80 %", "1e3 %", "100.01 %", "0,80 %"};
        for (const QString& text : invalid) {
            editor->setText(text);
            QFocusEvent focus_out(QEvent::FocusOut);
            QApplication::sendEvent(fee, &focus_out);
            save->click();
            QCOMPARE(writes, 0);
            QVERIFY(status->text().contains("not saved"));
            QCOMPARE(editor->text(), text);
            QCOMPARE(fee->value(), 80);
        }
        return;
    }
    if (outcome == "sponsored_draft") {
        auto* sponsored = panel->findChild<QCheckBox*>("paymasterPolicySponsored");
        auto* paid = panel->findChild<QCheckBox*>("paymasterPolicyUserPaid");
        QVERIFY(sponsored && paid);
        sponsored->setChecked(true);
        paid->setChecked(false);
    }
    save->click();
    QCOMPARE(writes, 1);
    const std::vector<std::pair<const char*, int>> expected{
        {"fee_rate_bps", outcome == "sponsored_draft" ? 0 : 80},
        {"maximum_user_paid_service_fee_cents", outcome == "sponsored_draft" ? 0 : 37},
        {"min_amount_cents", 125}, {"max_amount_cents", 234567},
        {"maximum_network_fee_dgb_satoshis", 12345678},
    };
    for (const auto& [name, value] : expected) QCOMPARE(written.find_value(name).getInt<int>(), value);
    for (const auto& [name, value] : fields) QCOMPARE(panel->findChild<QSpinBox*>(name)->value(), value);
    if (outcome == "rpc_error" || outcome == "sponsored_draft") {
        QVERIFY(summary->text().contains("Unsaved changes"));
        QVERIFY(panel->findChild<QLabel*>("paymasterPolicySaveStatus")->text().contains("could not be confirmed"));
    } else if (outcome == "stale_readback") {
        QVERIFY(summary->text().contains("waiting for the updated policy"));
        auto provider = snapshot.find_value("provider");
        written.pushKV("policy_hash", std::string(64, 'b'));
        provider.pushKV("policy", written);
        snapshot.pushKV("provider", provider);
        panel->refreshStatus();
        QVERIFY(summary->text().contains("currently saved"));
    } else {
        QVERIFY(summary->text().contains("currently saved"));
    }
}

void PaymasterWidgetTests::paymasterOfferSpendingLimitsReview_data()
{
    QTest::addColumn<QString>("scenario");
    for (const char* scenario : {"public", "public_light", "restricted", "lower_fee", "higher_fee", "dirty_limits",
                                 "discard_limits", "safety_error", "bad_ack", "wallet_switch", "privacy"}) {
        QTest::newRow(scenario) << QString::fromLatin1(scenario);
    }
}

void PaymasterWidgetTests::paymasterOfferSpendingLimitsReview()
{
    QFETCH(QString, scenario);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(scenario == "public_light" ? ":/css/light" : ":/css/dark");
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    auto snapshot = GuidedOperatorSnapshot();
    if (scenario == "restricted") {
        auto legacy_provider = snapshot.find_value("provider");
        auto legacy_policy = legacy_provider.find_value("policy");
        legacy_policy.pushKV("sponsorship_scope", "restricted");
        legacy_provider.pushKV("policy", legacy_policy);
        snapshot.pushKV("provider", legacy_provider);
    }
    const auto original_policy = snapshot.find_value("provider").find_value("policy");
    const auto original_safety = snapshot.find_value("safety").find_value("policy");
    int offer_writes{0};
    int safety_writes{0};
    UniValue written_safety;
    UniValue saved_safety{UniValue::VOBJ};
    for (const auto& key : original_safety.getKeys()) {
        if (key != "updated_at") saved_safety.pushKV(key, original_safety.find_value(key));
    }
    auto saved_offer = original_policy;
    saved_offer.pushKV("maximum_user_paid_service_fee_cents", 0);
    const auto compatible = [](const UniValue& offer, const UniValue& limits) {
        using namespace wallet::paymaster_rpc::internal;
        auto safety = ParseProviderSafetyPolicy(limits);
        safety.updated_at = 1;
        std::string error;
        return DigiDollar::Paymaster::ValidateProviderSafetyPolicy(safety, ParseProviderPolicy(offer), error);
    };
    panel->setRpcExecutorForTesting([&](const std::string& method, const UniValue& params) {
        if (method == "getpaymasteroperatorinfo") return snapshot;
        if (method == "getpaymastersafetystatus") return snapshot.find_value("safety");
        if (method == "setpaymasterpolicy") {
            ++offer_writes;
            if (!compatible(params[0], saved_safety)) throw ProviderApplicationError("PAYMASTER_PROVIDER_SAFETY_POLICY_CONFLICT");
            saved_offer = params[0];
            auto persisted = params[0];
            persisted.pushKV("policy_hash", std::string(64, 'b'));
            auto provider = snapshot.find_value("provider");
            provider.pushKV("policy", persisted);
            snapshot.pushKV("provider", provider);
            return persisted;
        }
        if (method == "setpaymastersafetypolicy") {
            ++safety_writes;
            written_safety = params[0];
            if (!compatible(saved_offer, written_safety)) throw std::runtime_error("incompatible proposed safety limits");
            if (scenario == "safety_error") throw std::runtime_error("injected safety save failure");
            if (scenario == "bad_ack") return UniValue{UniValue::VOBJ};
            saved_safety = written_safety;
            auto persisted = written_safety;
            persisted.pushKV("updated_at", 2);
            auto safety = snapshot.find_value("safety");
            safety.pushKV("policy", persisted);
            snapshot.pushKV("safety", safety);
            return persisted;
        }
        return UniValue{UniValue::VOBJ};
    });
    panel->refreshStatus();
    auto* sponsored = panel->findChild<QCheckBox*>("paymasterPolicySponsored");
    auto* scope = panel->findChild<QComboBox*>("paymasterPolicySponsorshipScope");
    auto* fee = panel->findChild<QSpinBox*>("paymasterPolicyMaximumNetworkFee");
    auto* save_offer = panel->findChild<QPushButton*>("savePaymasterPolicy");
    auto* review = panel->findChild<QPushButton*>("paymasterReviewPolicyLimits");
    auto* save_limits = panel->findChild<QPushButton*>("savePaymasterProviderSafetyPolicy");
    auto* hint = panel->findChild<QLabel*>("paymasterPolicyLimitsHint");
    auto* tabs = panel->findChild<QTabWidget*>("paymasterFundingSafetyModels");
    auto* pages = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* public_hour = panel->findChild<QLineEdit*>("paymasterSafetyPublicSponsoredMaxNetworkFeePerHour");
    QVERIFY(sponsored && scope && fee && save_offer && review && save_limits && hint && tabs && pages && public_hour);
    QVERIFY(review->isHidden());
    if (scenario != "lower_fee") sponsored->setChecked(true);
    if (scenario == "restricted") {
        panel->findChild<QCheckBox*>("paymasterPolicyUserPaid")->setChecked(false);
        const int restricted = scope->findData("restricted");
        QVERIFY(restricted >= 0); // Retained for exact legacy readback.
        QVERIFY(!(scope->model()->flags(scope->model()->index(restricted, 0)) & Qt::ItemIsEnabled));
        QVERIFY(!tabs->isTabVisible(2));
        QCOMPARE(scope->currentIndex(), restricted); // Exact persisted legacy value, not a new option.
        save_offer->click();
        QCOMPARE(offer_writes, 0);
        QCOMPARE(safety_writes, 0);
        QVERIFY(review->isHidden());
        const auto* status = panel->findChild<QLabel*>("paymasterPolicySaveStatus");
        QVERIFY(status->text().contains("saved sponsorship setting is unsupported"));
        QVERIFY(!status->text().contains("PAYMASTER_"));
        QCOMPARE(snapshot.find_value("provider").find_value("policy").write(), original_policy.write());
        return;
    }
    if (scenario == "lower_fee") fee->setValue(10000000);
    if (scenario == "higher_fee") fee->setValue(150000000);
    if (scenario == "dirty_limits") {
        public_hour->setFocus();
        public_hour->selectAll();
        QTest::keyClicks(public_hour, "0.07");
    }
    const QString draft_hour = public_hour->text();
    save_offer->click();
    QCOMPARE(offer_writes, 1);
    QCOMPARE(safety_writes, 0);
    QVERIFY(!review->isHidden());
    auto* status = panel->findChild<QLabel*>("paymasterPolicySaveStatus");
    QVERIFY(status->text().contains("Offer not saved"));
    QVERIFY(!status->text().contains("PAYMASTER_"));
    QVERIFY(!panel->findChild<QLabel*>("paymasterProviderStatus")->text().contains("PAYMASTER_"));
    QCOMPARE(status->property("statusKind").toString(), QStringLiteral("action"));
    if (scenario == "privacy") {
        panel->setPrivacy(true);
        review->click();
        QCOMPARE(public_hour->text(), draft_hour);
        QVERIFY(hint->parentWidget()->isHidden());
        QCOMPARE(safety_writes, 0);
        return;
    }
    review->click();
    QCOMPARE(offer_writes, 1);
    QCOMPARE(safety_writes, 0); // A review grants no spending authority.
    QCOMPARE(snapshot.find_value("provider").find_value("policy").write(), original_policy.write());
    QCOMPARE(snapshot.find_value("safety").find_value("policy").write(), original_safety.write());
    QCOMPARE(pages->currentWidget()->objectName(), QStringLiteral("paymasterSafetyPolicyPage"));
    QCOMPARE(tabs->currentIndex(), scenario == "lower_fee" ? 0 : scenario == "restricted" ? 2 : 1);
    if (scenario == "public" || scenario == "public_light") {
        panel->resize(1100, 900);
        panel->show();
        QTest::qWait(20);
        QVERIFY(hint->isVisible());
        const QString screenshot_dir = qEnvironmentVariable("DIGIBYTE_QT_TEST_SCREENSHOT_DIR");
        if (!screenshot_dir.isEmpty()) {
            auto* scroll = qobject_cast<QScrollArea*>(pages->currentWidget());
            QVERIFY(scroll && scroll->widget());
            QVERIFY(scroll->widget()->grab().save(screenshot_dir + "/offer-limits-" + scenario + ".png"));
        }
    }
    if (scenario == "dirty_limits") {
        QCOMPARE(public_hour->text(), draft_hour);
        QCOMPARE(panel->findChild<QLineEdit*>("paymasterSafetyPublicSponsoredMaxNetworkFeePerTransaction")->text(), QStringLiteral("0.00000000"));
        QVERIFY(hint->text().contains("unsaved spending limits have been kept"));
        return;
    }
    panel->refreshStatus(); // Polling must keep the proposed limits and offer draft.
    if (scenario == "wallet_switch") {
        panel->setWalletModel(nullptr);
        QVERIFY(review->isHidden());
        QVERIFY(hint->parentWidget()->isHidden());
        QCOMPARE(safety_writes, 0);
        return;
    }
    if (scenario == "discard_limits") {
        panel->findChild<QPushButton*>("paymasterDiscardSafety")->click();
        QCOMPARE(public_hour->text(), draft_hour);
        QVERIFY(sponsored->isChecked());
        QCOMPARE(safety_writes, 0);
        return;
    }
    if (scenario == "safety_error") QTimer::singleShot(0, panel.get(), [] {
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) dialog->accept();
    });
    save_limits->click();
    QCOMPARE(safety_writes, 1);
    QCOMPARE(offer_writes, 1); // Saving limits must not activate the offer.
    if (scenario == "safety_error" || scenario == "bad_ack") {
        QVERIFY(!hint->text().contains("Spending limits saved"));
        QCOMPARE(snapshot.find_value("safety").find_value("policy").write(), original_safety.write());
        return;
    }
    auto expected_user_paid = original_safety.find_value("user_paid");
    if (scenario == "lower_fee") expected_user_paid.pushKV("maximum_network_fee_per_transaction_satoshis", 10000000);
    QCOMPARE(written_safety.find_value("user_paid").write(), expected_user_paid.write());
    const std::string selected = scenario == "restricted" ? "restricted_sponsored" : "public_sponsored";
    const std::string other = scenario == "restricted" ? "public_sponsored" : "restricted_sponsored";
    QCOMPARE(written_safety.find_value(other).write(), original_safety.find_value(other).write());
    if (scenario == "lower_fee") {
        QCOMPARE(written_safety.find_value(selected).write(), original_safety.find_value(selected).write());
    } else {
        const auto& limits = written_safety.find_value(selected);
        QCOMPARE(limits.find_value("maximum_network_fee_per_transaction_satoshis").getInt<int>(), 20000000);
        QCOMPARE(limits.find_value("maximum_reserved_network_fee_satoshis").getInt<int>(), 100000000);
        QCOMPARE(limits.find_value("maximum_network_fee_per_hour_satoshis").getInt<int>(), 200000000);
        QCOMPARE(limits.find_value("maximum_network_fee_per_day_satoshis").getInt<int>(), 1000000000);
        QCOMPARE(limits.find_value("maximum_completed_per_hour").getInt<int>(), 10);
        QCOMPARE(limits.find_value("maximum_completed_per_day").getInt<int>(), 100);
    }
    for (const char* key : {"maximum_active_quotes_total", "maximum_active_quotes_per_netgroup",
                            "maximum_active_quotes_per_recipient", "maximum_quote_requests_per_netgroup_per_minute"}) {
        QCOMPARE(written_safety.find_value(key).write(), original_safety.find_value(key).write());
    }
    QVERIFY(hint->text().contains("Spending limits saved"));
    panel->findChild<QPushButton*>("paymasterReturnToOffer")->click();
    save_offer->click();
    QCOMPARE(offer_writes, 2);
    QCOMPARE(safety_writes, 1);
    QVERIFY(review->isHidden());
    QVERIFY(panel->findChild<QLabel*>("paymasterPolicySummary")->text().contains("currently saved"));
}

void PaymasterWidgetTests::paymasterOfferFormAlignment_data()
{
    QTest::addColumn<bool>("dark");
    QTest::addColumn<int>("width");
    for (bool dark : {false, true}) {
        for (int width : {640, 1200}) {
            QTest::newRow(qPrintable(QStringLiteral("%1-%2").arg(dark ? "dark" : "light").arg(width))) << dark << width;
        }
    }
}

void PaymasterWidgetTests::paymasterOfferFormAlignment()
{
    QFETCH(bool, dark);
    QFETCH(int, width);
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    panel->setObjectName("paymasterWidget");
    QFile css(dark ? ":/css/dark" : ":/css/light");
    QVERIFY(css.open(QIODevice::ReadOnly));
    panel->setStyleSheet(QString::fromUtf8(css.readAll()));
    panel->setOperatorStatusForTesting(GuidedOperatorSnapshot());
    auto* offer = panel->findChild<QWidget*>("paymasterPolicyFeeBps");
    auto* settings = panel->findChild<QStackedWidget*>("paymasterSettingsPages");
    auto* pages = panel->findChild<QStackedWidget*>("paymasterOperatorPages");
    QVERIFY(offer && settings && pages);
    QWidget* page = offer;
    while (page && settings->indexOf(page) < 0) page = page->parentWidget();
    QVERIFY(page);
    pages->setCurrentWidget(settings);
    settings->setCurrentWidget(page);
    pages->setEnabled(true);
    settings->setEnabled(true);
    page->setEnabled(true);
    panel->resize(width, 900);
    panel->show();
    QTest::qWait(20);
    const QList<QString> names{"paymasterDisplayName", "paymasterPolicyFeeBps",
        "paymasterPolicyMaximumUserPaidServiceFeeCents", "paymasterFeeExampleAmount",
        "paymasterPolicyMinimumCents", "paymasterPolicyMaximumCents"};
    int left{-1};
    int right{-1};
    for (const auto& name : names) {
        auto* field = panel->findChild<QWidget*>(name);
        QVERIFY(field && field->isVisible());
        const QPoint start = field->mapTo(panel.get(), QPoint{});
        if (left < 0) { left = start.x(); right = start.x() + field->width(); }
        QCOMPARE(start.x(), left);
        QCOMPARE(start.x() + field->width(), right);
    }
    QVERIFY(panel->width() <= width);
    const QString screenshot_dir = qEnvironmentVariable("DIGIBYTE_QT_TEST_SCREENSHOT_DIR");
    if (!screenshot_dir.isEmpty()) {
        auto* scroll = qobject_cast<QScrollArea*>(page);
        QVERIFY(scroll && scroll->widget());
        QVERIFY(scroll->widget()->grab().save(screenshot_dir + QStringLiteral("/offer-%1-%2.png")
            .arg(dark ? "dark" : "light").arg(width)));
    }
}


void PaymasterWidgetTests::paymasterClientFeeCeilingConsistency()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-fee-ceiling");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    UniValue status = PaymasterClientSafetyStatus();
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return status;
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") return PaymasterPublicOffers(params[0].getInt<int64_t>());
        throw std::runtime_error("Unexpected fee ceiling mutation");
    });
    form.setWalletModel(gui.walletModel.get());
    gui.walletModel->pollBalanceChanged();
    QTRY_VERIFY(client->hasOwnDgbForFees());
    form.setAvailableDigiDollarBalanceForTesting(10000000);
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    form.findChild<QLineEdit*>("addressEdit")->setText(recipient);
    struct Example { qint64 amount; qint64 bps; qint64 per_transfer; qint64 per_day; bool deduct; qint64 expected; };
    const Example examples[]{
        {1643, 200, 100, 1000, false, 32}, {200, 100, 100, 1000, false, 2},
        {200, 100, 100, 1000, true, 1}, {1643, 200, 100, 5, false, 5},
        {1643, 200, 7, 1000, false, 7}, {1643, 0, 100, 1000, false, 0},
        {1643, -1, 100, 1000, false, 100}, {10000000, 10000, 100, 1000, true, 100},
    };
    for (const QString& mode : {QStringLiteral("auto"), QStringLiteral("paymaster")}) {
        auto* combo = form.findChild<QComboBox*>("paymasterFeeMode");
        combo->setCurrentIndex(combo->findData(mode));
        for (const auto& example : examples) {
            form.findChild<QLineEdit*>("amountEdit")->setText(QString::number(example.amount / 100.0, 'f', 2));
            form.findChild<QCheckBox*>("subtractPaymasterFeeFromAmount")->setChecked(example.deduct);
            client->m_clientSafetyMaximumBps = example.bps;
            client->m_clientSafetyMaximumPerTransaction = example.per_transfer;
            client->m_clientSafetyAvailableTodayCents = example.per_day;
            client->updateFeeDisplay();
            QCOMPARE(client->effectiveServiceFeeCap(), example.expected);
            const QString fee = client->formatCents(example.expected);
            QVERIFY(form.findChild<QLabel*>("feeFundingSummary")->text().contains(fee));
            bool reviewed{false};
            QTimer::singleShot(0, &form, [&] {
                auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                QVERIFY(dialog);
                QVERIFY(dialog->text().contains(fee));
                reviewed = true;
                dialog->reject();
            });
            QVERIFY(!client->showConfirmationDialog(recipient, example.amount / 100.0));
            QVERIFY(reviewed);
        }
    }
    form.findChild<QCheckBox*>("subtractPaymasterFeeFromAmount")->setChecked(false);
    form.findChild<QLineEdit*>("amountEdit")->setText("2.00");
    client->refreshClientSafetyStatus();
    client->refreshPaymasterOffers();
    QVERIFY(client->hasCurrentPaymasterOffer());
    // A concurrent payment changes the remaining daily allowance. A directory
    // result evaluated against the old budget must no longer be selectable.
    status.pushKV("spent_service_fee_last_day_cents", 1);
    status.pushKV("available_service_fee_today_cents", 999);
    client->refreshClientSafetyStatus();
    QVERIFY(!client->hasCurrentPaymasterOffer());
    QVERIFY(!form.findChild<QRadioButton*>("paymasterOfferChoice0"));
    client->refreshPaymasterOffers();
    auto* send = form.findChild<QPushButton*>("sendButton");
    auto* offer_status = form.findChild<QLabel*>("paymasterOffersStatus");
    QVERIFY(send->isEnabled());
    WalletModel::RpcCallback pending_status;
    client->setPaymasterAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, WalletModel::RpcCallback callback) {
        QVERIFY(command == "getpaymasterclientsafetystatus");
        QVERIFY(!pending_status);
        pending_status = std::move(callback);
    });
    client->refreshClientSafetyStatus();
    QVERIFY(pending_status);
    QVERIFY(!send->isEnabled());
    QCOMPARE(offer_status->property("statusKind").toString(), QStringLiteral("info"));
    auto failed = std::move(pending_status);
    pending_status = {};
    failed({}, QStringLiteral("status unavailable"));
    QVERIFY(!send->isEnabled());
    QCOMPARE(offer_status->property("statusKind").toString(), QStringLiteral("info"));
    client->refreshClientSafetyStatus();
    QVERIFY(pending_status);
    auto recovered = std::move(pending_status);
    pending_status = {};
    recovered(status, {});
    QVERIFY(send->isEnabled());
    QCOMPARE(offer_status->property("statusKind").toString(), QStringLiteral("info"));

}

void PaymasterWidgetTests::paymasterClientOfferFundingConsistency_data()
{
    QTest::addColumn<QString>("mode");
    QTest::addColumn<bool>("own_dgb");
    QTest::addColumn<QString>("scenario");
    for (const QString& mode : {QStringLiteral("dgb"), QStringLiteral("auto"), QStringLiteral("paymaster")}) {
        for (bool own : {false, true}) {
            for (const QString& scenario : {QStringLiteral("short"), QStringLiteral("exact"), QStringLiteral("change"),
                                           QStringLiteral("deducted"), QStringLiteral("sponsor"), QStringLiteral("fee-limit"), QStringLiteral("empty")}) {
                QTest::newRow(qPrintable(mode + (own ? "-own-" : "-no-dgb-") + scenario)) << mode << own << scenario;
            }
        }
    }
}

void PaymasterWidgetTests::paymasterClientOfferFundingConsistency()
{
    QFETCH(QString, mode);
    QFETCH(bool, own_dgb);
    QFETCH(QString, scenario);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-offer-funding");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    const bool deduct = scenario == "deducted";
    const qint64 balance = scenario == "exact" ? 1652 : scenario == "change" ? 1653 : 1643;
    UniValue offers{UniValue::VARR};
    if (scenario != "empty") {
        auto offer = PaymasterOffer("Paid provider", std::string(64, 'b'), "user_paid", 9,
                                   deduct ? 1634 : 1643, false, QDateTime::currentSecsSinceEpoch() + 600, 50);
        offer.pushKV("subtract_paymaster_fee_from_amount", deduct);
        if (scenario == "fee-limit") {
            offer.pushKV("eligible", false);
            offer.pushKV("fee_limit_reason", "percentage");
            offer.pushKV("maximum_service_fee_bps", 50);
            offer.pushKV("available_service_fee_cents", 100);
        }
        offers.push_back(offer);
    }
    if (scenario == "sponsor" || scenario == "exact") {
        // Exact paid coverage leaves sub-minimum change with the free offer.
        offers.push_back(PaymasterOffer("Sponsor", std::string(64, 'c'), "sponsored", 0, 1643,
                                       false, QDateTime::currentSecsSinceEpoch() + 600));
    }
    int mutations{0};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") return offers;
        ++mutations;
        return UniValue{};
    });
    wallet->EnsureDDWallet();
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 99), balance);
    form.setWalletModel(gui.walletModel.get());
    if (own_dgb) {
        gui.walletModel->pollBalanceChanged();
        QTRY_VERIFY(client->hasOwnDgbForFees());
    }
    QCOMPARE(client->hasOwnDgbForFees(), own_dgb);
    form.setAvailableDigiDollarBalanceForTesting(balance);
    auto* mode_combo = form.findChild<QComboBox*>("paymasterFeeMode");
    mode_combo->setCurrentIndex(mode_combo->findData(mode));
    form.findChild<QLineEdit*>("addressEdit")->setText("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    form.findChild<QLineEdit*>("amountEdit")->setText("16.43");
    form.findChild<QCheckBox*>("subtractPaymasterFeeFromAmount")->setChecked(deduct);
    if (mode != "dgb") QVERIFY(QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection));
    const bool funded_offer = scenario == "exact" || scenario == "deducted" || scenario == "sponsor";
    const bool direct = mode != "paymaster" && own_dgb;
    const bool ready = direct || (mode != "dgb" && funded_offer);
    auto* send = form.findChild<QPushButton*>("sendButton");
    auto* summary = form.findChild<QLabel*>("feeFundingSummary");
    auto* hint = form.findChild<QLabel*>("amountValidationLabel");
    auto* cards = form.findChild<QFrame*>("paymasterOfferCardsFrame");
    auto* status = form.findChild<QLabel*>("paymasterOffersStatus");
    QCOMPARE(send->isEnabled(), ready);
    QVERIFY(!summary->text().contains("Not enough $DD"));
    QVERIFY(!summary->text().contains("below the minimum $DD change"));
    QCOMPARE(summary->property("statusKind").toString(), QStringLiteral("info"));
    if (mode == "dgb" || direct || scenario == "empty") QVERIFY(cards->isHidden());
    if (mode != "dgb") {
        QCOMPARE(client->m_offerPreview.size(), funded_offer ? size_t{1} : size_t{0});
        QCOMPARE(form.findChild<QTableWidget*>("paymasterOffers")->rowCount(), funded_offer ? 1 : 0);
        QCOMPARE(form.findChild<QLabel*>("paymasterRecommendedOffer") != nullptr, funded_offer);
        if (!funded_offer || direct) QVERIFY(status->property("statusKind").toString() != "ready");
        if (!funded_offer && scenario != "empty") {
            auto* rejected = form.findChild<QFrame*>("paymasterExcludedOfferCard0");
            QVERIFY(rejected);
            QVERIFY(rejected->findChildren<QAbstractButton*>().isEmpty());
            const QString reason = rejected->findChild<QLabel*>("paymasterExcludedOfferReason")->text();
            QVERIFY(reason.contains(scenario == "change" ? "below the minimum" : "missing: 0.09 $DD"));
            if (scenario == "fee-limit") QVERIFY(reason.contains("Above your 0.50% limit"));
            QCOMPARE(form.findChild<QLabel*>("paymasterOffersSummary")->text(), QStringLiteral("0 selectable · 1 unavailable"));
        }
    }
    if (mode != "dgb" && !direct && funded_offer) {
        QVERIFY(summary->text().contains(deduct ? "16.34 $DD" : "16.43 $DD"));
        QVERIFY(summary->text().contains(scenario == "sponsor" ? "0.00 $DD" : "0.09 $DD"));
        QVERIFY(!summary->text().contains("17.43")); // No unrelated fee-cap total.
    }
    if (direct) QVERIFY(!hint->text().contains("Not enough $DD"));
    if (!ready) {
        // Neither a synthetic click nor the public slot may bypass the guard.
        send->click();
        client->send(QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"), 1643);
        QCOMPARE(mutations, 0);
    }
    const QString screenshots = qEnvironmentVariable("DIGIBYTE_QT_TEST_SCREENSHOT_DIR");
    if (!screenshots.isEmpty() && mode == "auto" && !own_dgb && (scenario == "short" || scenario == "sponsor")) {
        form.setObjectName("digiDollarTab");
        QFile css(":/css/dark");
        QVERIFY(css.open(QIODevice::ReadOnly));
        form.setStyleSheet(QString::fromUtf8(css.readAll()));
        form.resize(1200, 1800);
        form.show();
        QTest::qWait(20);
        QVERIFY(form.grab().save(screenshots + "/offer-funding-" + scenario + ".png"));
    }
    // Privacy never leaks excluded costs; restoring it retains the classification.
    client->setPrivacy(true);
    QVERIFY(cards->isHidden());
    QVERIFY(!hint->text().contains("0.09"));
    QVERIFY(!summary->text().contains("16.43"));
    client->setPrivacy(false);
    QCOMPARE(send->isEnabled(), ready);
    QCOMPARE(mutations, 0);
}

void PaymasterWidgetTests::paymasterClientOfferCards_data()
{
    QTest::addColumn<QString>("theme");
    QTest::addColumn<int>("width");
    for (const auto& theme : {QStringLiteral("dark"), QStringLiteral("light")}) {
        for (int width : {720, 1200}) {
            QTest::newRow(qPrintable(theme + QString::number(width))) << theme << width;
        }
    }
}

void PaymasterWidgetTests::paymasterClientOfferCards()
{
    QFETCH(QString, theme);
    QFETCH(int, width);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-offer-cards");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    form.setObjectName("digiDollarTab"); // Apply the containing tab's shared styles.
    QFile css(":/css/" + theme);
    QVERIFY(css.open(QIODevice::ReadOnly));
    form.setStyleSheet(QString::fromUtf8(css.readAll()));
    auto* client = form.findChild<PaymasterSendWidget*>();
    auto* timer = client->findChild<QTimer*>("paymasterOfferRefreshTimer");
    timer->stop();
    const int64_t expires = QDateTime::currentSecsSinceEpoch() + 600;
    UniValue offers{UniValue::VARR};
    offers.push_back(PaymasterOffer("Higher fee", std::string(64, 'a'), "user_paid", 5, 325, false, expires, 150));
    offers.push_back(PaymasterOffer("<b>Lowest & cost</b>", std::string(64, 'b'), "user_paid", 2, 325, false, expires));
    auto unavailable = PaymasterOffer("Earlier failed provider", std::string(64, 'c'), "sponsored", 0, 325, false, expires);
    unavailable.pushKV("recommendation_deprioritized", true);
    offers.push_back(unavailable);
    UniValue sent;
    WalletModel::RpcCallback pending_send;
    client->setPaymasterAsyncRpcExecutorForTesting([&](const std::string& method, const UniValue& params, WalletModel::RpcCallback callback) {
        if (method == "getpaymasterclientsafetystatus") callback(PaymasterClientSafetyStatus(), {});
        else if (method == "listdigidollarsendsessions") callback(EmptyPaymasterSessionList(), {});
        else if (method == "getpaymasteroffers") callback(offers, {});
        else if (method == "senddigidollar") {
            sent = params;
            pending_send = std::move(callback);
        } else if (method == "resolvepaymastersession") {
            throw MissingPaymasterSessionError();
        } else QFAIL("Unexpected RPC in offer-card test");
    });
    form.setWalletModel(gui.walletModel.get());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    form.findChild<QRadioButton*>("feeFundingPaymaster")->setChecked(true);
    form.findChild<QLineEdit*>("amountEdit")->setText("3.25");
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    form.findChild<QLineEdit*>("addressEdit")->setText(recipient);
    form.setDialogHandlerForTesting([](QMessageBox::Icon, const QString&, const QString&, QMessageBox::StandardButtons, QMessageBox::StandardButton) { return QMessageBox::Yes; });
    const auto refresh = [&] { return QMetaObject::invokeMethod(client, "refreshPaymasterOffers", Qt::DirectConnection); };
    if (theme == "light" && width == 720) {
        const UniValue normal_offers{offers};
        constexpr size_t limit = DigiDollar::Paymaster::MAX_DIRECTORY_ENTRIES * DigiDollar::Paymaster::MAX_ANNOUNCEMENT_OFFERS;
        for (const size_t count : {size_t{100}, size_t{101}, limit, limit + 1}) {
            offers = UniValue{UniValue::VARR};
            for (size_t index = 1; index < count; ++index) {
                auto excluded = PaymasterOffer("Unavailable", std::string(64, 'c'), "user_paid", 20, 325, false, expires);
                excluded.pushKV("eligible", false);
                excluded.pushKV("fee_limit_reason", "absolute_or_daily");
                excluded.pushKV("maximum_service_fee_bps", -1);
                excluded.pushKV("available_service_fee_cents", 0);
                offers.push_back(excluded);
            }
            offers.push_back(PaymasterOffer("Last eligible sponsor", std::string(64, 'e'), "sponsored", 0, 325, false, expires));
            QVERIFY(refresh());
            QCOMPARE(client->m_offerPreview.size(), count <= limit ? size_t{1} : size_t{0});
            if (count <= limit) QCOMPARE(client->m_offerPreview[0].find_value("provider_id").get_str(), std::string(64, 'e'));
        }
        offers = normal_offers;
    }
    QVERIFY(refresh());
    auto* cards = form.findChild<QFrame*>("paymasterOfferCardsFrame");
    QVERIFY(cards && !cards->isHidden());
    QCOMPARE(form.findChild<QFrame*>("paymasterOfferCard0")->property("providerId").toString(), QString(64, 'b'));
    QVERIFY(form.findChild<QRadioButton*>("paymasterOfferChoice0")->isChecked());
    auto* recommended = form.findChild<QLabel*>("paymasterRecommendedOffer");
    QVERIFY(recommended);
    QCOMPARE(recommended->text(), QStringLiteral("Recommended"));
    QVERIFY(recommended->toolTip().contains("Cheaper offers are ranked lower"));
    QVERIFY(!recommended->testAttribute(Qt::WA_TransparentForMouseEvents));
    auto* first = form.findChild<QFrame*>("paymasterOfferCard0");
    QStringList texts;
    for (auto* label : first->findChildren<QLabel*>()) {
        QCOMPARE(label->textFormat(), Qt::PlainText);
        texts.push_back(label->text());
    }
    QVERIFY(texts.contains(QStringLiteral("<b>Lowest & cost</b>")));
    QVERIFY(texts.contains(QStringLiteral("Service fee: 0.02 $DD (≈ 0.62%)")));
    QVERIFY(texts.contains(QStringLiteral("Total from your wallet: 3.27 $DD")));
    QCOMPARE(form.findChild<QFrame*>("paymasterOfferCard2")->property("providerId").toString(), QString(64, 'c'));
    auto* manual_choice = form.findChild<QRadioButton*>("paymasterOfferChoice1");
    manual_choice->setFocus();
    QTest::keyClick(manual_choice, Qt::Key_Space);
    QVERIFY(form.findChild<QFrame*>("paymasterOfferCard1")->property("feeSelected").toBool());
    // A new cheaper provider changes the recommendation, preserving the
    // operator's explicit choice of another still-valid offer.
    offers.push_back(PaymasterOffer("New sponsor", std::string(64, 'e'), "sponsored", 0, 325, false, expires));
    QVERIFY(refresh());
    QCOMPARE(form.findChild<QFrame*>("paymasterOfferCard0")->property("providerId").toString(), QString(64, 'e'));
    QVERIFY(form.findChild<QRadioButton*>("paymasterOfferChoice2")->isChecked());
    recommended = form.findChild<QLabel*>("paymasterRecommendedOffer");
    QCOMPARE(recommended->text(), QStringLiteral("Recommended"));
    QCOMPARE(recommended->toolTip(), QStringLiteral("Currently the lowest service fee among selectable offers for this payment."));
    QTest::mouseClick(recommended, Qt::LeftButton);
    QVERIFY(form.findChild<QRadioButton*>("paymasterOfferChoice0")->isChecked());
    form.findChild<QRadioButton*>("paymasterOfferChoice2")->click();
    form.setAvailableDigiDollarBalanceForTesting(325);
    auto* funding_summary = form.findChild<QLabel*>("feeFundingSummary");
    auto* funding_send = form.findChild<QPushButton*>("sendButton");
    QVERIFY(!funding_send->isEnabled()); // The manual higher-fee choice became unavailable.
    QVERIFY(!funding_summary->text().contains("Not enough $DD"));
    QCOMPARE(funding_summary->property("statusKind").toString(), QStringLiteral("info"));
    QVERIFY(!form.findChild<QRadioButton*>("paymasterOfferChoice2"));
    QCOMPARE(client->m_paymasterPreviewTotalCents, qint64{-1});
    QCOMPARE(form.findChild<QLabel*>("paymasterOffersSummary")->text(), QStringLiteral("2 selectable · 2 unavailable"));
    QVERIFY(funding_send->toolTip().contains("Choose an available"));
    form.findChild<QRadioButton*>("paymasterOfferChoice0")->click();
    QVERIFY(funding_send->isEnabled()); // The sponsored offer costs only 3.25.
    QVERIFY(form.findChild<QLabel*>("amountValidationLabel")->text().contains("within the send limits"));
    client->setPrivacy(true);
    QVERIFY(!funding_send->toolTip().contains("3.30"));
    QVERIFY(!funding_summary->text().contains("3.30"));
    QVERIFY(cards->isHidden());
    QVERIFY(!form.findChild<QRadioButton*>("paymasterOfferChoice0"));
    client->setPrivacy(false);
    QVERIFY(form.findChild<QRadioButton*>("paymasterOfferChoice0")->isChecked());
    form.resize(width, 1600);
    form.show();
    QTest::qWait(20);
    QVERIFY(cards->width() <= form.width());
    const QString screenshots = qEnvironmentVariable("DIGIBYTE_QT_TEST_SCREENSHOT_DIR");
    if (!screenshots.isEmpty()) {
        QVERIFY(form.findChild<QFrame*>("feeFrame")->grab().save(screenshots + "/offer-cards-" + theme + "-" + QString::number(width) + ".png"));
    }
    form.setAvailableDigiDollarBalanceForTesting(1000);
    QVERIFY(funding_send->isEnabled());
    // Editing the amount invalidates both the cost preview and selection.
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    amount->setText("3.26");
    QVERIFY(!form.findChild<QRadioButton*>("paymasterOfferChoice0"));
    QVERIFY(!client->hasCurrentPaymasterOffer());
    amount->setText("3.25");
    QVERIFY(refresh());
    QVERIFY(form.findChild<QRadioButton*>("paymasterOfferChoice0")->isChecked());
    // Select a higher fee explicitly and verify the immutable RPC template.
    form.findChild<QRadioButton*>("paymasterOfferChoice2")->click();
    auto* send = form.findChild<QPushButton*>("sendButton");
    QCOMPARE(send->text(), QStringLiteral("Send payment"));
    QVERIFY(send->isEnabled());
    send->click();
    QVERIFY(pending_send);
    QCOMPARE(sent[6].find_value("preferred_provider_id").get_str(), std::string(64, 'a'));
    QCOMPARE(sent[6].find_value("preferred_offer_id").get_str(), std::string(64, 'd'));
    QVERIFY(sent[6].find_value("prepare_only").isTrue());
    auto unavailable_callback = std::move(pending_send);
    unavailable_callback({}, QStringLiteral("PAYMASTER_SELECTED_OFFER_UNAVAILABLE"));
    QVERIFY(!client->hasCurrentPaymasterOffer());
    QVERIFY(!form.findChild<QLineEdit*>("addressEdit")->isReadOnly());
    QVERIFY(!form.findChild<QRadioButton*>("paymasterOfferChoice0"));
    // A subsequent explicit send uses a fresh preview; no silent substitute.
    QVERIFY(refresh());
    form.findChild<QRadioButton*>("paymasterOfferChoice2")->click();
    send->click();
    QVERIFY(pending_send);
    // Wallet closure erases cards and rejects the delayed old-wallet reply.
    form.setWalletModel(nullptr);
    auto callback = std::move(pending_send);
    callback(PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED"), {});
    QVERIFY(!form.findChild<QRadioButton*>("paymasterOfferChoice0"));
    QVERIFY(!client->hasCurrentPaymasterOffer());
}

void PaymasterWidgetTests::paymasterAppNumberFormat()
{
    struct RestoreLocale {
        QLocale saved;
        ~RestoreLocale() { QLocale::setDefault(saved); }
    } restore;
    for (const auto& locale : {QLocale::c(), QLocale(QLocale::German)}) {
        QLocale::setDefault(locale);
        PaymasterAmountSpinBox amount(nullptr);
        QCOMPARE(amount.locale(), QLocale::c());
        amount.setValue(1234567);
        QCOMPARE(amount.text(), QStringLiteral("12345.67 DD"));
        QCOMPARE(PaymasterFormatDD(1234567), QString::fromUtf8("12\xE2\x80\x89" "345.67"));
        QCOMPARE(PaymasterFormatDGB(1234567890000LL), QString::fromUtf8("12\xE2\x80\x89" "345.67890000"));
        auto* editor = amount.findChild<QLineEdit*>();
        editor->setText("1,000.00 DD");
        QVERIFY(!amount.hasAcceptableInput());
        amount.interpretText();
        QCOMPARE(amount.value(), 1234567);
        std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
        for (auto* spin : panel->findChildren<QSpinBox*>()) QCOMPARE(spin->locale(), QLocale::c());
        for (auto* spin : panel->findChildren<QDoubleSpinBox*>()) QCOMPARE(spin->locale(), QLocale::c());
        auto* rate = panel->findChild<QSpinBox*>("paymasterPolicyFeeBps");
        rate->setValue(80);
        QVERIFY(rate->text().contains("0.80"));
        QVERIFY(!rate->text().contains(','));
    }
}


void PaymasterWidgetTests::paymasterClientPercentageLimits()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-percentage-policy");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    UniValue status = PaymasterClientSafetyStatus();
    UniValue saved;
    std::string save_error;
    std::string offers_error;
    QString warning;
    int dialogs{0};
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString& message,
                                      QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        warning = message;
        ++dialogs;
        return QMessageBox::Ok;
    });
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return status;
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") throw std::runtime_error(offers_error);
        if (command == "setpaymasterclientsafetypolicy") {
            if (!save_error.empty()) throw std::runtime_error(save_error);
            saved = params[0];
            status.pushKV("policy", saved);
            return saved;
        }
        throw std::runtime_error("unexpected percentage test RPC");
    });
    wallet->EnsureDDWallet();
    wallet->GetDDWallet()->AddDDUTXO(COutPoint(uint256::ONE, 99), 1000);
    form.setWalletModel(gui.walletModel.get());
    form.setAvailableDigiDollarBalanceForTesting(1000);
    QVERIFY(client->m_clientSafetyStatus->text().contains("Percentage limit not configured"));
    bool reviewed{false};
    QTimer::singleShot(0, &form, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        QVERIFY(dialog);
        auto* percentage = dialog->findChild<QDoubleSpinBox*>("clientSafetyPercentDialog");
        auto* per_transfer = dialog->findChild<QSpinBox*>("clientSafetyPerTransferDialog");
        auto* per_day = dialog->findChild<QSpinBox*>("clientSafetyPerDayDialog");
        QVERIFY(percentage && per_transfer && per_day);
        QCOMPARE(percentage->value(), 1.0);
        QCOMPARE(per_transfer->text(), QStringLiteral("1.00 DD"));
        QCOMPARE(per_day->text(), QStringLiteral("10.00 DD"));
        QVERIFY(saved.isNull()); // Displaying the suggestion grants no approval.
        for (auto* label : dialog->findChildren<QLabel*>()) QVERIFY(!label->text().contains("cents"));
        per_transfer->findChild<QLineEdit*>()->setText("1.25 DD");
        per_day->findChild<QLineEdit*>()->setText("12.34 DD");
        per_transfer->interpretText();
        per_day->interpretText();
        QCOMPARE(per_transfer->value(), 125);
        QCOMPARE(per_day->value(), 1234);
        percentage->setValue(0.50);
        reviewed = true;
        dialog->accept();
    });
    client->configureClientSafetyPolicy();
    QVERIFY(reviewed);
    QCOMPARE(saved.find_value("maximum_service_fee_bps").getInt<int>(), 50);
    QCOMPARE(saved.find_value("maximum_service_fee_per_transaction_cents").getInt<int>(), 125);
    QCOMPARE(saved.find_value("maximum_service_fee_per_day_cents").getInt<int>(), 1234);
    QCOMPARE(client->m_clientSafetyMaximumBps, qint64{50});
    QVERIFY(client->m_clientSafetyStatus->text().contains("0.50%"));

    save_error = "PAYMASTER_INVALID_CLIENT_SAFETY_POLICY";
    QTimer::singleShot(0, &form, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        QVERIFY(dialog);
        dialog->accept();
    });
    client->configureClientSafetyPolicy();
    QVERIFY(warning.contains("Payments remain blocked"));
    QVERIFY(warning.contains("existing reservations remain protected"));
    QVERIFY(!warning.contains("PAYMASTER_"));
    QCOMPARE(client->m_clientSafetyError, QString::fromStdString(save_error));
    QVERIFY(!client->m_clientSafetyConfigured);

    save_error.clear();
    QTimer::singleShot(0, &form, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        QVERIFY(dialog);
        dialog->findChild<QPushButton*>("clientSafetyRestoreDefaultsButton")->click();
        QCOMPARE(dialog->findChild<QSpinBox*>("clientSafetyPerTransferDialog")->text(), QStringLiteral("1.00 DD"));
        QCOMPARE(dialog->findChild<QSpinBox*>("clientSafetyPerDayDialog")->text(), QStringLiteral("10.00 DD"));
        QCOMPARE(dialog->findChild<QDoubleSpinBox*>("clientSafetyPercentDialog")->value(), 1.0);
        const QString screenshot = qEnvironmentVariable("DIGIBYTE_PAYMASTER_OFFERS_SCREENSHOT");
        if (!screenshot.isEmpty()) QVERIFY(dialog->grab().save(screenshot + "-dd-limits.png"));
        dialog->accept();
    });
    client->configureClientSafetyPolicy();
    QVERIFY(client->m_clientSafetyConfigured);
    QCOMPARE(saved.find_value("maximum_service_fee_per_transaction_cents").getInt<int>(), 100);
    QCOMPARE(saved.find_value("maximum_service_fee_per_day_cents").getInt<int>(), 1000);
    QVERIFY(client->m_clientSafetyError.isEmpty());
    form.findChild<QLineEdit*>("amountEdit")->setText("1.11");
    for (const char* error : {"PAYMASTER_CLIENT_SAFETY_POLICY_REQUIRED", "PAYMASTER_INVALID_CLIENT_SAFETY_STATE"}) {
        offers_error = error;
        client->refreshPaymasterOffers();
        QVERIFY(!client->hasCurrentPaymasterOffer());
        QVERIFY(!warning.contains("PAYMASTER_"));
        QVERIFY(!client->m_offersStatus->text().contains("Try again"));
        if (offers_error == "PAYMASTER_CLIENT_SAFETY_POLICY_REQUIRED") {
            QVERIFY(warning.contains("Set and save"));
        } else {
            QVERIFY(warning.contains("Payments remain blocked"));
        }
        const int before_poll = dialogs;
        client->requestPaymasterOffers(/*background=*/true);
        QCOMPARE(dialogs, before_poll); // A repeating background check is never modal.
    }
    form.setWalletModel(nullptr);
    QCOMPARE(client->m_clientSafetyMaximumBps, qint64{-1});
}

void PaymasterWidgetTests::paymasterWaitsForFullHistory_data()
{
    QTest::addColumn<bool>("other_wallet");
    QTest::addColumn<bool>("unload_scan_model");
    QTest::newRow("selected-wallet") << false << false;
    QTest::newRow("another-wallet-on-node") << true << false;
    QTest::newRow("unloaded-model-still-scanning") << true << true;
}

void PaymasterWidgetTests::paymasterWaitsForFullHistory()
{
    QFETCH(bool, other_wallet);
    QFETCH(bool, unload_scan_model);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-history-client");
    auto scanned_wallet = other_wallet ? SetupDescriptorsWallet(m_node, test, "qt-history-other") : wallet;
    wallet->EnsureDDWallet();
    scanned_wallet->EnsureDDWallet();
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarMiniGUI scan_gui(m_node);
    if (other_wallet) scan_gui.initModelForWallet(m_node, scanned_wallet);
    WalletModel* const scan_model = other_wallet ? scan_gui.walletModel.get() : gui.walletModel.get();
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    int sends{0};
    int offer_reads{0};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") { ++offer_reads; return PaymasterPublicOffers(); }
        ++sends;
        throw std::runtime_error("History waiting must not start a payment");
        return UniValue{};
    });
    form.setWalletModel(gui.walletModel.get());
    auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
    mode->setCurrentIndex(mode->findData(QStringLiteral("paymaster")));
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    form.findChild<QLineEdit*>("addressEdit")->setText(recipient);
    form.findChild<QLineEdit*>("amountEdit")->setText("3.25");
    form.setAvailableDigiDollarBalanceForTesting(1000);
    form.show();
    client->refreshPaymasterOffers();
    QVERIFY(client->hasCurrentPaymasterOffer());
    QVERIFY(client->isReady());
    const int before = offer_reads;
    std::unique_ptr<DigiDollarPaymasterWidget> panel{CreatePaymasterWidget(nullptr)};
    int provider_reads{0};
    panel->setAsyncRpcExecutorForTesting([&](const std::string&, const UniValue&, DigiDollarPaymasterWidget::RpcCallback) { ++provider_reads; });

    // Exercise the real, unchanged history worker while its wallet lock is
    // unavailable. Avoid pumping unrelated Qt wallet timers until release.
    std::promise<void> acquired;
    auto ready = acquired.get_future();
    std::mutex mutex;
    std::condition_variable condition;
    bool release{false};
    std::thread holder([&] {
        LOCK(scanned_wallet->cs_wallet);
        acquired.set_value();
        std::unique_lock<std::mutex> lock(mutex);
        condition.wait(lock, [&] { return release; });
    });
    ready.wait();
    int history_replies{0};
    bool history_ok{true};
    const auto history_reply = [&](UniValue result, QString error) {
        ++history_replies;
        history_ok &= error.isEmpty() && result.isArray();
    };
    scan_model->getDigiDollarTransactionHistoryAsync(0, 0, history_reply);
    scan_model->getDigiDollarTransactionHistoryAsync(0, 0, history_reply); // coalesced
    const bool blocked = client->historyBlocksPreparation() && !client->isReady();
    client->send(recipient, 325); // Direct invocation cannot bypass the wait.
    client->refreshPaymasterOffers();
    panel->setWalletModel(gui.walletModel.get());
    const bool provider_wait = panel->findChild<QLabel*>("paymasterOperatorHeadline")->text().contains("history check");
    const bool no_early_calls = sends == 0 && offer_reads == before && provider_reads == 0;
    const bool no_request = client->m_send.m_state.requestId.isEmpty() && !client->m_send.m_state.activeSendStarted.isValid();
    const bool explanation = client->m_historyStatus->text().contains("No Paymaster payment has been started");
    mode->setCurrentIndex(mode->findData(QStringLiteral("dgb")));
    const bool native_unaffected = !client->historyBlocksPreparation();
    mode->setCurrentIndex(mode->findData(QStringLiteral("paymaster")));
    if (unload_scan_model) scan_gui.walletModel.reset();
    const bool still_waiting = gui.walletModel->digiDollarHistoryRefreshInProgress() && client->historyBlocksPreparation();
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    condition.notify_all();
    holder.join();

    QVERIFY(blocked);
    QVERIFY(provider_wait);
    QVERIFY(no_early_calls);
    QVERIFY(no_request);
    QVERIFY(explanation);
    QVERIFY(native_unaffected);
    QVERIFY(still_waiting);
    QTRY_VERIFY_WITH_TIMEOUT(!gui.walletModel->digiDollarHistoryRefreshInProgress(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(client->isReady() && client->hasCurrentPaymasterOffer(), 5000);
    QVERIFY(offer_reads > before); // Fresh directory read, never automatic Send.
    QCOMPARE(provider_reads, 1);
    QCOMPARE(sends, 0);
    QVERIFY(client->m_historyStatus->isHidden());
    QCOMPARE(history_replies, unload_scan_model ? 0 : 2);
    QVERIFY(history_ok);
    QVERIFY(client->m_send.m_state.requestId.isEmpty());
}

void PaymasterWidgetTests::paymasterClientPreparationCancellation_data()
{
    QTest::addColumn<QString>("outcome");
    for (const char* outcome : {"first_quote", "between_polls", "during_poll", "lost_first_reply", "no_session", "malformed_first",
                                "lost_cancel_reply", "malformed_cancel_reply", "refused", "signed_elsewhere", "status_error", "untrusted_absence_text",
                                "malformed_status", "known_session_missing", "unlock_canceled", "wallet_switch", "privacy", "own_dgb", "approved"}) {
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
    }
}

void PaymasterWidgetTests::paymasterClientPreparationCancellation()
{
    QFETCH(QString, outcome);
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-prepare-cancel");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    auto* cancel = form.findChild<QPushButton*>("cancelPaymasterPreparation");
    auto* address = form.findChild<QLineEdit*>("addressEdit");
    auto* amount = form.findChild<QLineEdit*>("amountEdit");
    QVERIFY(cancel && address && amount);
    const QString recipient{"RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"};
    QString request_id;
    WalletModel::RpcCallback pending_send;
    WalletModel::RpcCallback pending_cancel;
    QStringList actions;
    int sends{0};
    int dialogs{0};
    bool closed{false};
    bool rpc_valid{true};
    const auto snapshot = [&] {
        auto result = closed ? PaymasterSessionView("FAILED", "none", "REJECTED") :
            outcome == "signed_elsewhere" ? PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED") :
            PaymasterSessionView("AWAITING_USER_SIGNATURE", "none", "QUOTED");
        if (closed) {
            result.pushKV("requires_attention", false);
            result.pushKV("unsigned_closed", true);
        }
        auto session = result.find_value("session");
        session.pushKV("request_id", request_id.toStdString());
        result.pushKV("session", session);
        return result;
    };
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&,
                                        QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        ++dialogs;
        return QMessageBox::Yes; // A late review must never reach this handler.
    });
    client->setPaymasterAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue& params, WalletModel::RpcCallback callback) {
        if (command == "getpaymasterclientsafetystatus") { callback(PaymasterClientSafetyStatus(), {}); return; }
        if (command == "listdigidollarsendsessions") { callback(EmptyPaymasterSessionList(), {}); return; }
        if (command == "getpaymasteroffers") { callback(PaymasterPublicOffers(), {}); return; }
        if (command == "senddigidollar") {
            ++sends;
            rpc_valid &= params[6].find_value("prepare_only").isTrue() && params[6].find_value("authorization_commitment").isNull();
            request_id = QString::fromStdString(params[6].find_value("request_id").get_str());
            pending_send = std::move(callback);
            return;
        }
        if (command != "resolvepaymastersession" || params[0].find_value("request_id").get_str() != request_id.toStdString()) {
            rpc_valid = false;
            callback({}, QStringLiteral("Unexpected RPC"));
            return;
        }
        const QString action = QString::fromStdString(params[1].get_str());
        actions.push_back(action);
        if (action == "abandon_unsigned") {
            pending_cancel = std::move(callback);
        } else if (action != "refresh") {
            rpc_valid = false;
            callback({}, QStringLiteral("Unexpected mutation"));
        } else if (outcome == "no_session" || outcome == "known_session_missing") {
            throw MissingPaymasterSessionError();
        } else if (outcome == "untrusted_absence_text") {
            callback({}, QStringLiteral("PAYMASTER_SESSION_NOT_FOUND: Paymaster session not found"));
        } else if (outcome == "status_error") {
            callback({}, QStringLiteral("Status unavailable"));
        } else if (outcome == "malformed_status") {
            callback(UniValue{UniValue::VOBJ}, {});
        } else {
            callback(snapshot(), {});
        }
    });
    form.setWalletModel(gui.walletModel.get());
    form.findChild<QRadioButton*>("feeFundingPaymaster")->setChecked(true);
    address->setText(recipient);
    amount->setText("3.25");
    form.setAvailableDigiDollarBalanceForTesting(1000);
    client->refreshPaymasterOffers();
    QVERIFY(client->hasCurrentPaymasterOffer());
    client->send(recipient, 325);
    QVERIFY(pending_send);
    QVERIFY(client->isBusy());
    QVERIFY(!cancel->isHidden());
    QVERIFY(cancel->isEnabled());
    QVERIFY(address->isReadOnly());

    const auto prepared = [&] {
        auto result = PaymasterAuthorizationResult(true, std::string(64, 'c'), "AWAITING_USER_SIGNATURE", "none");
        result.pushKV("request_id", request_id.toStdString());
        return result;
    };
    if (outcome == "own_dgb" || outcome == "approved") {
        // The control cannot turn an ordinary spend or prior approval into an
        // unsigned cancellation, even if invoked programmatically.
        if (outcome == "approved") client->m_send.m_state.authorizationCommitment = QString(64, 'c');
        else {
            UniValue params{UniValue::VARR};
            for (size_t i = 0; i < 6; ++i) params.push_back(client->m_send.m_state.activeSendParams[i]);
            auto options = client->m_send.m_state.activeSendParams[6];
            options.pushKV("fee_mode", "dgb");
            params.push_back(options);
            client->m_send.m_state.activeSendParams = params;
        }
        client->updatePaymasterFocusMode();
        QVERIFY(cancel->isHidden());
        client->requestPaymasterPreparationCancellation();
        QVERIFY(!client->m_send.m_state.preparationCancelRequested);
        QVERIFY(actions.isEmpty());
        form.setWalletModel(nullptr);
        pending_send(prepared(), {});
        QCOMPARE(dialogs, 0);
        return;
    }
    const bool between_polls = outcome == "between_polls" || outcome == "known_session_missing";
    if (between_polls || outcome == "during_poll") {
        auto result = PaymasterAuthorizationResult(false, "", "CREATED", "none");
        result.pushKV("request_id", request_id.toStdString());
        pending_send(result, {});
        QVERIFY(!client->isBusy());
        client->m_paymasterPollTimer->stop();
        QVERIFY(cancel->isEnabled());
        if (outcome == "during_poll") {
            client->pollPaymasterSession();
            QVERIFY(client->isBusy());
            QCOMPARE(sends, 2);
        }
    }
    cancel->click();
    cancel->click(); // Repeated clicks must not enqueue another mutation.
    QVERIFY(!client->m_paymasterPollTimer->isActive());
    QVERIFY(client->m_send.m_state.activeSendParams.isNull());
    QVERIFY(address->isReadOnly());
    if (!between_polls) {
        QVERIFY(actions.isEmpty()); // In particular, no premature NOT_FOUND read.
        QVERIFY(client->m_send.m_state.preparationCancelRequested);
        QVERIFY(!cancel->isEnabled());
        QVERIFY(form.findChild<QLabel*>("paymasterSessionNextStep")->text().contains("Cancellation requested"));
        if (outcome == "wallet_switch") {
            form.setWalletModel(nullptr);
            form.setWalletModel(gui.walletModel.get());
        }
        if (outcome == "privacy") form.setPrivacy(true);
        const bool failed_reply = outcome == "lost_first_reply" || outcome == "no_session";
        pending_send(outcome == "malformed_first" ? UniValue{UniValue::VOBJ} : prepared(),
                     failed_reply ? QStringLiteral("Reply lost") :
                     outcome == "unlock_canceled" ? QStringLiteral("PAYMASTER_WALLET_UNLOCK_CANCELLED") : QString{});
    }
    const int sends_at_cancel = sends;
    const QStringList actions_before_late_reply = actions;
    pending_send(prepared(), {}); // A duplicate old reply cannot resurrect review.
    QCOMPARE(actions, actions_before_late_reply);
    QCOMPARE(dialogs, 0);
    if (pending_cancel) {
        QVERIFY(address->isReadOnly());
        QVERIFY(client->isBusy());
        closed = outcome != "refused";
        pending_cancel(outcome == "malformed_cancel_reply" ? UniValue{} : snapshot(),
                       outcome == "lost_cancel_reply" || outcome == "refused" ? QStringLiteral("Cancellation reply unavailable") : QString{});
    }
    QVERIFY(rpc_valid);
    QCOMPARE(dialogs, 0);
    QCOMPARE(sends, sends_at_cancel);
    QVERIFY(!client->isBusy());
    if (outcome == "wallet_switch") {
        QVERIFY(actions.isEmpty());
        QVERIFY(client->m_send.m_state.requestId.isEmpty());
        QVERIFY(!client->m_send.m_state.preparationCancelRequested);
        return;
    }
    const bool protected_outcome = outcome == "signed_elsewhere" || outcome == "status_error" || outcome == "untrusted_absence_text" ||
        outcome == "malformed_status" || outcome == "known_session_missing" || outcome == "refused" || outcome == "privacy";
    if (protected_outcome) {
        QCOMPARE(client->m_send.m_state.requestId, request_id);
        QVERIFY(address->isReadOnly());
        QVERIFY(client->m_send.m_state.activeSendParams.isNull());
        QVERIFY(!client->m_paymasterPollTimer->isActive());
        QCOMPARE(actions.count("abandon_unsigned"), outcome == "refused" ? 1 : 0);
    } else {
        QVERIFY(client->m_send.m_state.requestId.isEmpty());
        QVERIFY(!address->isReadOnly());
        QCOMPARE(address->text(), recipient);
        QCOMPARE(amount->text(), QStringLiteral("3.25"));
        QCOMPARE(actions.count("abandon_unsigned"), outcome == "no_session" ? 0 : 1);
        const QString notice = form.findChild<QLabel*>("paymasterTransferNotice")->text();
        QVERIFY(notice.contains(outcome == "no_session" ? "No Paymaster transfer was created" : "No payment was sent"));
        if (closed) QVERIFY(notice.contains("provider may keep its offer reservation until expiry"));
    }
    pending_send(prepared(), {});
    QCOMPARE(sends, sends_at_cancel);
    QCOMPARE(dialogs, 0);
}

void PaymasterWidgetTests::paymasterPreparationClockStartsWithFirstReply()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-history-preparation-clock");
    wallet->EnsureDDWallet();
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    WalletModel::RpcCallback pending;
    QString warning;
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString& message, QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        warning = message;
        return QMessageBox::Ok;
    });
    client->setPaymasterAsyncRpcExecutorForTesting([&](const std::string& command, const UniValue&, WalletModel::RpcCallback callback) {
        if (command == "getpaymasterclientsafetystatus") callback(PaymasterClientSafetyStatus(), {});
        else if (command == "listdigidollarsendsessions") callback(EmptyPaymasterSessionList(), {});
        else if (command == "senddigidollar") pending = std::move(callback);
    });
    form.setWalletModel(gui.walletModel.get());
    client->m_send.m_state.requestId = QStringLiteral("00000000-0000-4000-8000-000000000001");
    client->executePaymasterTransfer(QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx"), 325, false);
    QVERIFY(pending);
    QVERIFY(!client->m_send.m_state.activeSendStarted.isValid());
    QVERIFY(!client->m_send.activeSendExpired());
    auto result = PaymasterAuthorizationResult(false, "", "CREATED", "none");
    result.pushKV("request_id", client->m_send.m_state.requestId.toStdString());
    pending(result, {});
    QVERIFY2(warning.isEmpty(), qPrintable(warning));
    QVERIFY(client->m_send.m_state.activeSendStarted.isValid());
    QVERIFY(!client->m_send.activeSendExpired());
    client->m_paymasterPollTimer->stop();

    bool callback_received{false};
    gui.walletModel->getDigiDollarTransactionHistoryAsync(0, 0, [&](UniValue, QString error) {
        callback_received = error.isEmpty();
    });
    QVERIFY(client->m_send.m_state.historyPausedAt >= 0);
    const QString request = client->m_send.m_state.requestId;
    client->pollPaymasterSession();
    QCOMPARE(client->m_send.m_state.requestId, request);
    QTRY_VERIFY_WITH_TIMEOUT(callback_received, 5000);
    QCOMPARE(client->m_send.m_state.historyPausedAt, qint64{-1});
    QVERIFY(!client->m_send.activeSendExpired());
    client->m_paymasterPollTimer->stop();
}

void PaymasterWidgetTests::paymasterHistoryFailureCanBeRetried()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-history-error");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    // A real initialization gap exercises the worker's error path. Persisted
    // display rows or an RPC mock must not silently count as a completed read.
    QVERIFY(!wallet->GetDDWallet());
    gui.walletModel->getDigiDollarTransactionHistoryAsync(0, 0, {});
    QTRY_VERIFY_WITH_TIMEOUT(!gui.walletModel->digiDollarHistoryRefreshInProgress(), 5000);
    QVERIFY(!gui.walletModel->digiDollarHistoryRefreshError().isEmpty());
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    int sends{0};
    int offer_reads{0};
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue&) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command == "getpaymasteroffers") { ++offer_reads; return PaymasterPublicOffers(); }
        ++sends;
        return UniValue{};
    });
    form.setWalletModel(gui.walletModel.get());
    auto* mode = form.findChild<QComboBox*>("paymasterFeeMode");
    mode->setCurrentIndex(mode->findData(QStringLiteral("paymaster")));
    const QString recipient = QStringLiteral("RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx");
    form.findChild<QLineEdit*>("addressEdit")->setText(recipient);
    form.findChild<QLineEdit*>("amountEdit")->setText("3.25");
    form.setAvailableDigiDollarBalanceForTesting(1000);
    form.show();
    QVERIFY(client->historyBlocksPreparation());
    QVERIFY(!client->isReady());
    QVERIFY(client->m_historyStatus->text().contains("could not be completed"));
    client->send(recipient, 325);
    QCOMPARE(sends, 0);
    QCOMPARE(offer_reads, 0);
    QVERIFY(client->m_send.m_state.requestId.isEmpty());
    wallet->EnsureDDWallet();
    client->refreshPaymasterOffers();
    QTRY_VERIFY_WITH_TIMEOUT(client->isReady() && client->hasCurrentPaymasterOffer(), 5000);
    QVERIFY(gui.walletModel->digiDollarHistoryRefreshError().isEmpty());
    QVERIFY(offer_reads > 0);
    QVERIFY(client->m_historyStatus->isHidden());
    QCOMPARE(sends, 0);
    QVERIFY(client->m_send.m_state.requestId.isEmpty());
}

void PaymasterWidgetTests::paymasterClientTimeoutKeepsObserving()
{
    TestChain100Setup test;
    auto loader = interfaces::MakeWalletLoader(*test.m_node.chain, *Assert(test.m_node.args));
    test.m_node.wallet_loader = loader.get();
    m_node.setContext(&test.m_node);
    auto wallet = SetupDescriptorsWallet(m_node, test, "qt-timeout-observation");
    DigiDollarMiniGUI gui(m_node);
    gui.initModelForWallet(m_node, wallet);
    DigiDollarSendWidget form(gui.platformStyle.get());
    auto* client = form.findChild<PaymasterSendWidget*>();
    QStringList actions;
    bool unavailable{false};
    auto snapshot = PaymasterSessionView("PENDING_PROVIDER", "user_psbt", "USER_SIGNED");
    UniValue session = snapshot.find_value("session");
    session.pushKV("created_at", QDateTime::currentSecsSinceEpoch() - 180);
    session.pushKV("recovery_suggested_at", QDateTime::currentSecsSinceEpoch() - 60);
    snapshot.pushKV("session", session);
    client->setPaymasterRpcExecutorForTesting([&](const std::string& command, const UniValue& params) {
        if (command == "getpaymasterclientsafetystatus") return PaymasterClientSafetyStatus();
        if (command == "listdigidollarsendsessions") return EmptyPaymasterSessionList();
        if (command != "resolvepaymastersession") throw std::runtime_error("unexpected mutation");
        actions.push_back(QString::fromStdString(params[1].get_str()));
        if (unavailable) throw std::runtime_error("temporarily unavailable");
        return snapshot;
    });
    form.setWalletModel(gui.walletModel.get());
    QVERIFY(client->updatePaymasterSessionView(snapshot));
    QVERIFY(client->m_paymasterPrimaryButton->text().contains("Prepare return"));
    // A live recovery wait expires without granting a fresh signature or retry.
    client->m_send.m_state.recoveryActive = true;
    client->m_send.m_state.activeRecoveryParams = UniValue{UniValue::VARR};
    client->m_send.m_state.activeRecoveryStarted.invalidate();
    client->pollPaymasterSession();
    QVERIFY(client->m_paymasterPollTimer->isActive());
    QVERIFY(!client->m_send.m_state.recoveryActive);
    QVERIFY(actions.isEmpty());
    client->pollPaymasterSession();
    QCOMPARE(actions, QStringList{"refresh"});
    unavailable = true;
    client->pollPaymasterSession();
    QCOMPARE(actions, QStringList({"refresh", "refresh"}));
    QVERIFY(client->m_paymasterPollTimer->isActive());
    QVERIFY(client->m_paymasterNotice->text().contains("temporarily unavailable"));
    QCOMPARE(client->m_send.m_state.artifact, QStringLiteral("user_psbt"));
    QVERIFY(!client->m_send.m_state.requestId.isEmpty());
    const auto request_id = client->m_send.view().requestId;
    const auto session_id = client->m_send.view().sessionId;
    QVERIFY(!client->m_send.view().allowedActionsKnown);
    QVERIFY(client->m_send.view().allowedActions.isEmpty());
    QCOMPARE(client->m_paymasterPrimaryAction, PaymasterSendWidget::PaymasterPrimaryAction::REFRESH);
    QVERIFY(client->m_paymasterPrimaryButton->isEnabled());
    unavailable = false;
    client->pollPaymasterSession();
    QVERIFY(client->m_send.view().allowedActionsKnown);
    QVERIFY(client->m_paymasterPrimaryButton->text().contains("Prepare return"));
    // Decode errors and a response for another request revoke the same
    // capabilities without discarding the signed session being observed.
    for (bool mismatched : {false, true}) {
        auto malformed = snapshot;
        auto malformed_session = malformed.find_value("session");
        malformed_session.pushKV(mismatched ? "request_id" : "session_state",
                                 mismatched ? "00000000-0000-4000-8000-000000000002" : "UNKNOWN_STATE");
        malformed.pushKV("session", malformed_session);
        QVERIFY(!client->updatePaymasterSessionView(malformed));
        QCOMPARE(client->m_send.view().requestId, request_id);
        QCOMPARE(client->m_send.view().sessionId, session_id);
        QCOMPARE(client->m_send.view().artifact, QStringLiteral("user_psbt"));
        QVERIFY(!client->m_send.view().allowedActionsKnown);
        QVERIFY(client->m_send.view().allowedActions.isEmpty());
        QCOMPARE(client->m_paymasterPrimaryAction, PaymasterSendWidget::PaymasterPrimaryAction::REFRESH);
        QVERIFY(client->updatePaymasterSessionView(snapshot));
        QVERIFY(client->m_send.view().allowedActionsKnown);
    }
    snapshot = PaymasterSessionView("FAILED", "user_psbt", "USER_SIGNED");
    client->pollPaymasterSession();
    QVERIFY(client->m_paymasterPollTimer->isActive());
    QCOMPARE(actions.back(), QStringLiteral("refresh"));
    QCOMPARE(client->m_send.m_state.artifact, QStringLiteral("user_psbt"));
}

void PaymasterWidgetTests::paymasterAsyncLimitsAndCoalescing()
{
    using namespace PaymasterQt;
    WorkQueue queue;
    std::vector<WorkQueue::Completion> reads, writes;
    int callbacks{0};
    const auto read = [&](const char* key) {
        queue.submit({WorkQueue::Kind::READ, true}, key,
            [&](WorkQueue::Completion complete) { reads.push_back(std::move(complete)); },
            [&](RpcReply) { ++callbacks; });
    };
    const auto mutate = [&] {
        queue.submit({WorkQueue::Kind::MUTATION, false}, {},
            [&](WorkQueue::Completion complete) { writes.push_back(std::move(complete)); },
            [&](RpcReply) { ++callbacks; });
    };
    read("status");
    read("status");
    read("finance");
    read("pool");
    mutate();
    mutate();
    read("status"); // Cannot join the snapshot preceding queued mutations.
    QCOMPARE(reads.size(), size_t{2});
    QCOMPARE(writes.size(), size_t{0});
    auto done = reads[0];
    done({});
    QCOMPARE(callbacks, 2);
    QCOMPARE(reads.size(), size_t{3});
    done({}); // A duplicate completion never releases another operation's slot.
    QCOMPARE(callbacks, 2);
    done = reads[1]; done({});
    QCOMPARE(reads.size(), size_t{3});
    QCOMPARE(writes.size(), size_t{0});
    done = reads[2]; done({});
    QCOMPARE(writes.size(), size_t{1});
    done = writes[0]; done({});
    QCOMPARE(writes.size(), size_t{2});
    QCOMPARE(reads.size(), size_t{3});
    done = writes[1]; done({});
    QCOMPARE(reads.size(), size_t{4});
    done = reads[3]; done({});
    QCOMPARE(callbacks, 7);
}

void PaymasterWidgetTests::paymasterAsyncShutdownDrainsWorkers()
{
    using namespace PaymasterQt;
    WorkQueue queue;
    std::promise<void> entered, release;
    auto released = release.get_future().share();
    std::atomic<bool> finished{false};
    bool callback{false}, queued_started{false};
    queue.submit({WorkQueue::Kind::MUTATION, false}, {}, [&](WorkQueue::Completion complete) {
        queue.run([&] {
            entered.set_value();
            released.wait();
            finished = true;
            return RpcReply{};
        }, std::move(complete));
    }, [&](RpcReply) { callback = true; });
    queue.submit({WorkQueue::Kind::MUTATION, false}, {}, [&](WorkQueue::Completion) {
        queued_started = true;
    }, {});
    entered.get_future().wait();
    std::thread unblock([&] { release.set_value(); });
    queue.stop();
    unblock.join();
    QVERIFY(finished.load());
    QCoreApplication::processEvents();
    QVERIFY(!callback);
    QVERIFY(!queued_started);
}

void PaymasterWidgetTests::paymasterAsyncPreservesStructuredErrors()
{
    using namespace PaymasterQt;
    WorkQueue queue;
    bool finished{false};
    RpcReply observed;
    queue.submit({WorkQueue::Kind::MUTATION, false}, {}, [&](WorkQueue::Completion complete) {
        queue.run([]() -> RpcReply {
            UniValue error = JSONRPCError(-4, "An operator-facing message");
            UniValue data{UniValue::VOBJ};
            data.pushKV("paymaster_code", "PAYMASTER_COMMIT_UNKNOWN");
            data.pushKV("disposition", "reconcile");
            error.pushKV("data", data);
            throw error;
        }, std::move(complete));
    }, [&](RpcReply reply) { observed = std::move(reply); finished = true; });
    QTRY_VERIFY_WITH_TIMEOUT(finished, 5000);
    QVERIFY(observed.error.failed);
    QCOMPARE(observed.error.code, -4);
    QCOMPARE(PaymasterQt::StableCode(observed.error), QStringLiteral("PAYMASTER_COMMIT_UNKNOWN"));
    QCOMPARE(PaymasterQt::Disposition(observed.error), QStringLiteral("reconcile"));
    QCOMPARE(observed.error.message, QStringLiteral("An operator-facing message"));
}

void PaymasterWidgetTests::paymasterAsyncDirectCompletionFailureIsContained()
{
    using namespace PaymasterQt;
    WorkQueue queue;
    std::atomic<int> runs{0};
    bool delivered{false};
    // A completion handed straight to run() is delivered on the GUI thread.
    // Its failure must stay inside the queue, like a queued callback's.
    queue.run([&] {
        ++runs;
        return RpcReply{};
    }, [&](RpcReply) {
        delivered = true;
        throw std::runtime_error("result callback failure");
    });
    QTRY_VERIFY_WITH_TIMEOUT(delivered, 5000);
    bool later{false};
    queue.submit({WorkQueue::Kind::MUTATION, false}, {}, [&](WorkQueue::Completion complete) {
        queue.run([] { return RpcReply{}; }, std::move(complete));
    }, [&](RpcReply) { later = true; });
    QTRY_VERIFY_WITH_TIMEOUT(later, 5000);
    QCOMPARE(runs.load(), 1);
}

void PaymasterWidgetTests::paymasterSendControllerSnapshotBinding()
{
    PaymasterQt::SendController controller;
    PaymasterQt::PaymasterSessionSnapshot snapshot;
    snapshot.authoritative = true;
    snapshot.request_id = QStringLiteral("first");
    snapshot.session_id = QString(64, '1');
    snapshot.state = QStringLiteral("AUTHORIZED");
    snapshot.artifact = QStringLiteral("user_psbt");
    snapshot.recipient = QStringLiteral("recipient");
    snapshot.requested_amount_cents = 123;
    snapshot.allowed_actions_known = true;
    snapshot.allowed_actions = QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same")};
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(controller.allows(QStringLiteral("retry_same")));
    // A restored snapshot can advertise a user action, never a live timer job.
    QCOMPARE(controller.advance({true, false}), PaymasterQt::SendController::Effect::OBSERVE);
    QString error;
    auto different = snapshot;
    different.request_id = QStringLiteral("other");
    different.requested_amount_cents = 999;
    QVERIFY(!controller.applySnapshot(different, &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(controller.m_state.amountCents, CAmount{123});
    QCOMPARE(controller.m_state.requestId, snapshot.request_id);
    different = snapshot;
    different.recipient = QStringLiteral("different recipient");
    QVERIFY(!controller.applySnapshot(different));
    snapshot.allowed_actions.clear();
    snapshot.allowed_actions_known = false;
    snapshot.artifact.clear();
    snapshot.requested_amount_cents = -1;
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(!controller.allows(QStringLiteral("retry_same")));
    QVERIFY(controller.m_state.artifact.isEmpty());
    QCOMPARE(controller.m_state.amountCents, CAmount{0});
}

void PaymasterWidgetTests::paymasterSendControllerClosureFreshness()
{
    using Controller = PaymasterQt::SendController;
    Controller controller;
    // Exercise the native encoder consumed by Qt, including sparse timestamps
    // and absent recipient/payment proof after authoritative detail pruning.
    for (const auto state : {DigiDollar::Paymaster::SessionState::CONFIRMED,
                             DigiDollar::Paymaster::SessionState::CANCELED_SAFE,
                             DigiDollar::Paymaster::SessionState::FAILED}) {
        wallet::paymaster_app::ClientRecoveryResult closed;
        closed.action = "refresh";
        closed.session.session.emplace();
        auto& persisted = closed.session.session->session;
        persisted.request_id = "550e8400-e29b-41d4-a716-446655440001";
        persisted.session_id = uint256S("aa");
        persisted.canonical_request_hash = uint256S("bb");
        persisted.state = state;
        persisted.fee_mode_requested = DigiDollar::Paymaster::FeeMode::PAYMASTER;
        persisted.fee_mode_used = DigiDollar::Paymaster::FeeMode::PAYMASTER;
        if (state == DigiDollar::Paymaster::SessionState::CONFIRMED) persisted.final_txid = uint256S("cc");
        if (state == DigiDollar::Paymaster::SessionState::CANCELED_SAFE) persisted.recovery_txid = uint256S("dd");
        closed.session.session->observation_requested = true;
        closed.view.artifact = "pruned_session";
        closed.view.allowed_actions = {"refresh", "dismiss"};
        const auto encoded = wallet::paymaster_rpc::internal::ToJSON(closed);
        QVERIFY(!encoded.find_value("session").exists("created_at"));
        PaymasterQt::PaymasterSessionSnapshot decoded;
        QString error;
        QVERIFY2(Controller::decodeSnapshot(encoded, decoded, error), qPrintable(error));
        Controller selected;
        QVERIFY(selected.restoreRequest(QString::fromStdString(persisted.request_id)));
        QVERIFY(selected.applySnapshot(decoded));
        QCOMPARE(selected.completion(encoded).kind, Controller::CompletionKind::PRUNED_CLOSED);
        QVERIFY(!selected.m_completion_verified);
        selected.observationFailed();
        QVERIFY(!selected.clearAfterClosure());
        QVERIFY(selected.applySnapshot(decoded));
        QCOMPARE(selected.completion(encoded).kind, Controller::CompletionKind::PRUNED_CLOSED);
        QVERIFY(selected.clearAfterClosure());
        QVERIFY(selected.view().requestId.isEmpty());
        for (const auto malformed : {0, 1, 2}) {
            auto invalid = closed;
            if (malformed == 0) invalid.view.artifact = "none";
            if (malformed == 1) invalid.view.allowed_actions.push_back("retry_same");
            if (malformed == 2) invalid.session.session->session.created_at = 100;
            QVERIFY(!Controller::decodeSnapshot(wallet::paymaster_rpc::internal::ToJSON(invalid), decoded, error));
        }
    }
    PaymasterQt::PaymasterSessionSnapshot snapshot;
    snapshot.request_id = QStringLiteral("completed-request");
    snapshot.session_id = QString(64, '1');
    snapshot.state = QStringLiteral("CONFIRMED");
    snapshot.transaction_id = QString(64, '2');
    snapshot.confirmation_state = QStringLiteral("payment_confirmed");
    QVERIFY(controller.applySnapshot(snapshot));
    UniValue paid{UniValue::VOBJ};
    paid.pushKV("status", "success");
    paid.pushKV("payment_confirmed", true);
    paid.pushKV("outcome", "paid");
    paid.pushKV("payment_cents", 100);
    paid.pushKV("txid", snapshot.transaction_id.toStdString());
    QCOMPARE(controller.completion(paid).kind, Controller::CompletionKind::PAYMENT);
    PaymasterQt::RpcError unavailable;
    unavailable.failed = true;
    controller.failedReply(unavailable);
    QCOMPARE(controller.view().requestId, snapshot.request_id);
    QCOMPARE(controller.view().sessionId, snapshot.session_id);
    QCOMPARE(controller.view().transactionId, snapshot.transaction_id);
    QVERIFY(!controller.view().observationAvailable);
    QVERIFY(!controller.clearAfterClosure());
    QVERIFY(controller.nextPoll(false) > 0);
    QCOMPARE(controller.completion(paid).kind, Controller::CompletionKind::NONE);
    QVERIFY(controller.applySnapshot(snapshot));
    QCOMPARE(controller.completion(paid).kind, Controller::CompletionKind::PAYMENT);
    controller.markNoticeShown();
    // A repeated valid observation still proves closure without another UI notice.
    QVERIFY(controller.applySnapshot(snapshot));
    QCOMPARE(controller.completion(paid).kind, Controller::CompletionKind::ALREADY_SHOWN);
    snapshot.state = QStringLiteral("PENDING_PROVIDER");
    snapshot.confirmation_state = QStringLiteral("unconfirmed");
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(!controller.clearAfterClosure());
    QCOMPARE(controller.completion(paid).kind, Controller::CompletionKind::NONE);
    QVERIFY(!controller.clearAfterClosure());
    snapshot.state = QStringLiteral("CONFIRMED");
    snapshot.confirmation_state = QStringLiteral("payment_confirmed");
    QVERIFY(controller.applySnapshot(snapshot));
    QCOMPARE(controller.completion(paid).kind, Controller::CompletionKind::PAYMENT);
    UniValue other = paid;
    other.pushKV("txid", std::string(64, '3'));
    QCOMPARE(controller.completion(other).kind, Controller::CompletionKind::PAYMENT_UNVERIFIED);
    QVERIFY(!controller.clearAfterClosure());
    QVERIFY(controller.applySnapshot(snapshot));
    UniValue malformed = paid;
    malformed.pushKV("payment_confirmed", false);
    malformed.pushKV("outcome", "pending");
    QCOMPARE(controller.completion(malformed).kind, Controller::CompletionKind::PAYMENT_UNVERIFIED);
    QVERIFY(!controller.clearAfterClosure());
    QCOMPARE(controller.completion(paid).kind, Controller::CompletionKind::NONE);
    QVERIFY(controller.applySnapshot(snapshot));
    QCOMPARE(controller.completion(paid).kind, Controller::CompletionKind::PAYMENT);
    QVERIFY(controller.clearAfterClosure());

    PaymasterQt::RpcError absent;
    absent.failed = true;
    absent.data = UniValue{UniValue::VOBJ};
    absent.data.pushKV("paymaster_code", "PAYMASTER_SESSION_NOT_FOUND");
    absent.data.pushKV("session_absent", true);
    QVERIFY(controller.beginTransfer(QStringLiteral("unpersisted-request"), QStringLiteral("standard")));
    QVERIFY(controller.observeAbsence(absent));
    snapshot.request_id = QStringLiteral("unpersisted-request");
    snapshot.state = QStringLiteral("INPUTS_RESERVED");
    snapshot.confirmation_state.clear();
    snapshot.transaction_id.clear();
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(!controller.clearAfterClosure());
    QVERIFY(!controller.observeAbsence(absent));

    // Absence observed before a later mutation cannot justify forgetting its
    // request after a lost response, even without another persisted snapshot.
    for (bool continuation : {false, true}) {
        Controller fresh;
        QVERIFY(fresh.beginTransfer(QStringLiteral("late-request"), QStringLiteral("standard")));
        QVERIFY(fresh.observeAbsence(absent));
        if (continuation) fresh.beginContinuation();
        else fresh.startPreparation(UniValue{UniValue::VARR});
        QVERIFY(!fresh.clearAfterClosure());
    }
}

void PaymasterWidgetTests::paymasterSendControllerClockAndEffects()
{
    using Controller = PaymasterQt::SendController;
    qint64 now{1000};
    Controller controller{[&] { return now; }};
    PaymasterQt::PaymasterSessionSnapshot snapshot;
    snapshot.request_id = QStringLiteral("live-request");
    snapshot.session_id = QString(64, '2');
    snapshot.state = QStringLiteral("INPUTS_RESERVED");
    snapshot.artifact = QStringLiteral("none");
    QVERIFY(controller.applySnapshot(snapshot));
    UniValue params{UniValue::VARR};
    for (int i = 0; i < 6; ++i) params.push_back(i);
    UniValue options{UniValue::VOBJ};
    options.pushKV("request_id", "live-request");
    options.pushKV("prepare_only", true);
    params.push_back(options);
    const auto token = controller.startPreparation(params);
    now += 300000; // A queued wallet access does not consume transport time.
    QVERIFY(!controller.activeSendExpired());
    QVERIFY(controller.receivePreparation(token, true));
    QVERIFY(!controller.receivePreparation(token, true));
    QCOMPARE(controller.advance({true, false}), Controller::Effect::CONTINUE);
    const auto operation = controller.beginPoll({true, false});
    QCOMPARE(operation.effect, Controller::Effect::CONTINUE);
    QCOMPARE(operation.params.write(), params.write());
    QVERIFY(controller.receiveContinuation(operation.token));
    QVERIFY(!controller.receiveContinuation(operation.token));
    now += 110000;
    controller.historyWaiting(true);
    QCOMPARE(controller.advance({true, true}), Controller::Effect::WAIT_HISTORY);
    now += 300000;
    QVERIFY(!controller.activeSendExpired());
    controller.historyWaiting(false);
    now += 10000;
    QCOMPARE(controller.advance({true, false}), Controller::Effect::CLOSE_UNSIGNED);
    controller.stop();
    QCOMPARE(controller.advance({true, false}), Controller::Effect::OBSERVE);
    QCOMPARE(controller.unsignedClosure(true, false).effect, Controller::ClosureEffect::OBSERVE);
    snapshot.allowed_actions_known = true;
    snapshot.allowed_actions = QStringList{QStringLiteral("refresh"), QStringLiteral("abandon_unsigned")};
    QVERIFY(controller.applySnapshot(snapshot));
    QCOMPARE(controller.unsignedClosure(true, true).effect, Controller::ClosureEffect::OBSERVE);
    const auto closure = controller.unsignedClosure(true, false);
    QCOMPARE(closure.effect, Controller::ClosureEffect::ABANDON);
    QCOMPARE(closure.params[1].get_str(), std::string{"abandon_unsigned"});
    QCOMPARE(closure.params[0].find_value("request_id").get_str(), snapshot.request_id.toStdString());
    QCOMPARE(controller.nextPoll(true), 1500);
    QCOMPARE(controller.nextPoll(false), 3000);
    for (int i = 0; i < 8; ++i) QVERIFY(controller.nextPoll(false) <= 15000);
    QCOMPARE(controller.nextPoll(false), 15000);
    snapshot.unsigned_closed = true;
    QVERIFY(controller.applySnapshot(snapshot));
    QCOMPARE(controller.nextPoll(false), 0);

    snapshot.unsigned_closed = false;
    snapshot.state = QStringLiteral("PENDING_PROVIDER");
    snapshot.artifact = QStringLiteral("user_psbt");
    snapshot.recovery_suggested_at = 1120;
    snapshot.allowed_actions = QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same")};
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(!controller.shouldSuggestRecovery(999));
    QVERIFY(!controller.shouldSuggestRecovery(1119));
    QVERIFY(controller.shouldSuggestRecovery(1120));
    QVERIFY(controller.beginRetry());
    now += 119999;
    QCOMPARE(controller.advance({true, false}), Controller::Effect::RETRY);
    now += 1;
    QCOMPARE(controller.advance({true, false}), Controller::Effect::TIMED_OUT);
    controller.beginPoll({true, false});
    QCOMPARE(controller.advance({true, false}), Controller::Effect::OBSERVE);
    snapshot.state = QStringLiteral("CONFLICTED");
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(!controller.shouldSuggestRecovery(999));
    snapshot.recovery_suggested_at = 0;
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(controller.shouldSuggestRecovery(999));
}

void PaymasterWidgetTests::paymasterSendControllerCancellationAndWalletChange()
{
    using Controller = PaymasterQt::SendController;
    Controller controller;
    PaymasterQt::PaymasterSessionSnapshot snapshot;
    snapshot.request_id = QStringLiteral("cancel-request");
    snapshot.session_id = QString(64, '3');
    snapshot.state = QStringLiteral("AWAITING_USER_SIGNATURE");
    snapshot.artifact = QStringLiteral("none");
    QVERIFY(controller.applySnapshot(snapshot));
    UniValue params{UniValue::VARR};
    for (int i = 0; i < 6; ++i) params.push_back(i);
    UniValue options{UniValue::VOBJ};
    options.pushKV("request_id", "cancel-request");
    options.pushKV("prepare_only", true);
    options.pushKV("fee_mode", "paymaster");
    params.push_back(options);
    const auto token = controller.startPreparation(params);
    QVERIFY(controller.requestCancellation());
    // A delayed exact-offer reply cannot reverse the user's cancellation.
    QVERIFY(!controller.acceptReview(QString(64, 'a'), token.wallet));
    QCOMPARE(controller.advance({true, false}), Controller::Effect::OBSERVE);
    controller.walletChanged();
    QVERIFY(!controller.accepts(token));
    QVERIFY(!controller.acceptReview(QString(64, 'a'), token.wallet));
    QCOMPARE(controller.advance({true, false}), Controller::Effect::NONE);
    QCOMPARE(controller.nextPoll(true), 0);
    QVERIFY(controller.m_state.authorizationCommitment.isEmpty());
}

void PaymasterWidgetTests::paymasterSendControllerAuthorizationAndLostReply()
{
    using Controller = PaymasterQt::SendController;
    Controller controller;
    QVERIFY(controller.beginTransfer(QStringLiteral("00000000-0000-4000-8000-000000000001"), QStringLiteral("high")));
    controller.bindInput(QStringLiteral("recipient"), 100);
    PaymasterConfirmationSelection selection;
    selection.provider_id = QString(64, '1');
    selection.offer_id = QString(64, '2');
    selection.policy_hash = QString(64, '3');
    selection.authorization_commitment = QString(64, '4');
    selection.funding_model = QStringLiteral("user_paid");
    selection.recipient = QStringLiteral("recipient");
    selection.payment_cents = 100;
    selection.service_fee_cents = 1;
    selection.user_total_cents = 101;
    selection.expires_at = 2000;
    UniValue reply{UniValue::VOBJ};
    reply.pushKV("authorization_commitment", selection.authorization_commitment.toStdString());
    reply.pushKV("authorization_required", true);
    QCOMPARE(controller.preparedReply(reply).effect, Controller::PreparedEffect::REVIEW);
    QVERIFY(controller.view().authorizationCommitment.isEmpty());
    const auto wallet = controller.replyToken().wallet;
    QVERIFY(!controller.confirmSelection(selection, wallet + 1, 1000));
    QVERIFY(!controller.confirmSelection(selection, wallet, 2000));
    QVERIFY(controller.confirmSelection(selection, wallet, 1000));
    QVERIFY(controller.acceptReview(selection.authorization_commitment, wallet));
    QVERIFY(!controller.requestCancellation());
    // A prepared reply with a different commitment invalidates the earlier
    // decision. The caller must present the exact offer again.
    reply.pushKV("authorization_commitment", std::string(64, '5'));
    QCOMPARE(controller.preparedReply(reply).effect, Controller::PreparedEffect::CHANGED_COMMITMENT);
    QVERIFY(controller.view().authorizationCommitment.isEmpty());
    QVERIFY(controller.confirmSelection(selection, wallet, 1000));
    PaymasterQt::PaymasterSessionSnapshot snapshot;
    snapshot.request_id = controller.view().requestId;
    snapshot.session_id = QString(64, '6');
    snapshot.state = QStringLiteral("AUTHORIZED");
    snapshot.artifact = QStringLiteral("user_psbt");
    snapshot.recipient = selection.recipient;
    snapshot.allowed_actions_known = true;
    snapshot.allowed_actions = QStringList{QStringLiteral("refresh"), QStringLiteral("retry_same"), QStringLiteral("cancel_to_self")};
    QVERIFY(controller.applySnapshot(snapshot));
    PaymasterQt::RpcError error{true, -4, QStringLiteral("reply lost"), UniValue{UniValue::VOBJ}};
    error.data.pushKV("disposition", "reconcile");
    const auto decision = controller.failedReply(error);
    QVERIFY(!decision.discard_uncreated_request);
    QVERIFY(!decision.allow_unsigned_cancel);
    QVERIFY(!controller.requestCancellation());
    QVERIFY(!controller.clearAfterClosure());
    QVERIFY(!controller.beginTransfer(QStringLiteral("00000000-0000-4000-8000-000000000002"), QStringLiteral("high")));
    QCOMPARE(controller.advance({true, false}), Controller::Effect::OBSERVE);
    QCOMPARE(controller.view().requestId, snapshot.request_id);
    QVERIFY(!controller.beginRetry());
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(controller.beginRetry());
    QCOMPARE(controller.advance({true, false}), Controller::Effect::RETRY);

    // A warning can run a nested event loop. Closing the Paymaster widget or
    // rebinding its wallet during it must stop the caller's continuation.
    std::unique_ptr<const PlatformStyle> style(PlatformStyle::instantiate("other"));
    DigiDollarSendWidget form(style.get());
    QPointer<PaymasterSendWidget> client = form.findChild<PaymasterSendWidget*>();
    QVERIFY(client);
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&,
        QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        client->m_send.walletChanged();
        return QMessageBox::Ok;
    });
    QVERIFY(!client->showPaymasterWarning(QStringLiteral("test"), QStringLiteral("wallet changed")));
    form.setDialogHandlerForTesting([&](QMessageBox::Icon, const QString&, const QString&,
        QMessageBox::StandardButtons, QMessageBox::StandardButton) {
        delete client.data();
        return QMessageBox::Ok;
    });
    // Exercise a production post-warning path, not only the helper.
    UniValue malformed{UniValue::VOBJ};
    malformed.pushKV("authorization_commitment", "broken");
    client->applyPreparedPaymasterReply(malformed, QStringLiteral("recipient"), 100);
    QVERIFY(client.isNull());
}

void PaymasterWidgetTests::paymasterSendControllerRecoveryReview()
{
    using Controller = PaymasterQt::SendController;
    Controller controller;
    PaymasterQt::PaymasterSessionSnapshot snapshot;
    snapshot.request_id = QStringLiteral("recovery-request");
    snapshot.session_id = QString(64, '6');
    snapshot.state = QStringLiteral("AUTHORIZED");
    snapshot.artifact = QStringLiteral("user_psbt");
    snapshot.privacy_profile = QStringLiteral("high");
    snapshot.allowed_actions_known = true;
    snapshot.allowed_actions = QStringList{QStringLiteral("refresh"), QStringLiteral("cancel_to_self")};
    QVERIFY(controller.applySnapshot(snapshot));
    QVERIFY(controller.beginRecovery(10));
    PaymasterRecoveryConfirmationSelection selection;
    selection.recovery_provider_id = QString(64, '1');
    selection.offer_id = QString(64, '2');
    selection.policy_hash = QString(64, '3');
    selection.original_commit_key = QString(64, '4');
    selection.original_template_commitment = QString(64, '5');
    selection.authorization_commitment = QString(64, '6');
    selection.privacy_profile = QStringLiteral("high");
    selection.wallet_returns = QStringList{QStringLiteral("wallet return")};
    selection.maximum_service_fee_cents = 10;
    selection.service_fee_cents = 1;
    selection.network_fee_satoshis = 100;
    selection.expires_at = 2000;
    UniValue recovery{UniValue::VOBJ};
    recovery.pushKV("expired", false);
    recovery.pushKV("phase", "request_ready");
    recovery.pushKV("expires_at", selection.expires_at);
    UniValue reply{UniValue::VOBJ};
    reply.pushKV("recovery", recovery);
    QCOMPARE(controller.recoveryReply(reply, selection, 1000).effect, Controller::RecoveryEffect::REVIEW);
    QVERIFY(controller.view().recoveryAuthorizationCommitment.isEmpty());
    const auto wallet = controller.replyToken().wallet;
    auto downgraded = selection;
    downgraded.privacy_profile = QStringLiteral("standard");
    QVERIFY(!controller.confirmRecovery(downgraded, wallet, 1000));
    QVERIFY(controller.confirmRecovery(selection, wallet, 1000));
    const auto retry = controller.startRecoveryCall(/*retry_transport=*/true);
    QVERIFY(retry[2].find_value("retry_transport").isTrue());
    QCOMPARE(retry[2].find_value("recovery_authorization_commitment").get_str(), std::string(64, '6'));
    QVERIFY(controller.view().activeRecoveryParams[2].find_value("retry_transport").isNull());
    QCOMPARE(controller.view().activeRecoveryParams[2].find_value("recovery_authorization_commitment").get_str(), std::string(64, '6'));
    QCOMPARE(controller.recoveryReply(reply, selection, 1000).effect, Controller::RecoveryEffect::REJECTED);
    recovery.pushKV("authorization_accepted", true);
    recovery.pushKV("phase", "user_signed");
    reply.pushKV("recovery", recovery);
    QCOMPARE(controller.recoveryReply(reply, selection, 1000).effect, Controller::RecoveryEffect::POLL);
    QCOMPARE(controller.recoveryReply(reply, selection, 2000).effect, Controller::RecoveryEffect::POLL);
    QVERIFY(controller.view().recoveryActive);
    recovery.pushKV("expired", true);
    reply.pushKV("recovery", recovery);
    QCOMPARE(controller.recoveryReply(reply, selection, 2000).effect, Controller::RecoveryEffect::INVALID_EXPIRY);
    recovery.pushKV("phase", "response_validated");
    reply.pushKV("recovery", recovery);
    QCOMPARE(controller.recoveryReply(reply, selection, 2000).effect, Controller::RecoveryEffect::EXPIRED);
    QVERIFY(!controller.view().recoveryActive);
    QVERIFY(controller.view().activeRecoveryParams.isNull());
    QVERIFY(controller.view().recoveryAuthorizationCommitment.isEmpty());
    QCOMPARE(controller.advance({true, false}), Controller::Effect::OBSERVE);
    QVERIFY(controller.nextPoll(true) > 0);
}

void PaymasterWidgetTests::paymasterSignedRecoverySurvivesQuoteExpiry()
{
    using namespace DigiDollar::Paymaster;
    using Controller = PaymasterQt::SendController;
    const int64_t now = QDateTime::currentSecsSinceEpoch();
    wallet::paymaster_app::ClientRecoveryResult native;
    native.action = "refresh";
    wallet::paymaster_app::SessionSnapshot session;
    session.session.request_id = "00000000-0000-4000-8000-000000000001";
    session.session.session_id = uint256S(std::string(64, '1'));
    session.session.state = SessionState::PENDING_PROVIDER;
    session.session.fee_mode_requested = FeeMode::PAYMASTER;
    session.session.fee_mode_used = FeeMode::PAYMASTER;
    session.session.created_at = now - 120;
    native.session.session = session;
    native.session.to_address = "RD3HXjF4ibdKEAHNwmv4AnwHWKsb2PgXsiMN5mtm5ao3XJmKLATx";
    native.view.artifact = "alternative_recovery";
    native.view.allowed_actions = {"refresh", "cancel_to_self"};
    native.view.requires_attention = true;
    AlternativeRecoveryRecord recovery;
    recovery.capacity_request.expires_at = now - 60;
    recovery.recovery_response.expires_at = now - 60;
    recovery.recovery_authorization.authorization_commitment = uint256S(std::string(64, '6'));
    recovery.accepted_recovery_authorization_commitment = recovery.recovery_authorization.authorization_commitment;
    recovery.recovery_authorization_accepted_at = now - 90;
    Controller controller;
    PaymasterRecoveryConfirmationSelection selection;
    selection.expires_at = now - 60;
    selection.authorization_commitment = QString(64, '6');
    for (const auto phase : {AlternativeRecoveryPhase::USER_SIGNED, AlternativeRecoveryPhase::FINAL_COMMITTED}) {
        recovery.phase = phase;
        recovery.expired = false; // Core retains signed authority beyond the quote deadline.
        native.view.recovery = recovery;
        const auto result = wallet::paymaster_rpc::internal::ToJSON(native);
        PaymasterQt::PaymasterSessionSnapshot snapshot;
        QString error;
        QVERIFY2(Controller::decodeSnapshot(result, snapshot, error), qPrintable(error));
        QVERIFY(snapshot.recovery_signed);
        QVERIFY(snapshot.allowed_actions.contains(QStringLiteral("cancel_to_self")));
        QVERIFY(controller.applySnapshot(snapshot));
        QVERIFY(controller.view().recoverySigned);
        QCOMPARE(controller.recoveryReply(result, selection, now).effect, Controller::RecoveryEffect::POLL);
        QVERIFY(controller.view().recoveryAuthorizationCommitment.isEmpty());
        QVERIFY(!controller.view().recoveryActive);
        QVERIFY(!controller.confirmRecovery(selection, controller.replyToken().wallet, now));
        recovery.expired = true; // A signed artifact cannot be locally expired.
        native.view.recovery = recovery;
        PaymasterQt::PaymasterSessionSnapshot invalid;
        QVERIFY(!Controller::decodeSnapshot(wallet::paymaster_rpc::internal::ToJSON(native), invalid, error));
    }
    for (const auto phase : {AlternativeRecoveryPhase::CAPACITY_PENDING, AlternativeRecoveryPhase::REQUEST_READY,
                            AlternativeRecoveryPhase::RESPONSE_VALIDATED}) {
        recovery.phase = phase;
        recovery.expired = true;
        native.view.recovery = recovery;
        const auto result = wallet::paymaster_rpc::internal::ToJSON(native);
        PaymasterQt::PaymasterSessionSnapshot snapshot;
        QString error;
        QVERIFY2(Controller::decodeSnapshot(result, snapshot, error), qPrintable(error));
        QVERIFY(!snapshot.recovery_signed);
        QVERIFY(!snapshot.allowed_actions.contains(QStringLiteral("cancel_to_self")));
        QVERIFY(controller.applySnapshot(snapshot));
        QVERIFY(!controller.view().recoverySigned);
        QCOMPARE(controller.recoveryReply(result, selection, now).effect, Controller::RecoveryEffect::EXPIRED);
    }
}

void PaymasterWidgetTests::paymasterSendFailureDecisions()
{
    using namespace PaymasterQt;
    RpcError error{true, -4, QStringLiteral("PAYMASTER_SELECTED_OFFER_UNAVAILABLE"), {}};
    auto decision = SendController::failure(error, false, true);
    QVERIFY(decision.invalidate_review);
    QVERIFY(!decision.discard_uncreated_request);
    QVERIFY(!decision.allow_unsigned_cancel);
    error.data = UniValue{UniValue::VOBJ};
    error.data.pushKV("disposition", "retry_before_execution");
    QVERIFY(!SendController::failure(error, false, true).discard_uncreated_request);
    error.data.pushKV("session_absent", true);
    QVERIFY(SendController::failure(error, false, true).discard_uncreated_request);
    QVERIFY(!SendController::failure(error, true, true).discard_uncreated_request);
    error.message = QStringLiteral("A translated or arbitrary diagnostic");
    QVERIFY(SendController::failure(error, false, true).discard_uncreated_request);
    error.data.pushKV("disposition", "user_decision");
    QVERIFY(SendController::failure(error, true, true).allow_unsigned_cancel);
    QVERIFY(!SendController::failure(error, true, false).allow_unsigned_cancel);
    error.data.pushKV("disposition", "unknown_future_value");
    QVERIFY(!SendController::failure(error, false, true).discard_uncreated_request);
    QVERIFY(!SendController::failure(error, false, true).allow_unsigned_cancel);
    error.data.pushKV("disposition", "reconcile");
    error.data.pushKV("paymaster_code", "PAYMASTER_PROXY_OR_ENDPOINT_UNREACHABLE");
    QVERIFY(SendController::failure(error, true, true).allow_unsigned_cancel);
    QVERIFY(!SendController::failure(error, true, false).allow_unsigned_cancel);
    error.data.pushKV("paymaster_code", "PAYMASTER_SESSION_DATABASE_READ");
    QVERIFY(!SendController::failure(error, true, true).allow_unsigned_cancel);
    error.message = QStringLiteral("PAYMASTER_DIRECT_CONNECTION_FAILED");
    error.data = UniValue{UniValue::VOBJ};
    QVERIFY(!SendController::failure(error, true, true).allow_unsigned_cancel);
}
