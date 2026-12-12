// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.

#include <paymaster/setup.h>

#include <consensus/amount.h>
#include <paymaster/provider.h>
#include <util/strencodings.h>

#include <algorithm>
#include <set>
#include <stdexcept>

namespace DigiDollar::Paymaster {

std::string SetupFormatNumber(int64_t value, int decimals)
{
    if (value < 0 || decimals < 0 || decimals > 8) throw std::runtime_error("Invalid setup amount");
    auto result = std::to_string(value);
    if (decimals) {
        if (result.size() <= size_t(decimals)) result.insert(0, size_t(decimals) + 1 - result.size(), '0');
        result.insert(result.size() - decimals, 1, '.');
    }
    return result;
}

std::string OperatorWorkPhase(const UniValue& provider)
{
    const auto& activity = provider.find_value("pool").find_value("activity");
    if (activity.isNull()) return "idle"; // Additive field; retain older snapshots.
    if (!activity.isObject()) throw std::runtime_error("PAYMASTER_ACTIVITY_STATUS_INCOMPLETE");
    const auto count = [&](const char* key) {
        const auto& value = activity.find_value(key);
        if (!value.isNum() || value.getInt<int64_t>() < 0)
            throw std::runtime_error("PAYMASTER_ACTIVITY_STATUS_INCOMPLETE");
        return value.getInt<int64_t>();
    };
    const auto payments = count("active_payments");
    const auto capacity = count("capacity_requests");
    const auto reserved = count("reserved_outputs");
    const auto confirmations = count("pending_confirmations");
    if (payments > 0) return "payment";
    if (capacity > 0 || reserved > 0) return "capacity";
    if (confirmations > 0) return "confirmation";
    return "idle";
}

UniValue OperatorDiagnostics(const UniValue& provider, int64_t unlocked_until, int64_t now)
{
    UniValue result{UniValue::VARR};
    std::set<std::string> seen;
    const auto add = [&](const std::string& code, const std::string& state, const std::string& area, const std::string& action) {
        if (!seen.insert(code).second) return;
        UniValue item{UniValue::VOBJ};
        item.pushKV("code", code);
        item.pushKV("state", state);
        item.pushKV("severity", state == "error" ? "error" : state == "ready" || state == "waiting" ? "info" :
                                                                                                      "warning");
        item.pushKV("area", area);
        item.pushKV("action", action);
        result.push_back(item);
    };
    const UniValue& errors = provider.find_value("readiness_errors");
    const std::string work_phase = OperatorWorkPhase(provider);
    bool temporary_capacity = provider.find_value("running").isTrue() && work_phase != "idle";
    for (const char* asset : {"admission_dgb", "operational_dgb", "admission_carriers", "operational_carriers"}) {
        const auto& missing = provider.find_value("liquidity").find_value(asset).find_value("missing");
        temporary_capacity &= missing.isNum() && missing.getInt<int64_t>() == 0;
    }
    if (!errors.isArray()) {
        add("PAYMASTER_STATUS_INCOMPLETE", "unknown", "service", "refresh");
        return result;
    }
    // A finite setup can wait while a provider is already running. Its durable
    // step diagnostic is more useful than the generic missing-slot symptom.
    bool preparation_pending{false};
    const auto& preparation = provider.find_value("preparation");
    if (preparation.isArray()) {
        for (const auto& step : preparation.getValues()) {
            const auto& state = step.find_value("state");
            const auto& error = step.find_value("error");
            if (state.isStr() && (state.get_str() == "complete" || state.get_str() == "cancelled")) continue;
            preparation_pending = true;
            if (!state.isStr() || !error.isStr() ||
                (state.get_str() != "pending_creation" && state.get_str() != "pending_confirmation" && state.get_str() != "conflict")) {
                add("PAYMASTER_POOL_PREPARATION_STATUS_UNKNOWN", "error", "liquidity", "inspect_error");
                continue;
            }
            const std::string code = error.get_str().substr(0, error.get_str().find(':'));
            if (state.get_str() == "conflict")
                add("PAYMASTER_POOL_TRANSACTION_CONFLICT", "error", "liquidity", "inspect_error");
            else if (code == "PAYMASTER_WALLET_LOCKED")
                add(code, "action_required", "wallet", "unlock");
            else if (code == "PAYMASTER_PROVIDER_DISABLED")
                add(code, "action_required", "service", "enable");
            else if (code == "PAYMASTER_POOL_WAITING_CONFIRMATION" || (code.empty() && state.get_str() == "pending_confirmation"))
                add("PAYMASTER_POOL_WAITING_CONFIRMATION", "waiting", "liquidity", "wait");
            else if (code == "PAYMASTER_POOL_WAITING_DGB" || code == "PAYMASTER_POOL_WAITING_FUNDS" ||
                     code == "PAYMASTER_POOL_FEE_LIMIT" || code == "PAYMASTER_POOL_POLICY_CHANGED")
                add(code, "action_required", "liquidity", "review_liquidity");
            else if (code.empty())
                add("PAYMASTER_POOL_PREPARATION_PENDING", "waiting", "liquidity", "wait");
            else
                add(code, "error", "liquidity", "inspect_error");
        }
    }
    for (const auto& error : errors.getValues()) {
        const std::string code = error.get_str();
        if (code == "PAYMASTER_WALLET_LOCKED")
            add(code, "action_required", "wallet", "unlock");
        else if (code == "PAYMASTER_NODE_NOT_READY" || code == "PAYMASTER_REQUIRES_READY_TXINDEX" || code == "PAYMASTER_DIGIDOLLAR_NOT_ACTIVE" ||
                 code == "PAYMASTER_PROVIDER_SYNCING" || code == "PAYMASTER_TXINDEX_NOT_READY" || code == "PAYMASTER_HISTORY_SCAN_PENDING")
            add(code, "waiting", "node", "wait");
        else if (code == "PAYMASTER_OPERATIONAL_SLOT_MISSING" && temporary_capacity)
            add(code, "waiting", work_phase == "confirmation" ? "liquidity" : "payments", "wait");
        else if (code == "PAYMASTER_PROVIDER_NOT_ENABLED")
            add(code, "action_required", "service", "enable");
        else if (code.find("LISTENER") != std::string::npos || code.find("ENDPOINT") != std::string::npos || code.find("INBOUND_CAPACITY") != std::string::npos || code.find("REQUIRES_") != std::string::npos || code == "PAYMASTER_DISABLED" || code == "PAYMASTER_MESSAGE_CAPTURE_ENABLED")
            add(code, "action_required", "connection", "configure_node");
        else if (code.find("CONFIRMATION") != std::string::npos)
            add(code, "waiting", "liquidity", "wait");
        else if (code.find("LIMIT_EXHAUSTED") != std::string::npos)
            add(code, "action_required", "budgets", "review_budget");
        else if (code.find("POOL") != std::string::npos || code.find("ADMISSION_") != std::string::npos || code.find("OPERATIONAL_SLOT") != std::string::npos || code.find("LIQUIDITY") != std::string::npos)
            add(code, "action_required", "liquidity", "review_liquidity");
        else if (code.find("NOT_FOUND") != std::string::npos || code.find("POLICY_NOT_") != std::string::npos)
            add(code, "action_required", "configuration", "setup");
        else
            add(code, "error", "service", "inspect_error");
    }
    if (provider.find_value("budget_errors").isArray())
        for (const auto& error : provider.find_value("budget_errors").getValues())
            add(error.get_str(), "action_required", "budgets", "review_budget");
    if (provider.find_value("maintenance_budget_exhausted").isTrue()) add("PAYMASTER_MAINTENANCE_BUDGET_EXHAUSTED", "action_required", "budgets", "review_budget");
    if (unlocked_until > now && unlocked_until - now <= 300) add("PAYMASTER_WALLET_LOCKING_SOON", "action_required", "wallet", "review_unlock");
    if (provider.find_value("backup_status").find_value("required").isTrue()) add("PAYMASTER_BACKUP_REQUIRED", "action_required", "backup", "backup_wallet");
    const auto& service_error = provider.find_value("last_service_error");
    if (service_error.isStr() && !service_error.get_str().empty()) {
        if (service_error.get_str() == "PAYMASTER_POOL_PREPARATION_PENDING") {
            if (!preparation_pending) add(service_error.get_str(), "action_required", "liquidity", "review_liquidity");
        } else if (provider.find_value("service_state").isStr() && provider.find_value("service_state").get_str() != "error" &&
                  (service_error.get_str() == "PAYMASTER_PROVIDER_SYNCING" ||
                   service_error.get_str() == "PAYMASTER_HISTORY_SCAN_PENDING" ||
                   service_error.get_str() == "PAYMASTER_REQUIRES_READY_TXINDEX" ||
                   service_error.get_str() == "PAYMASTER_TXINDEX_NOT_READY" ||
                   service_error.get_str() == "PAYMASTER_NODE_NOT_READY")) {
            add(service_error.get_str(), "waiting", "node", "wait");
        } else if (service_error.get_str() == "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING" &&
                   provider.find_value("running").isTrue() &&
                   provider.find_value("service_state").isStr() &&
                   provider.find_value("service_state").get_str() != "error") {
            // This scheduler reason also covers capacity reserved by an ongoing
            // payment. It does not imply a failure or a broadcast refill.
            if (!provider.find_value("ready").isTrue() || work_phase != "idle")
                add(service_error.get_str(), "waiting", work_phase == "payment" || work_phase == "capacity" ? "payments" : "liquidity", "wait");
        } else if (service_error.get_str() == "PAYMASTER_PROVIDER_DRAIN_ONLY") {
            add(service_error.get_str(), "waiting", "service", "wait");
        } else if (service_error.get_str() == "PAYMASTER_SAFETY_LIMIT_EXHAUSTED" ||
                   service_error.get_str() == "PAYMASTER_MAINTENANCE_APPROVAL_REQUIRED" ||
                   service_error.get_str() == "PAYMASTER_MAINTENANCE_LIMIT_EXHAUSTED") {
            add(service_error.get_str(), "action_required", "budgets", "review_budget");
        } else if (service_error.get_str() == "PAYMASTER_AUTOMATIC_REPLENISHMENT_DISABLED" ||
                   service_error.get_str() == "PAYMASTER_POOL_WAITING_DGB" ||
                   service_error.get_str() == "PAYMASTER_POOL_WAITING_FUNDS" ||
                   service_error.get_str() == "PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE" ||
                   service_error.get_str() == "PAYMASTER_MAINTENANCE_FEE_EXCEEDED") {
            add(service_error.get_str(), "action_required", "liquidity", "review_liquidity");
        } else {
            add(service_error.get_str(), "error", "service", "inspect_error");
        }
    }
    if (provider.find_value("service_state").isStr() && provider.find_value("service_state").get_str() == "drain_only" &&
        (!service_error.isStr() || service_error.get_str().empty()))
        add("PAYMASTER_PROVIDER_DRAIN_ONLY", "waiting", "service", "wait");
    if (provider.find_value("service_state").isStr() && provider.find_value("service_state").get_str() == "error")
        add("PAYMASTER_PROVIDER_SERVICE_FAULT", "error", "service", "inspect_error");
    if (provider.find_value("running").isTrue() && work_phase != "idle")
        add(work_phase == "confirmation" ? "PAYMASTER_RESERVE_CONFIRMATION_PENDING" : "PAYMASTER_PAYMENT_IN_PROGRESS",
            "waiting", work_phase == "confirmation" ? "liquidity" : "payments", "wait");
    if (errors.empty() && !preparation_pending) add("PAYMASTER_LOCAL_READY", "ready", "service", provider.find_value("running").isTrue() ? "none" : "start");
    add("PAYMASTER_EXTERNAL_REACHABILITY_UNKNOWN", "unknown", "connection", "check_external");
    auto items = result.getValues();
    const auto priority = [](const UniValue& item) {
        const auto action = item.find_value("action").get_str();
        if (action == "inspect_error" || action == "configure_node") return 0;
        if (action == "setup") return 1;
        if ((action == "wait" && item.find_value("area").get_str() != "payments") || action == "unlock" || action == "review_unlock") return 2;
        if (action == "wait") return 3;
        if (action == "review_liquidity" || action == "review_budget") return 3;
        if (action == "enable" || action == "start") return 4;
        if (action == "check_external") return 9;
        return 5;
    };
    std::stable_sort(items.begin(), items.end(), [&](const UniValue& a, const UniValue& b) { return priority(a) < priority(b); });
    result = UniValue{UniValue::VARR};
    for (const auto& item : items)
        result.push_back(item);
    return result;
}
std::string DescribeSetupFunding(const UniValue& preparation, bool regtest)
{
    if (!preparation.isArray()) return "Current reserve-funding amounts are unavailable. Refresh operator status; missing data does not mean zero funding is needed.";
    const auto amount = [](const UniValue& step, const char* key, bool dgb) -> std::optional<int64_t> {
        const auto& value = step.find_value(key);
        int64_t number{0};
        if (!value.isNum() || !ParseInt64(value.getValStr(), &number) || number < 0 || (dgb && !MoneyRange(number))) return std::nullopt;
        return number;
    };
    std::string result;
    bool uncreated{false};
    for (const auto& step : preparation.getValues()) {
        const auto& state = step.find_value("state");
        if (!state.isStr() || state.get_str() == "complete" || state.get_str() == "cancelled") continue;
        const auto& asset = step.find_value("asset");
        const bool dd = asset.isStr() && asset.get_str() == "dd_carrier";
        const bool dgb = asset.isStr() && asset.get_str() == "dgb";
        if (!result.empty()) result += "\n";
        result += dd ? "DigiDollar reserve: " : dgb ? "DGB reserve: " : "Reserve preparation: ";
        if (state.get_str() == "pending_confirmation") {
            const auto have = amount(step, "confirmations", false);
            const auto need = amount(step, "required_confirmations", false);
            result += "Saved transaction awaiting confirmation";
            if (have && need && *need > 0) result += " (" + std::to_string(*have) + "/" + std::to_string(*need) + ")";
            result += ". No new funding approval is needed.";
            if (regtest) result += " On Regtest, mine a block to confirm it.";
            continue;
        }
        if (state.get_str() != "pending_creation" || !step.find_value("txid").isNull()) {
            result += "Review the saved transaction/task in operator status before authorizing a replacement.";
            continue;
        }
        uncreated = true;
        const auto required = amount(step, dd ? "required_output_cents" : "required_output_satoshis", !dd);
        const auto available = amount(step, dd ? "confirmed_available_cents" : "confirmed_available_satoshis", !dd);
        const auto missing = amount(step, dd ? "capital_shortfall_cents" : "capital_shortfall_satoshis", !dd);
        if ((!dd && !dgb) || !required || !available || !missing || *missing != std::max<int64_t>(0, *required - *available)) {
            result += "Current funding amounts are unavailable. Refresh operator status and check usable DD/DGB funds; no transaction has been created.";
            continue;
        }
        const auto format = [dd](int64_t value) { return SetupFormatNumber(value, dd ? 2 : 8) + (dd ? " DD" : " DGB"); };
        result += "Required capital: " + format(*required) + "; confirmed available: " + format(*available) + "; missing capital: " + format(*missing) + ".";
        auto pending = dd ? amount(step, "pending_cents", false) : std::nullopt;
        if (dgb) {
            const auto total = amount(step, "available_including_unconfirmed_satoshis", true);
            if (total && *total >= *available) pending = *total - *available;
        }
        if (pending && *pending > 0) {
            result += " Awaiting confirmation: " + format(*pending) + ".";
            if (regtest) result += " On Regtest, mine a block to confirm incoming transactions.";
        }
        if (*missing > 0) {
            result += pending && *pending >= *missing
                ? " Incoming funds may cover the capital after confirmation; Core rechecks eligibility."
                : " Receive the missing capital in this wallet, or cancel uncreated preparation and review a smaller target.";
        } else {
            result += " Capital is covered; Core still checks fee funding and usable inputs on its next attempt.";
        }
        if (dd) {
            const auto fees = amount(step, "confirmed_available_satoshis", true);
            if (fees) result += " Confirmed DGB available for network fees: " + SetupFormatNumber(*fees, 8) + " DGB.";
        }
        result += " Network fees require additional DGB.";
        const auto ceiling = amount(step, "maximum_fee_satoshis", true);
        if (ceiling) result += " Approved setup fee ceiling: " + SetupFormatNumber(*ceiling, 8) + " DGB (not an estimate).";
        result += " No transaction has been created for this step.";
    }
    if (uncreated) result += "\nAvailable funds exclude protected reserves and are shared across pending steps; do not add the available amounts together. "
                            "Finite approved preparation continues when the provider configuration is enabled and the wallet is unlocked and synchronized. Recurring auto-refill is not required.";
    return result;
}
SetupProgress InspectSetupProgress(const UniValue& snapshot, bool require_running)
{
    SetupProgress result;
    const auto& provider = snapshot.find_value("provider");
    const auto& operations = provider.find_value("active_operations");
    const auto& diagnostics = snapshot.find_value("diagnostics");
    const auto& service = provider.find_value("service_state");
    for (const auto* key : {"enabled", "wallet_locked", "ready", "pool_ready", "running"}) {
        if (!provider.find_value(key).isBool()) throw std::runtime_error("PAYMASTER_SETUP_STATUS_INCOMPLETE");
    }
    if (!operations.isArray() || !diagnostics.isArray() || !service.isStr()) throw std::runtime_error("PAYMASTER_SETUP_STATUS_INCOMPLETE");
    const std::set<std::string> known_states{"stopped", "active", "manual", "waiting_for_unlock", "waiting_for_readiness", "waiting_for_maintenance_approval", "replenishing_liquidity", "waiting_for_liquidity_confirmation", "drain_only", "error"};
    if (!known_states.count(service.get_str())) return {false, false, true, "Unknown provider service state; inspect diagnostics before continuing."};
    result.needs_unlock = provider.find_value("wallet_locked").isTrue();
    if (!provider.find_value("enabled").isTrue()) return {false, false, true, "Provider configuration is disabled. Explicitly enable it before continuing."};
    if (service.get_str() == "error") return {false, false, true, "Provider operation requires diagnostic review."};
    bool waiting_funds{false};
    bool waiting_confirmation{false};
    int64_t confirmed{0}, required{0};
    for (const auto& step : operations.getValues()) {
        const auto state = step.find_value("state").get_str();
        const auto error = step.find_value("error").get_str();
        const auto code = error.substr(0, error.find(':'));
        if (state != "pending_creation" && state != "pending_confirmation") return {false, false, true, "Setup requires review: " + state + " " + error};
        // The journal can still contain the last locked/disabled observation
        // until the next scheduler pass after explicit unlock/enable.
        if (code == "PAYMASTER_POOL_WAITING_FUNDS" || code == "PAYMASTER_POOL_WAITING_DGB") waiting_funds = true;
        else if (code == "PAYMASTER_POOL_FEE_LIMIT") return {false, false, true, "The approved setup fee ceiling is insufficient. Review the funding preview and explicitly approve any changed limit; setup has not completed."};
        else if (code == "PAYMASTER_POOL_POLICY_CHANGED") return {false, false, true, "The provider policy changed. Review the saved setup before authorizing further preparation."};
        else if (!code.empty() && code != "PAYMASTER_POOL_WAITING_CONFIRMATION" &&
                 code != "PAYMASTER_WALLET_LOCKED" && code != "PAYMASTER_PROVIDER_DISABLED") return {false, false, true, "Setup requires review: " + error + ". Spending limits were not changed."};
        if (state == "pending_confirmation") {
            waiting_confirmation = true;
            const auto have = step.find_value("confirmations").getInt<int64_t>();
            const auto need = step.find_value("required_confirmations").getInt<int64_t>();
            if (have < 0 || need < 1 || need > 1000000 || required > 1000000 - need) throw std::runtime_error("PAYMASTER_SETUP_CONFIRMATIONS_INVALID");
            confirmed += std::min(have, need);
            required += need;
        }
    }
    for (const auto& diagnostic : diagnostics.getValues()) {
        const auto action = diagnostic.find_value("action").get_str();
        const auto code = diagnostic.find_value("code").get_str();
        if (action == "enable" && code == "PAYMASTER_PROVIDER_DISABLED" && !operations.empty()) continue;
        if (action == "inspect_error" || action == "configure_node" || action == "review_budget" || action == "setup" || action == "enable" ||
            (action == "review_liquidity" && operations.empty() && !provider.find_value("pool_ready").isTrue())) {
            return {false, false, true, "Action required: " + code + ". Review this requirement; setup has not completed."};
        }
    }
    result.complete = !result.needs_unlock && provider.find_value("ready").isTrue() &&
        provider.find_value("pool_ready").isTrue() && operations.empty() &&
        (!require_running || (provider.find_value("running").isTrue() && (service.get_str() == "active" || service.get_str() == "manual")));
    if (result.complete) result.message = require_running ? "Setup complete: provider is running and locally ready." : "Funding complete: reserves are confirmed and the provider is locally ready.";
    else if (result.needs_unlock) result.message = "Waiting for wallet unlock. Approved setup remains saved.";
    else if (waiting_funds) result.message = "Waiting for usable incoming DGB/DD funding. Confirmed funds are required; Core retries automatically within the approved limits.";
    else if (waiting_confirmation) result.message = "Waiting for reserve confirmations: " + std::to_string(confirmed) + "/" + std::to_string(required) + ". Continuation is automatic.";
    else if (!operations.empty()) result.message = "Core is creating the approved reserves or waiting for funding inputs to confirm. Continuation is automatic.";
    else result.message = "Waiting for node readiness and the requested provider start. No new spending approval is issued.";
    return result;
}
std::string OperatorAmount(int64_t satoshis)
{
    if (satoshis < 0) throw std::runtime_error("PAYMASTER_STATUS_INVALID_AMOUNT");
    const auto fraction = std::to_string(satoshis % 100000000);
    return std::to_string(satoshis / 100000000) + "." + std::string(8 - fraction.size(), '0') + fraction;
}
int64_t OperatorRemaining(int64_t limit, int64_t spent, int64_t reserved)
{
    if (limit < 0 || spent < 0 || reserved < 0) throw std::runtime_error("PAYMASTER_STATUS_INVALID_AMOUNT");
    return std::max<int64_t>(0, std::max<int64_t>(0, limit - spent) - reserved);
}
UniValue OperatorBudgets(const UniValue& snapshot)
{
    UniValue rows{UniValue::VARR};
    const auto add = [&](const std::string& name, const UniValue& usage, const UniValue& limits, bool refill) {
        const int64_t reserved = usage.find_value(refill ? "maintenance_fee_reserved_satoshis" : "reserved_network_fee_satoshis").getInt<int64_t>();
        UniValue row{UniValue::VOBJ};
        row.pushKV("name", name);
        row.pushKV("reserved", reserved);
        row.pushKV("approved", refill ? limits.find_value("paid_maintenance_approved").isTrue() : limits.find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>() > 0);
        row.pushKV("transaction_limit", limits.find_value(refill ? "maximum_maintenance_fee_per_transaction_satoshis" : "maximum_network_fee_per_transaction_satoshis"));
        for (const auto& period : {std::string{"hour"}, std::string{"day"}}) {
            const auto limit = limits.find_value((refill ? "maximum_maintenance_fee_per_" : "maximum_network_fee_per_") + period + "_satoshis").getInt<int64_t>();
            const auto spent = usage.find_value((refill ? "maintenance_fee_spent_last_" : "spent_network_fee_last_") + period + "_satoshis").getInt<int64_t>();
            row.pushKV(period + "_limit", limit);
            row.pushKV(period + "_spent", spent);
            row.pushKV(period + "_remaining", OperatorRemaining(limit, spent, reserved));
        }
        rows.push_back(row);
    };
    const auto& safety = snapshot.find_value("safety");
    if (safety.find_value("configured").isTrue())
        for (const auto& name : {"user_paid", "public_sponsored", "restricted_sponsored"})
            add(name, safety.find_value(name), safety.find_value("policy").find_value(name), false);
    const auto& liquidity = snapshot.find_value("provider").find_value("liquidity");
    add("refill", liquidity, liquidity.find_value("policy"), true);
    return rows;
}
bool UsesRestrictedSponsorshipBudget(const UniValue& policy)
{
    const auto& scope = policy.find_value("sponsorship_scope");
    return scope.isStr() && (scope.get_str() == "restricted" || scope.get_str() == "merchant_voucher");
}

UniValue OperatorFeeLimitConflicts(const UniValue& policy, const UniValue& safety)
{
    UniValue conflicts{UniValue::VARR};
    const auto& models = policy.find_value("funding_models");
    const auto& ceiling = policy.find_value("maximum_network_fee_dgb_satoshis");
    if (!models.isArray() || !ceiling.isNum() || !safety.isObject()) return conflicts;
    int64_t offer_fee{0};
    if (!ParseInt64(ceiling.getValStr(), &offer_fee) || offer_fee <= 0 || !MoneyRange(offer_fee)) return conflicts;
    std::string fee_error;
    const auto network_fee = GetProviderNetworkFee(DGBSatoshis{offer_fee}, fee_error);
    const auto offers = [&](const char* name) {
        return std::any_of(models.getValues().begin(), models.getValues().end(),
                           [name](const UniValue& model) { return model.isStr() && model.get_str() == name; });
    };
    const auto& scope = policy.find_value("sponsorship_scope");
    for (const auto* model : {"user_paid", "public_sponsored", "restricted_sponsored"}) {
        const auto& limit = safety.find_value(model).find_value("maximum_network_fee_per_transaction_satoshis");
        if (!limit.isNum()) continue;
        int64_t payment_fee{0};
        if (!ParseInt64(limit.getValStr(), &payment_fee) || !MoneyRange(payment_fee)) continue;
        const bool offered = std::string{model} == "user_paid" ? offers("user_paid") :
            offers("sponsored") && (std::string{model} == "public_sponsored"
                ? scope.isStr() && scope.get_str() == "public"
                : UsesRestrictedSponsorshipBudget(policy));
        // Inactive smaller budgets do not restrict the current offer. Larger
        // stored limits still violate Core's policy validation during edits.
        const bool above_cap = payment_fee > offer_fee;
        if (!above_cap && (!offered || (network_fee && payment_fee >= network_fee->value))) continue;
        UniValue conflict{UniValue::VOBJ};
        conflict.pushKV("code", "PAYMASTER_OFFER_FEE_LIMIT_MISMATCH");
        conflict.pushKV("model", model);
        conflict.pushKV("offered", offered);
        conflict.pushKV("offer_fee_ceiling_satoshis", offer_fee);
        conflict.pushKV("payment_fee_limit_satoshis", payment_fee);
        conflict.pushKV("reason", above_cap ? "payment_fee_limit_above_cap" :
            network_fee ? "payment_fee_limit_too_low" : "offer_fee_cap_too_low");
        conflicts.push_back(conflict);
    }
    return conflicts;
}

std::string DescribeOperatorFeeLimitConflicts(const UniValue& conflicts)
{
    std::string result;
    for (const auto& conflict : conflicts.getValues()) {
        const auto offer = conflict.find_value("offer_fee_ceiling_satoshis").getInt<int64_t>();
        const auto limit = conflict.find_value("payment_fee_limit_satoshis").getInt<int64_t>();
        result += "Configuration conflict (" + conflict.find_value("model").get_str() + "): offer network-fee ceiling " +
            OperatorAmount(offer) + " DGB; per-payment safety limit " + OperatorAmount(limit) + " DGB. ";
        const auto reason = conflict.find_value("reason").get_str();
        result += reason == "offer_fee_cap_too_low" ? "The offer ceiling is below the executable transaction fee. " :
            reason == "payment_fee_limit_too_low" ? "The per-payment limit is below the executable transaction fee. " :
            "Core requires the per-payment limit not to exceed the offer ceiling, including stored inactive limits. ";
        result += "Review offer and spending limits; waiting for a rolling budget does not resolve this mismatch. No limits were changed.\n";
    }
    return result;
}

std::string OperatorSummary(const UniValue& snapshot)
{
    if (!snapshot.find_value("schema_version").isNum() || snapshot.find_value("schema_version").getInt<int>() != 1) throw std::runtime_error("PAYMASTER_STATUS_VERSION_UNKNOWN");
    const auto& provider = snapshot.find_value("provider");
    std::string result = "Network: " + snapshot.find_value("network").get_str() + "\nWallet: " + snapshot.find_value("wallet").write();
    const auto& diagnostics = snapshot.find_value("diagnostics");
    const auto conflicts = OperatorFeeLimitConflicts(provider.find_value("policy"), snapshot.find_value("safety").find_value("policy"));
    if (!conflicts.empty()) result += "\n" + DescribeOperatorFeeLimitConflicts(conflicts);
    const auto explain = [&conflicts](const UniValue& diagnostic) -> std::string {
        const auto action = diagnostic.find_value("action").get_str();
        if (action == "configure_node") return "Run -paymastersetup and review node configuration and routing";
        if (action == "setup") return "Continue -paymastersetup in this wallet";
        if (action == "wait" && diagnostic.find_value("area").get_str() == "service")
            return "New requests are paused; Core automatically rechecks readiness within the saved limits";
        if (action == "wait") return diagnostic.find_value("area").get_str() == "payments"
            ? "Wait for the current payment or capacity reservation; review Activity"
            : "Wait for synchronization, activation or confirmation";
        if (action == "unlock" || action == "review_unlock") return "Review wallet-wide unlock with -paymastersetup (unlock)";
        if (action == "start" || action == "enable") return "Review the saved policy, then use -paymastersetup (resume)";
        if (action == "review_liquidity") return "Review confirmed funds and pool preparation in -paymastersetup";
        if (action == "review_budget") return conflicts.empty() ? "Wait for rolling budget capacity or explicitly review finite limits" :
            "Correct the offer/payment fee-limit configuration conflict; waiting for rolling capacity is insufficient";
        if (action == "backup_wallet") return "Create a full-wallet backup with -paymastersetup (backup)";
        if (action == "check_external") return "Run checkpaymasterendpoint from your own independent node";
        if (action == "none") return "Operation is locally ready";
        return "Inspect the diagnostic; do not treat unknown status as success";
    };
    if (!diagnostics.empty()) result += "\nNext action: " + explain(diagnostics[0]) + " (" + diagnostics[0].find_value("code").get_str() + ")";
    result += "\nService: " + provider.find_value("service_state").get_str();
    result += "\nPayment work: " + OperatorWorkPhase(provider);
    result += "\nLocal ready: " + provider.find_value("ready").write();
    const auto& transport = provider.find_value("transport");
    result += "\nConnection: local listener=" + transport.find_value("listener_ready").write() + "; outgoing=" + transport.find_value("outbound_in_use").write() + "/" + transport.find_value("outbound_limit").write() + "; incoming=" + transport.find_value("inbound_in_use").write() + "/" + transport.find_value("inbound_limit").write() + "; queued=" + transport.find_value("queued").write();
    const auto& liquidity = provider.find_value("liquidity");
    result += "\nLiquidity: " + liquidity.find_value("maintenance_state").get_str();
    for (const auto& asset : {"admission_dgb", "operational_dgb", "admission_carriers", "operational_carriers"}) {
        const auto& counts = liquidity.find_value(asset);
        result += "\n  " + std::string(asset) + ": available=" + counts.find_value("ready").write() + ", reserved=" + counts.find_value("reserved").write() + ", pending=" + counts.find_value("pending").write() + ", missing=" + counts.find_value("missing").write();
    }
    const auto budgets = OperatorBudgets(snapshot);
    for (const auto& budget : budgets.getValues()) {
        result += "\nBudget " + budget.find_value("name").get_str() + " (DGB): approved=" + budget.find_value("approved").write();
        for (const auto& field : {"transaction_limit", "reserved", "hour_spent", "hour_limit", "hour_remaining", "day_spent", "day_limit", "day_remaining"})
            result += "; " + std::string{field} + "=" + OperatorAmount(budget.find_value(field).getInt<int64_t>());
    }
    result += "\nOpen work: " + provider.find_value("service_queue").write();
    result += "\n" + DescribeSetupFunding(provider.find_value("preparation"), snapshot.find_value("network").isStr() && snapshot.find_value("network").get_str() == "regtest");
    if (provider.find_value("preparation").isArray()) result += "\nApproved setup steps (technical): " + provider.find_value("preparation").write();
    result += "\nWallet locked: " + provider.find_value("wallet_locked").write();
    result += snapshot.find_value("unlocked_until").isNum() && snapshot.find_value("unlocked_until").getInt<int64_t>() == -1
        ? "\nOperating unlock: until manual lock, wallet unload or node restart (wallet-wide)."
        : "\nUnlock deadline (epoch seconds, 0=no timed unlock): " + snapshot.find_value("unlocked_until").write();
    result += "\nFull-wallet backup reminder: " + provider.find_value("backup_status").find_value("required").write();
    for (const auto& item : diagnostics.getValues())
        result += "\n" + item.find_value("state").get_str() + ": " + item.find_value("code").get_str() + " -> " + explain(item);
    return result + "\nExternal reachability and payment operation are not established by local readiness.\n";
}

} // namespace DigiDollar::Paymaster
