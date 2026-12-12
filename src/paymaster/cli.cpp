// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#include <paymaster/cli.h>
#include <paymaster/directory.h>
#include <paymaster/provider.h>
#include <paymaster/setup.h>
#include <paymaster/types.h>

#include <common/args.h>
#include <consensus/amount.h>
#include <compat/stdin.h>
#include <support/cleanse.h>
#include <tinyformat.h>
#include <util/strencodings.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace DigiDollar::Paymaster {
UniValue SetupSelectLiquidity(std::istream& input, std::ostream& output, const UniValue& current, bool user_paid)
{
    const auto selection = SetupSelect(input, output, "Payment reserve target", {
        {"keep", "Keep current targets and refill fee limits", "Retain saved or proposed values; individual settings can be reviewed next."},
        {"small", "Small - reserves for 1 payment", "Propose one complete payment reserve and finite refill fee limits."},
        {"standard", "Standard - reserves for 3 payments", "Propose three complete payment reserves and finite refill fee limits."},
        {"large", "Large - reserves for 6 payments", "Propose six complete payment reserves and finite refill fee limits."}}, "keep");
    if (selection == "keep") return current;
    auto result = SetupLiquidityPreset(user_paid, selection == "small" ? 1 : selection == "standard" ? 3 : 6);
    // Selecting capacity is neither a new automation choice nor a fee approval.
    for (const auto* key : {"automatic_replenishment", "paid_maintenance_approved"}) result.pushKV(key, current.find_value(key));
    output << "This changes the proposal only. Existing usable reserves count toward the target. "
              "Lowering it does not release excess reserves. Individual slots are always funded in full.\n";
    return result;
}
SetupChoices SetupCliDefaults(const UniValue& snapshot)
{
    CheckSetupContext(snapshot, snapshot);
    const auto& provider = snapshot.find_value("provider");
    const bool existing = provider.find_value("settings_present").isTrue();
    SetupChoices result;
    result.enabled = existing ? provider.find_value("enabled").get_bool() : true;
    result.operation_mode = existing ? provider.find_value("operation_mode").get_str() : "automatic";
    result.autostart = existing ? provider.find_value("autostart").get_bool() : true;
    if (provider.find_value("display_name").isStr()) result.display_name = provider.find_value("display_name").get_str();
    const auto retain = [](UniValue& proposed, const UniValue& saved) {
        if (!saved.isObject()) return;
        for (const auto& key : proposed.getKeys()) {
            if (saved.find_value(key).isNull()) throw std::runtime_error("PAYMASTER_SETUP_STATUS_INCOMPLETE");
            proposed.pushKV(key, saved.find_value(key));
        }
    };
    result.policy = SetupDefaultPolicy();
    retain(result.policy, provider.find_value("policy"));
    RetainSetupNetworkFeeMode(result.policy, provider.find_value("policy"));
    bool paid{false}, sponsored{false};
    for (const auto& model : result.policy.find_value("funding_models").getValues()) {
        paid |= model.get_str() == "user_paid";
        sponsored |= model.get_str() == "sponsored";
    }
    result.safety = SetupDefaultSafety(result.policy.find_value("maximum_network_fee_dgb_satoshis").getInt<int64_t>(), paid, sponsored, UsesRestrictedSponsorshipBudget(result.policy));
    retain(result.safety, snapshot.find_value("safety").find_value("policy"));
    result.liquidity = SetupDefaultLiquidity(paid);
    const auto& liquidity = provider.find_value("liquidity");
    if (liquidity.find_value("policy_configured").isTrue()) {
        retain(result.liquidity, liquidity.find_value("policy"));
    } else if (!existing) {
        // Recommendations are only proposals until the complete review is
        // approved. Do not silently enable refill on an existing provider.
        result.liquidity.pushKV("automatic_replenishment", true);
        result.liquidity.pushKV("paid_maintenance_approved", true);
    }
    const auto& preparation = provider.find_value("preparation");
    result.pool.pushKV("maximum_fee_satoshis", existing || (preparation.isArray() && !preparation.empty()) ? SetupFundingFee(snapshot) : 50000000);
    for (const auto& names : {std::pair{"admission_dgb_slots", "target_admission_dgb"}, {"operational_dgb_slots", "target_operational_dgb"}, {"admission_carrier_slots", "target_admission_carriers"}, {"operational_carrier_slots", "target_operational_carriers"}})
        result.pool.pushKV(names.first, result.liquidity.find_value(names.second));
    return result;
}

const std::vector<SetupField>& SetupFields()
{
    static const std::vector<SetupField> fields{
        {"fee_rate_bps", "Customer service fee", "Your DD income as a share of the payment. 0.50 means 0.50%, rounded up to whole DD cents per payment. Choose in steps of 0.10%. It does not guarantee that DD income covers DGB costs.", "%", 2, 0, MAX_RATE_BPS, 10},
        {"maximum_user_paid_service_fee_cents", "Maximum user-paid service fee", "Maximum DD service fee charged on one user-paid transfer. Enter 0 for no fee cap.", "DD", 2, 0, MAX_DD_OUTPUT_CENTS},
        {"min_amount_cents", "Smallest accepted payment", "Payments below this DD amount are declined. The protocol minimum is 1.00 DD.", "DD", 2, 100, MAX_DD_OUTPUT_CENTS},
        {"max_amount_cents", "Largest accepted payment", "Payments above this DD amount are declined. Must be at least the smallest payment.", "DD", 2, 100, MAX_DD_OUTPUT_CENTS},
        {"quote_ttl", "Offer lifetime", "Time for a customer to review and accept an offer. 60 seconds gives the maximum supported review time.", "seconds", 0, 1, 60},
        {"maximum_network_fee_dgb_satoshis", "Advertised network-fee ceiling", "Upper DGB fee advertised for one customer payment. This is a ceiling, not a fixed charge. Actual spending must also fit the limits below.", "DGB", 8, 1, MAX_MONEY},
        {"maximum_network_fee_per_transaction_satoshis", "Maximum fee per payment", "For an offered model, cover the executable transaction fee within the advertised ceiling. A limit above the ceiling is invalid. Zero disables an unused model.", "DGB", 8, 0, MAX_MONEY},
        {"maximum_reserved_network_fee_satoshis", "Maximum reserved payment budget", "Budget held for accepted offers at the same time; it is not a confirmed expense. Must cover at least one payment fee ceiling.", "DGB", 8, 0, MAX_MONEY},
        {"maximum_network_fee_per_hour_satoshis", "Payment fees per rolling hour", "Total DGB fee allowance in any rolling 60 minutes. At the limit, new payments wait or are declined; the limit never increases itself.", "DGB", 8, 0, MAX_MONEY},
        {"maximum_network_fee_per_day_satoshis", "Payment fees per rolling day", "Total DGB fee allowance in any rolling 24 hours, not a midnight reset. Must be at least the hourly limit.", "DGB", 8, 0, MAX_MONEY},
        {"maximum_completed_per_hour", "Successful payments per rolling hour", "Additional count limit, independent of fee spending. Must be positive for an enabled payment model.", "payments", 0, 0, UINT32_MAX},
        {"maximum_completed_per_day", "Successful payments per rolling day", "Additional rolling 24-hour count limit. Must be at least the hourly count.", "payments", 0, 0, UINT32_MAX},
        {"maximum_active_quotes_total", "Simultaneous customer offers", "Limits accepted offers that can hold payment capacity. Keep the default unless you need more concurrent customers.", "offers", 0, 1, 8192},
        {"maximum_active_quotes_per_netgroup", "Offers per customer network group", "Limits one network group's share of offers. Must not exceed the total offer limit.", "offers", 0, 1, 8192},
        {"maximum_active_quotes_per_recipient", "Offers per recipient", "Limits simultaneous offers paying the same recipient. Must not exceed the total offer limit.", "offers", 0, 1, 8192},
        {"maximum_quote_requests_per_netgroup_per_minute", "Offer requests per network group per minute", "Rate limit against repeated requests. Raising it can increase provider workload.", "requests", 0, 1, 8192},
        {"target_admission_dgb", "DGB capacity-check reserves", "Separate outputs used to prove capacity before accepting payments. Keep 3 for a small provider; these funds remain wallet-owned.", "reserves", 0, REQUIRED_ADMISSION_SLOTS, MAX_PROVIDER_POOL_TARGET_SLOTS},
        {"target_operational_dgb", "DGB payment reserves", "Prepared DGB outputs for actual payments. Start with 1; more can support additional concurrent payments but tie up more capital.", "reserves", 0, 1, MAX_PROVIDER_POOL_TARGET_SLOTS},
        {"target_admission_carriers", "DD capacity-check reserves", "Needed for customer-paid service fees. Use at least 3 with customer-paid offers; sponsored-only providers can use 0.", "reserves", 0, 0, MAX_PROVIDER_POOL_TARGET_SLOTS},
        {"target_operational_carriers", "DD payment reserves", "DD reserves to receive service fees. With customer-paid offers, match the DGB payment count for complete payment capacity. Sponsored-only providers can use 0.", "reserves", 0, 0, MAX_PROVIDER_POOL_TARGET_SLOTS},
        {"maximum_maintenance_fee_per_transaction_satoshis", "Maximum fee per refill transaction", "DGB ceiling for rebuilding reserves when confirmed change cannot be reused. This is separate from customer-payment fees.", "DGB", 8, 0, MAX_MONEY},
        {"maximum_maintenance_fee_per_hour_satoshis", "Refill fees per rolling hour", "Maximum DGB for automatic reserve maintenance over 60 minutes. Must cover the per-transaction ceiling when paid refill is enabled.", "DGB", 8, 0, MAX_MONEY},
        {"maximum_maintenance_fee_per_day_satoshis", "Refill fees per rolling day", "Maximum DGB for automatic maintenance over 24 hours. This allowance is additional to the customer-payment budget.", "DGB", 8, 0, MAX_MONEY},
        {"maximum_fee_satoshis", "Maximum fee per setup transaction", "One-time ceiling for creating initial or missing reserves. 0.50 DGB is the new-provider proposal, not a fee estimate. Core stops if it is insufficient; an increase needs your review.", "DGB", 8, 1, MAX_MONEY / 2},
        {"unlock_seconds", "Wallet unlock duration", "Timed access stops new signing when it expires. Continuous access is recommended for uninterrupted operation until manual lock or node restart.", "seconds", 0, 60, 86400},
    };
    return fields;
}

std::string SetupPrompt(std::istream& input, std::ostream& output, const std::string& label, const std::string& current)
{
    output << label << (current.empty() ? "" : " [" + current + "]") << ": " << std::flush;
    std::string line;
    if (!std::getline(input, line)) throw std::runtime_error("Setup closed. Earlier approved steps remain saved; no pending question was approved.");
    line = TrimString(line);
    return line.empty() ? current : line;
}
std::string SetupSelect(std::istream& input, std::ostream& output, const std::string& label, const std::vector<SetupMenuItem>& items, const std::string& current)
{
    if (items.empty() || (!current.empty() && std::none_of(items.begin(), items.end(), [&](const auto& item) { return item.value == current; }))) throw std::runtime_error("Invalid setup menu default");
    for (;;) {
        output << '\n' << label << '\n';
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& item = items[i];
            output << "  " << i + 1 << ") " << item.title << (item.value == current ? " [selected]" : "") << "\n     " << item.explanation << '\n';
        }
        const auto answer = ToLower(SetupPrompt(input, output, current.empty()
            ? "Choose a number or name; an explicit choice is required (? repeats help)"
            : "Choose a number or name; Enter keeps the selection (? repeats help)", current));
        for (size_t i = 0; i < items.size(); ++i)
            if (answer == items[i].value || answer == std::to_string(i + 1)) return items[i].value;
        if (answer != "?") output << "Please choose one of the listed options. Your earlier choices are retained.\n";
    }
}
bool SetupConfirm(std::istream& input, std::ostream& output, const std::string& label)
{
    for (;;) {
        const auto answer = ToLower(SetupPrompt(input, output, label + " (type yes to approve; Enter declines)", "no"));
        if (answer == "yes") return true;
        if (answer == "no") return false;
        output << "Type yes to approve or no to decline. Nothing has been approved by this answer.\n";
    }
}
int64_t SetupReadNumber(std::istream& input, std::ostream& output, const SetupField& field, int64_t current)
{
    for (;;) {
        output << field.explanation << '\n';
        auto answer = SetupPrompt(input, output, field.title + " (" + field.unit + ")", SetupFormatNumber(current, field.decimals));
        if (answer == "?") continue;
        // Accept either decimal separator, but never guess thousands grouping.
        if (answer.find('.') == std::string::npos && std::count(answer.begin(), answer.end(), ',') == 1) std::replace(answer.begin(), answer.end(), ',', '.');
        // Parse the full int64 range exactly. ParseFixedPoint is limited to
        // 10^18-1 subunits, below DigiByte's MAX_MONEY of 2.1 * 10^18.
        const auto point = answer.find('.');
        const auto whole = answer.substr(0, point);
        auto fraction = point == std::string::npos ? std::string{} : answer.substr(point + 1);
        while (!fraction.empty() && fraction.back() == '0') fraction.pop_back();
        const bool plain = !whole.empty() && whole.find_first_not_of("0123456789") == std::string::npos &&
            fraction.find_first_not_of("0123456789") == std::string::npos && fraction.size() <= size_t(field.decimals);
        uint64_t parsed{0};
        if (plain) {
            fraction.append(size_t(field.decimals) - fraction.size(), '0');
            if (ParseUInt64(whole + fraction, &parsed) && parsed <= uint64_t(field.maximum) && parsed >= uint64_t(field.minimum) && parsed % field.increment == 0)
                return int64_t(parsed);
        }
        output << "Enter " << SetupFormatNumber(field.minimum, field.decimals) << " to " << SetupFormatNumber(field.maximum, field.decimals)
               << ' ' << field.unit << " in steps of " << SetupFormatNumber(field.increment, field.decimals) << ". Use no thousands separators. Please try again.\n";
    }
}

SetupWalletOpenResult OpenSetupWallet(std::istream& input, std::ostream& output,
    const std::string& wallet, const CliRpc& rpc)
{
    const UniValue empty{UniValue::VARR};
    const auto loaded = [&] {
        const auto wallets = rpc("listwallets", empty, std::nullopt);
        if (!wallets.isArray()) throw std::runtime_error("Invalid loaded-wallet inventory; wallet was not opened");
        bool found{false};
        for (const auto& item : wallets.getValues()) {
            if (!item.isStr()) throw std::runtime_error("Invalid loaded-wallet name; wallet was not opened");
            found |= item.get_str() == wallet;
        }
        return found;
    };
    if (loaded()) return SetupWalletOpenResult::LOADED;
    const auto directory = rpc("listwalletdir", empty, std::nullopt);
    const auto& wallets = directory.find_value("wallets");
    if (!directory.isObject() || !wallets.isArray()) throw std::runtime_error("Wallet directory unavailable; creation was not authorized");
    bool exists{false};
    for (const auto& item : wallets.getValues()) {
        if (!item.isObject() || !item.find_value("name").isStr()) throw std::runtime_error("Invalid wallet directory entry; creation was not authorized");
        exists |= item.find_value("name").get_str() == wallet;
    }
    if (!exists) return SetupWalletOpenResult::MISSING;
    output << "Existing unloaded wallet: " << wallet << '\n'
           << "Loading restores its saved wallet state and may activate previously enabled provider autostart.\n";
    if (!SetupConfirm(input, output, "Load exactly this existing wallet before reviewing provider status?")) return SetupWalletOpenResult::CANCELLED;
    if (loaded()) return SetupWalletOpenResult::LOADED;
    UniValue params{UniValue::VARR};
    params.push_back(wallet);
    std::string failure;
    try {
        rpc("loadwallet", params, std::nullopt);
    } catch (const std::exception& error) {
        failure = error.what();
    }
    // A lost reply does not authorize another load or a new wallet. The same
    // selected name must be observed through the node's loaded-wallet API.
    if (!loaded()) throw std::runtime_error("Wallet load was not confirmed; inspect node wallet status before retrying. " + failure);
    return SetupWalletOpenResult::LOADED;
}

bool RunBackupAdoption(std::istream& input, std::ostream& output, const std::string& wallet, const UniValue& snapshot, const CliRpc& rpc)
{
    const UniValue empty{UniValue::VARR};
    const auto params = [](const UniValue& value) { UniValue result{UniValue::VARR}; result.push_back(value); return result; };
    const auto current = [&] {
        auto result = rpc("getpaymasteroperatorinfo", empty, wallet);
        CheckSetupContext(snapshot, result);
        return result;
    };
    auto state = current();
    if (SetupRecoveryIssue(state.find_value("provider")) != "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED")
        throw std::runtime_error("This wallet cannot enter backup adoption. Inspect its current restoration/checkpoint status; do not reset the checkpoint.");
    const auto stopped = [](const UniValue& value) {
        const auto& provider = value.find_value("provider");
        return provider.find_value("enabled").isFalse() && provider.find_value("running").isFalse() && provider.find_value("autostart").isFalse();
    };
    if (!stopped(state)) {
        if (!SetupConfirm(input, output, "Stop the provider and autostart persistently before reviewing adoption? Reserves stay prepared")) return false;
        current();
        UniValue options{UniValue::VOBJ};
        options.pushKV("persistent", true);
        options.pushKV("pause_setup", true);
        rpc("stoppaymaster", params(options), wallet);
        state = current();
        if (!stopped(state)) throw std::runtime_error("Provider stop was not confirmed; adoption was not attempted.");
    }
    const auto preview = rpc("adoptpaymasterbackup", empty, wallet);
    const auto hex = [](const UniValue& value) {
        return value.isStr() && value.get_str().size() == 64 && std::all_of(value.get_str().begin(), value.get_str().end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    };
    if (!preview.isObject() || !preview.find_value("executed").isFalse() || !preview.find_value("provider_stopped").isTrue() ||
        !hex(preview.find_value("plan_id")) || !hex(preview.find_value("provider_id")) ||
        preview.find_value("provider_id").write() != state.find_value("provider").find_value("provider_id").write() ||
        !preview.find_value("network_fee_satoshis").isNum() || preview.find_value("network_fee_satoshis").getInt<int64_t>() != 0)
        throw std::runtime_error("Incomplete backup-adoption review; no adoption was authorized.");
    for (const auto* key : {"pool_entries", "dgb_satoshis", "dd_cents"})
        if (!preview.find_value(key).isNum() || preview.find_value(key).getInt<int64_t>() < 0)
            throw std::runtime_error("Invalid backup-adoption amounts; no adoption was authorized.");
    output << "Provider: " << preview.find_value("provider_id").get_str()
           << "\nRetain " << OperatorAmount(preview.find_value("dgb_satoshis").getInt<int64_t>()) << " DGB and "
           << SetupFormatNumber(preview.find_value("dd_cents").getInt<int64_t>(), 2) << " DD in "
           << preview.find_value("pool_entries").getInt<int64_t>() << " reserves. No transaction or network fee is created.\n"
           << "Identity, policies, spent budgets and history remain. The provider stays stopped; starting is a separate decision.\n"
           << "Only a current checkpoint preserved independently of this wallet can establish freshness. Restoring an old wallet and its old checkpoint together cannot do so.\n";
    if (!SetupConfirm(input, output, "Confirm independently preserved current checkpoint, sole use of this provider identity, and adoption of exactly this wallet")) return false;
    state = current();
    if (!stopped(state) || SetupRecoveryIssue(state.find_value("provider")) != "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED")
        throw std::runtime_error("Provider recovery state changed; review again before adopting.");
    UniValue options{UniValue::VOBJ};
    options.pushKV("execute", true);
    options.pushKV("independent_checkpoint", true);
    options.pushKV("plan_id", preview.find_value("plan_id"));
    try {
        const auto result = rpc("adoptpaymasterbackup", params(options), wallet);
        if (!result.find_value("executed").isTrue() || !result.find_value("provider_stopped").isTrue()) throw std::runtime_error("Unexpected adoption result");
        for (const auto* key : {"plan_id", "provider_id", "pool_entries", "dgb_satoshis", "dd_cents", "network_fee_satoshis"})
            if (!SetupMatches(preview.find_value(key), result.find_value(key))) throw std::runtime_error("Adoption result differs from review");
        state = current();
        if (!stopped(state) || !SetupRecoveryIssue(state.find_value("provider")).empty()) throw std::runtime_error("Adopted state was not confirmed");
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string{"Adoption could not be confirmed. Inspect current provider status; do not retry automatically. "} + error.what());
    }
    output << "Current backup adopted. Older copies sharing this checkpoint are blocked. Review settings and create a new full-wallet backup before separately starting.\n";
    return true;
}

namespace {
class OperatorCli
{
    const ArgsManager& m_args;
    const std::string& m_rpc_host;
    const CliRpc& m_rpc;

    UniValue OperatorCall(const std::string& method, const UniValue& params, const std::optional<std::string>& wallet)
    {
        return m_rpc(method, params, wallet);
    }
    UniValue OperatorParams(std::initializer_list<UniValue> values)
    {
        UniValue result{UniValue::VARR};
        for (const auto& value : values)
            result.push_back(value);
        return result;
    }
    std::string OperatorPrompt(const std::string& label, const std::string& current = {})
    {
        return SetupPrompt(std::cin, std::cout, label, current);
    }
    bool OperatorConfirm(const std::string& label)
    {
        return SetupConfirm(std::cin, std::cout, label);
    }
    std::string OperatorSelect(const std::string& label, const std::vector<SetupMenuItem>& items, const std::string& current)
    {
        return SetupSelect(std::cin, std::cout, label, items, current);
    }
    bool OperatorSetting(const std::string& label, bool current, const std::string& enabled, const std::string& disabled)
    {
        return OperatorSelect(label, {{"yes", "Yes", enabled}, {"no", "No", disabled}}, current ? "yes" : "no") == "yes";
    }
    void OperatorStep(int step, const std::string& title)
    {
        std::cout << "\n[" << step << "/7] " << title << "\n" << std::string(64, '-') << '\n';
    }
    void OperatorFields(UniValue& values, bool edit, const std::set<std::string>& skip = {})
    {
        for (const auto& field : SetupFields()) {
            if (skip.count(field.key) || !values.find_value(field.key).isNum()) continue;
            const auto value = values.find_value(field.key).getInt<int64_t>();
            if (edit) values.pushKV(field.key, SetupReadNumber(std::cin, std::cout, field, value));
            else std::cout << "  " << field.title << ": " << SetupFormatNumber(value, field.decimals) << ' ' << field.unit << '\n';
        }
    }
    bool OperatorCustomize(const std::string& title)
    {
        return OperatorSelect(title, {{"keep", "Use the displayed values", "Keep these values for the final review."},
                                      {"custom", "Customize", "Change each value with an explanation of its effect."}}, "keep") == "custom";
    }
    bool OperatorAllowsModel(const UniValue& policy, const std::string& model)
    {
        const auto& models = policy.find_value("funding_models");
        return std::any_of(models.getValues().begin(), models.getValues().end(), [&](const UniValue& value) { return value.get_str() == model; });
    }
    std::vector<std::pair<std::string, std::string>> OperatorBudgetModels(const UniValue& policy)
    {
        std::vector<std::pair<std::string, std::string>> result;
        if (OperatorAllowsModel(policy, "user_paid")) result.emplace_back("user_paid", "Customer-paid payments");
        if (OperatorAllowsModel(policy, "sponsored")) {
            const bool restricted = UsesRestrictedSponsorshipBudget(policy);
            result.emplace_back(restricted ? "restricted_sponsored" : "public_sponsored", restricted ? "Restricted sponsored payments" : "Public sponsored payments");
        }
        return result;
    }
    std::vector<std::pair<std::string, std::string>> OperatorStoredBudgetModels(const UniValue& policy, const UniValue& safety)
    {
        auto models = OperatorBudgetModels(policy);
        for (const auto& model : {std::pair<std::string, std::string>{"user_paid", "Customer-paid"}, {"public_sponsored", "Public sponsored"}, {"restricted_sponsored", "Restricted sponsored"}}) {
            if (std::any_of(models.begin(), models.end(), [&](const auto& active) { return active.first == model.first; })) continue;
            if (safety.find_value(model.first).find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>() > 0)
                models.emplace_back(model.first, model.second + " (inactive saved limits)");
        }
        return models;
    }
    void OperatorShowOffer(UniValue& policy)
    {
        std::cout << "Payment model:";
        for (const auto& model : OperatorBudgetModels(policy)) std::cout << ' ' << model.second;
        std::cout << '\n';
        OperatorFields(policy, false);
        if (policy.find_value("estimate_network_fee").isTrue()) std::cout << "Network fee estimation remains enabled.\n";
    }
    void OperatorShowSafety(const UniValue& policy, const UniValue& safety)
    {
        for (const auto& model : OperatorStoredBudgetModels(policy, safety)) {
            std::cout << model.second << " - DGB spending limits\n";
            auto limits = safety.find_value(model.first);
            OperatorFields(limits, false);
        }
    }
    std::string OperatorStepName(const std::string& method)
    {
        if (method == "stoppaymaster") return "Pause the existing provider for configuration";
        if (method == "createpaymasteridentity") return "Create the provider identity in this wallet";
        if (method == "setpaymasterpolicy") return "Save the customer offer";
        if (method == "setpaymastersafetypolicy") return "Save the reviewed payment limits";
        if (method == "setpaymasterliquiditypolicy") return "Save reserve targets and refill limits";
        if (method == "preparepaymasterpool") return "Prepare the reviewed operating capital";
        if (method == "setpaymasterruntimesettings") return "Save processing mode and autostart";
        if (method == "setpaymasterenabled") return "Save provider enablement";
        return method;
    }
    std::string OperatorSecret(const std::string& label)
    {
        const auto host = m_rpc_host;
        if (host != "127.0.0.1" && host != "::1" && host != "[::1]") throw std::runtime_error("Interactive wallet secrets require numeric loopback RPC or a separately configured local tunnel.");
        NO_STDIN_ECHO();
        std::cout << label << ": " << std::flush;
        std::string value;
        if (!std::getline(std::cin, value)) throw std::runtime_error("Passphrase entry cancelled");
        std::cout << '\n';
        return value;
    }
    void OperatorUnlock(const std::string& wallet, int64_t seconds, bool until_shutdown = false, const UniValue* context = nullptr)
    {
        if (until_shutdown ? seconds != 0 : (seconds < 60 || seconds > 86400)) throw std::runtime_error("Choose an unlock duration between 60 and 86400 seconds, or continuous operation");
        auto pass = OperatorSecret("Wallet passphrase (wallet-wide unlock; never saved)");
        auto params = OperatorParams({UniValue{pass}, UniValue{seconds}});
        if (until_shutdown) params.push_back(true);
        try {
            if (context) CheckSetupContext(*context, OperatorCall("getpaymasteroperatorinfo", UniValue{UniValue::VARR}, wallet));
            OperatorCall("walletpassphrase", params, wallet);
        } catch (...) {
            memory_cleanse(pass.data(), pass.size());
            throw;
        }
        memory_cleanse(pass.data(), pass.size());
    }
    void OperatorOperatingUnlock(const std::string& wallet, const UniValue& snapshot)
    {
        if (!snapshot.find_value("encrypted").isBool()) throw std::runtime_error("PAYMASTER_SETUP_STATUS_INCOMPLETE");
        if (!snapshot.find_value("encrypted").isTrue()) return;
        if (!snapshot.find_value("provider").find_value("wallet_locked").isTrue() &&
            snapshot.find_value("unlocked_until").getInt<int64_t>() == -1) {
            std::cout << "Continuous operating unlock is already active.\n";
            return;
        }
        std::cout << "Operating access unlocks the ENTIRE selected wallet. The passphrase is never saved.\n"
                  << "While unlocked, any wallet RPC caller can sign and spend from this wallet; Paymaster budgets limit only Paymaster work.\n"
                  << "Use a dedicated provider wallet that holds only its reserve capital.\n"
                  << "Continuous access ends at manual wallet lock, wallet unload or node restart.\n";
        const auto mode = OperatorSelect("Wallet access while the provider operates", {
            {"continuous", "Continuous operation (recommended for 24/7)", "No timer interrupts the running node. Enter the password again after restart or wallet reload."},
            {"timed", "Limited operating session", "New signing stops when the timer expires; you must unlock again to continue."}}, "continuous");
        int64_t seconds{0};
        if (mode == "timed") {
            const auto& fields = SetupFields();
            seconds = SetupReadNumber(std::cin, std::cout, *std::find_if(fields.begin(), fields.end(), [](const auto& field) { return field.key == "unlock_seconds"; }), 3600);
        }
        OperatorUnlock(wallet, seconds, mode == "continuous", &snapshot);
    }
    void OperatorFundingAddresses(const std::string& wallet, const UniValue& context)
    {
        for (const auto* method : {"getnewaddress", "getdigidollaraddress"}) {
            CheckSetupContext(context, OperatorCall("getpaymasteroperatorinfo", UniValue{UniValue::VARR}, wallet));
            const bool dgb = std::string{method} == "getnewaddress";
            auto params = OperatorParams({UniValue{"Paymaster setup funding"}});
            if (dgb) params.push_back("bech32m");
            const auto address = OperatorCall(method, params, wallet);
            if (!address.isStr() || address.get_str().empty()) throw std::runtime_error("Funding address was not returned");
            CheckSetupContext(context, OperatorCall("getpaymasteroperatorinfo", UniValue{UniValue::VARR}, wallet));
            std::cout << (dgb ? "DGB receiving address: " : "DD receiving address: ") << address.get_str() << '\n' << std::flush;
        }
        std::cout << "Send funds from your funding wallet to the matching address. This setup does not send from another wallet.\n";
    }
    void OperatorBackup(const std::string& wallet, const UniValue& context)
    {
        std::cout << "Keep a complete current wallet backup offline and confidential; a seed/descriptor export omits provider records.\n"
                  << "The node also keeps safety state in its network data directory's paymaster-checkpoints folder. Adoption requires independently retained CURRENT checkpoint state. Never roll an old wallet and checkpoint back together to resume service.\n"
                  << "Payment and reserve changes can make a backup too old for continued provider operation. Before migration, pause the provider, resolve unfinished work, then back up. Never run this provider identity on two hosts.\n";
        if (!OperatorConfirm("Create a full-wallet backup now? (path is on the node host)")) return;
        const auto path = OperatorPrompt("Backup destination");
        CheckSetupContext(context, OperatorCall("getpaymasteroperatorinfo", UniValue{UniValue::VARR}, wallet));
        OperatorCall("backupwallet", OperatorParams({UniValue{path}}), wallet);
        std::cout << "Wallet backup completed. It is not an independent checkpoint or a guarantee of later adoption.\n";
    }
    bool OperatorAwaitSetup(const std::string& wallet, const UniValue& context, bool require_running)
    {
        std::cout << "Checking incoming funds, approved reserve preparation and readiness every 2 seconds.\n"
                  << "Ctrl+C closes this monitor; accepted funding and a requested start remain active in Core.\n";
        std::string last_message, last_funding;
        const auto started = std::chrono::steady_clock::now();
        auto last_report = started;
        for (;;) {
            const auto current = OperatorCall("getpaymasteroperatorinfo", UniValue{UniValue::VARR}, wallet);
            CheckSetupContext(context, current);
            const auto progress = InspectSetupProgress(current, require_running);
            if (progress.message != last_message) {
                std::cout << "\n" << progress.message << '\n' << std::flush;
                last_message = progress.message;
            }
            const auto funding = DescribeSetupFunding(current.find_value("provider").find_value("preparation"),
                current.find_value("network").get_str() == "regtest");
            if (funding != last_funding) {
                std::cout << funding << '\n' << std::flush;
                last_funding = funding;
            }
            if (progress.blocked) return false;
            if (progress.complete) return true;
            const auto& provider = current.find_value("provider");
            if (require_running && !provider.find_value("running").isTrue() && !provider.find_value("start_requested").isTrue()) {
                std::cout << "The requested start is no longer active. Review provider status before requesting another start.\n";
                return false;
            }
            if (progress.needs_unlock) {
                OperatorOperatingUnlock(wallet, current);
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last_report >= std::chrono::seconds{10}) {
                std::cout << "Still monitoring automatically (" << std::chrono::duration_cast<std::chrono::seconds>(now - started).count()
                          << " seconds elapsed). No new approval is needed.\n" << std::flush;
                last_report = now;
            }
            std::this_thread::sleep_for(std::chrono::seconds{2});
        }
    }
    void OperatorBriefStatus(const UniValue& snapshot)
    {
        const auto& provider = snapshot.find_value("provider");
        std::cout << "\nProvider: " << (provider.find_value("running").isTrue() ? "running" : "stopped")
                  << " | Locally ready: " << (provider.find_value("ready").isTrue() ? "yes" : "no")
                  << " | Wallet: " << (provider.find_value("wallet_locked").isTrue() ? "locked" : "unlocked")
                  << " | Autostart: " << (provider.find_value("autostart").isTrue() ? "on" : "off") << '\n';
        if (!provider.find_value("ready").isTrue()) std::cout << InspectSetupProgress(snapshot, false).message << '\n';
        const auto funding = DescribeSetupFunding(provider.find_value("preparation"), snapshot.find_value("network").get_str() == "regtest");
        if (!funding.empty()) std::cout << funding << '\n';
        std::cout << "Use -paymasterstatus with this wallet for detailed diagnostics.\n";
    }
public:
    OperatorCli(const ArgsManager& args, const std::string& rpc_host, const CliRpc& rpc)
        : m_args(args), m_rpc_host(rpc_host), m_rpc(rpc) {}

    int Run(bool setup)
    {
        if (m_args.GetBoolArg("-named", false) || m_args.GetBoolArg("-stdin", false) || m_args.GetBoolArg("-stdinwalletpassphrase", false)) throw std::runtime_error("Paymaster interactive modes cannot be combined with -named/-stdin/-stdinwalletpassphrase");
        if (setup && !StdinTerminal()) throw std::runtime_error("-paymastersetup requires an interactive terminal; use explicit RPCs for automation");
        const auto empty = UniValue{UniValue::VARR};
        if (setup) {
            std::cout << "Paymaster setup - from provider wallet to running service\n"
                      << "Enter keeps the displayed selection. Numbers or option names both work; ? repeats menu help.\n"
                      << "DGB pays network costs; DD is your customer service-fee income. Amounts use DGB/DD, not subunits.\n"
                      << "Choices are proposals until a review asks you to type yes. Blank confirmation never authorizes spending.\n";
            OperatorStep(1, "Choose the provider wallet");
            std::cout << "Use a dedicated provider wallet so its operating balance is easy to manage.\n"
                      << "A new wallet is encrypted. Keep its password: a node restart requires manual unlock.\n";
        }
        std::string wallet = m_args.GetArg("-rpcwallet", "");
        if (!m_args.IsArgSet("-rpcwallet") && !setup) throw std::runtime_error("Select the wallet explicitly with -rpcwallet");
        if (!m_args.IsArgSet("-rpcwallet")) {
            const auto wallets = OperatorCall("listwallets", empty, {});
            std::cout << "Loaded wallets:\n";
            for (const auto& loaded : wallets.getValues()) std::cout << "  - " << loaded.get_str() << '\n';
            wallet = OperatorPrompt("Provider wallet name (existing wallets can be loaded; a new name proposes creation)");
            if (wallet.empty()) throw std::runtime_error("An explicit non-empty wallet name is required");
        }
        if (setup) {
            const auto opened = OpenSetupWallet(std::cin, std::cout, wallet, m_rpc);
            if (opened == SetupWalletOpenResult::CANCELLED) return EXIT_FAILURE;
            if (opened == SetupWalletOpenResult::MISSING) {
                if (!OperatorConfirm("Create a new encrypted descriptor wallet named " + wallet + "?")) return EXIT_FAILURE;
                auto pass = OperatorSecret("New wallet passphrase");
                auto repeat = OperatorSecret("Repeat new wallet passphrase");
                if (pass.empty() || pass != repeat) {
                    memory_cleanse(pass.data(), pass.size());
                    memory_cleanse(repeat.data(), repeat.size());
                    throw std::runtime_error("Passphrases must match and must not be empty");
                }
                memory_cleanse(repeat.data(), repeat.size());
                try {
                    OperatorCall("createwallet", OperatorParams({UniValue{wallet}, UniValue{false}, UniValue{false}, UniValue{pass}, UniValue{false}, UniValue{true}, UniValue{true}}), {});
                } catch (...) {
                    memory_cleanse(pass.data(), pass.size());
                    throw;
                }
                memory_cleanse(pass.data(), pass.size());
            }
        }
        auto snapshot = OperatorCall("getpaymasteroperatorinfo", empty, wallet);
        std::cout << "RPC node: " << m_rpc_host << " (configured RPC port)\n";
        if (setup) std::cout << "Selected wallet: " << wallet << " | Network: " << snapshot.find_value("network").get_str() << '\n';
        else std::cout << OperatorSummary(snapshot);
        if (!setup) {
            while (m_args.GetBoolArg("-watch", false)) {
                std::this_thread::sleep_for(std::chrono::seconds{10});
                const auto current = OperatorCall("getpaymasteroperatorinfo", empty, wallet);
                CheckSetupContext(snapshot, current);
                std::cout << "\n"
                          << OperatorSummary(current) << std::flush;
            }
            return EXIT_SUCCESS;
        }
        CheckSetupContext(snapshot, snapshot);
        if (!OperatorConfirm("Use this node, network and provider wallet?")) return EXIT_FAILURE;
        const auto recovery = SetupRecoveryIssue(snapshot.find_value("provider"));
        if (snapshot.find_value("provider").find_value("settings_present").isTrue() || !recovery.empty()) {
            std::vector<SetupMenuItem> actions{
                {"status", "Show current status", "Read the saved state without changing operation or spending permissions."},
                {"resume", "Resume using saved settings", "Keep your offer, identity and limits; explicitly enable and start the provider."},
                {"setup", "Review or change setup", "Walk through saved values. Applying changes pauses the provider during setup."},
                {"pause", "Pause provider", "Disable operation and autostart persistently. Already signed transactions can still confirm."},
                {"unlock", "Unlock for operation", "Choose continuous or timed access to the entire provider wallet."},
                {"backup", "Back up the complete provider wallet", "Protect the identity, settings, pool records and finance history together."}};
            if (!recovery.empty()) {
                std::cout << "Wallet recovery must be reviewed before setup or restart: " << recovery << '\n'
                          << "New setup cannot repair missing financial history or an old checkpoint. Do not delete or replace checkpoint files.\n";
                actions.erase(std::remove_if(actions.begin(), actions.end(), [](const auto& item) {
                    return item.value == "resume" || item.value == "setup" || item.value == "unlock";
                }), actions.end());
                if (recovery == "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED")
                    actions.push_back({"adopt", "Review current restored wallet", "Preview adoption against an independently retained current checkpoint; separate approval required. The provider stays stopped."});
            }
            const auto action = OperatorSelect("Provider wallet actions", actions, "status");
            if (action != "setup") {
                if (action == "pause") {
                    if (!OperatorConfirm("Persistently pause provider and new pool signatures? Signed transactions can still confirm.")) return EXIT_FAILURE;
                    UniValue options{UniValue::VOBJ};
                    options.pushKV("persistent", true);
                    options.pushKV("pause_setup", true);
                    OperatorCall("stoppaymaster", OperatorParams({options}), wallet);
                } else if (action == "resume" || action == "unlock") {
                    OperatorOperatingUnlock(wallet, snapshot);
                    if (action == "resume") {
                        if (!OperatorConfirm("Enable and start within the saved budgets?")) return EXIT_FAILURE;
                        CheckSetupContext(snapshot, OperatorCall("getpaymasteroperatorinfo", empty, wallet));
                        OperatorCall("setpaymasterenabled", OperatorParams({UniValue{true}}), wallet);
                        UniValue options{UniValue::VOBJ};
                        options.pushKV("wait_for_readiness", true);
                        OperatorCall("startpaymaster", OperatorParams({options}), wallet);
                        if (!OperatorAwaitSetup(wallet, snapshot, true)) return EXIT_FAILURE;
                    }
                } else if (action == "adopt") {
                    if (!RunBackupAdoption(std::cin, std::cout, wallet, snapshot, m_rpc)) return EXIT_FAILURE;
                    OperatorBackup(wallet, snapshot);
                } else if (action == "backup")
                    OperatorBackup(wallet, snapshot);
                else if (action != "status")
                    throw std::runtime_error("Unknown operator action");
                const auto current = OperatorCall("getpaymasteroperatorinfo", empty, wallet);
                CheckSetupContext(snapshot, current);
                OperatorBriefStatus(current);
                return EXIT_SUCCESS;
            }
        }
        if (IsMerchantProviderPolicy(snapshot.find_value("provider").find_value("policy"))) {
            std::cout << "This provider uses merchant vouchers or discounts. Use the provider RPCs to review or change its offer and limits. No setup changes were made.\n";
            return EXIT_FAILURE;
        }
        OperatorStep(2, "Check how customers reach the node");
        std::cout << "The public endpoint is the address customers use. The bind address is where this node listens locally.\n"
                  << "For 24/7 service, the node must stay online with a working inbound route. Local readiness alone does not prove reachability.\n";
        const auto repair = SetupNodePrerequisites(snapshot);
        std::cout << (repair.empty() ? "Required node options are already configured.\n" : "Some required node options need correction; configuration changes require a node restart.\n");
        if (OperatorSetting("Review connection settings?", !repair.empty(), "Prepare a node-config preview; nothing is written until you approve it.", "Keep the existing bind/endpoint and node options.")) {
            UniValue settings{UniValue::VOBJ};
            const auto& endpoint = snapshot.find_value("provider").find_value("endpoint");
            const auto route = OperatorSelect("Connection type", {
                {"clearnet", "Public IP connection", "Use a reachable public IP and forward/open the dedicated provider port in your router and firewall."},
                {"onion", "Tor onion service", "Choose this if you already operate or will configure a Tor hidden service. Setup does not install or configure Tor."}}, endpoint.isStr() && endpoint.get_str().find(".onion:") != std::string::npos ? "onion" : "clearnet");
            std::cout << "Use a dedicated port, separate from RPC and ordinary peer connections. Enter IPv6 as [address]:port.\n"
                      << "Example local bind: 127.0.0.1:18450 for Tor forwarding; 0.0.0.0:18450 listens on all IPv4 interfaces.\n";
            const auto bind = OperatorPrompt("Local listening IP:port");
            UniValue binds{UniValue::VARR};
            binds.push_back(bind + (route == "onion" ? "=onion" : ""));
            settings.pushKV("paymasterbind", binds);
            settings.pushKV("paymasterendpoint", OperatorPrompt("Public numeric IP:port or onion:port", snapshot.find_value("provider").find_value("endpoint").isStr() ? snapshot.find_value("provider").find_value("endpoint").get_str() : ""));
            if (OperatorSetting("Include missing node prerequisites in the preview?", true,
                "Enable DigiDollar, Paymaster, txindex and v2 transport, disable pruning and reserve sufficient connections. Suitable existing values stay unchanged.",
                "Keep node options unchanged. Missing prerequisites may prevent provider operation.")) {
                const auto defaults = SetupNodePrerequisites(snapshot);
                for (const auto& key : defaults.getKeys())
                    settings.pushKV(key, defaults.find_value(key));
            }
            const auto preview = OperatorCall("preparepaymasternodeconfig", OperatorParams({settings}), {});
            std::cout << preview.write(2) << '\n';
            if (route == "onion") std::cout << "Tor: beneath your service's HiddenServiceDir add HiddenServicePort <announced-port> " << bind << ". Reload Tor yourself. No service is created here.\n";
            if (OperatorConfirm("Back up and apply these node settings?")) {
                UniValue plan{UniValue::VOBJ};
                plan.pushKV("plan_id", preview.find_value("plan_id"));
                plan.pushKV("settings", preview.find_value("settings"));
                std::cout << OperatorCall("applypaymasternodeconfig", OperatorParams({plan}), {}).write(2) << "\nRestart the node explicitly, verify routing, then run -paymastersetup again.\n";
                return EXIT_SUCCESS;
            }
        }
        auto choices = SetupCliDefaults(snapshot);
        const auto provider = snapshot.find_value("provider");
        const bool existing = provider.find_value("settings_present").isTrue();
        std::cout << (existing ? "Saved settings are preselected below; no recommendation overwrites them.\n" : "The selections below propose a small 24/7 provider. Review its finite budgets before approval.\n");
        OperatorStep(3, "Choose your customer offer");
        if (provider.find_value("provider_id").isNull()) {
            do {
                choices.display_name = OperatorPrompt("Optional public name (up to 32 printable ASCII characters; no / or @)", choices.display_name);
                if (IsValidPaymasterDisplayName(choices.display_name)) break;
                std::cout << "Invalid provider name. Leave it empty or use up to 32 printable ASCII characters without / or @.\n";
                choices.display_name.clear();
            } while (true);
        } else {
            std::cout << "Existing provider identity and name remain unchanged.\n";
        }
        OperatorShowOffer(choices.policy);
        const bool restricted_saved = choices.policy.find_value("sponsorship_scope").get_str() == "restricted";
        if (restricted_saved) std::cout << "Restricted sponsorship is disabled. Choose and review a supported offer; saved settings are not converted automatically.\n";
        const bool edit_offer = restricted_saved || OperatorCustomize("Customer offer");
        if (edit_offer) {
            const bool paid_before = OperatorAllowsModel(choices.policy, "user_paid");
            const bool sponsored_before = OperatorAllowsModel(choices.policy, "sponsored");
            // Even a mixed legacy offer needs explicit consent before its
            // private sponsorship could become public.
            const auto selected = restricted_saved ? "" :
                paid_before ? (sponsored_before ? "both" : "user_paid") : "sponsored";
            const auto mode = OperatorSelect("Who pays for this service?", {
                {"user_paid", "Customer pays a DD service fee (recommended)", "You supply DGB network fees and receive the configured percentage in DD. Income and costs use different assets."},
                {"sponsored", "You sponsor public payments", "You pay the DGB network fee and receive no DD service fee. Anyone may request service within your limits."},
                {"both", "Customer-paid and public sponsored payments", "Keep separate budgets for customer-paid payments and sponsorship open to anyone."}}, selected);
            UniValue models{UniValue::VARR};
            if (mode == "user_paid" || mode == "both") models.push_back("user_paid");
            if (mode != "user_paid") models.push_back("sponsored");
            choices.policy.pushKV("funding_models", models);
            choices.policy.pushKV("sponsorship_scope", "public");
            do {
                OperatorFields(choices.policy, true, OperatorAllowsModel(choices.policy, "user_paid") ? std::set<std::string>{} : std::set<std::string>{"fee_rate_bps", "maximum_user_paid_service_fee_cents"});
                if (choices.policy.find_value("min_amount_cents").getInt<int64_t>() <= choices.policy.find_value("max_amount_cents").getInt<int64_t>()) break;
                std::cout << "Smallest payment exceeds largest payment. Correct the range; the other choices are retained.\n";
            } while (true);
        }
        const bool paid = OperatorAllowsModel(choices.policy, "user_paid");
        OperatorStep(4, "Limit costs and keep reserves ready");
        std::cout << "Payment fees and reserve-refill fees have SEPARATE budgets. Both can be spent.\n"
                  << "Limits are rolling hour/day ceilings, not a daily target or a fixed fee. Reaching a limit interrupts new work.\n";
        const auto recommended = SetupDefaultSafety(choices.policy.find_value("maximum_network_fee_dgb_satoshis").getInt<int64_t>(), paid,
            OperatorAllowsModel(choices.policy, "sponsored"), UsesRestrictedSponsorshipBudget(choices.policy));
        const auto active_models = OperatorBudgetModels(choices.policy);
        for (const auto& model : OperatorStoredBudgetModels(choices.policy, choices.safety)) {
            const bool active = std::any_of(active_models.begin(), active_models.end(), [&](const auto& item) { return item.first == model.first; });
            if (!active) std::cout << "Saved inactive limits must also fit the new advertised fee ceiling. Adjust them below if needed; this does not enable the model.\n";
            auto limits = choices.safety.find_value(model.first);
            std::cout << '\n' << model.second << '\n';
            if (limits.find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>() == 0) {
                std::cout << "This model has no usable budget yet. The following proposal requires the final approval.\n";
                limits = recommended.find_value(model.first);
            }
            OperatorFields(limits, false);
            bool edit = OperatorCustomize("Payment limits");
            for (;;) {
                if (edit) OperatorFields(limits, true);
                bool disabled = true;
                for (const auto& key : limits.getKeys()) disabled &= limits.find_value(key).getInt<int64_t>() == 0;
                if (!active && disabled) break;
                const auto per = limits.find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>();
                const auto hour = limits.find_value("maximum_network_fee_per_hour_satoshis").getInt<int64_t>();
                const auto count = limits.find_value("maximum_completed_per_hour").getInt<int64_t>();
                if (per > 0 && per <= choices.policy.find_value("maximum_network_fee_dgb_satoshis").getInt<int64_t>() &&
                    limits.find_value("maximum_reserved_network_fee_satoshis").getInt<int64_t>() >= per && hour >= per &&
                    limits.find_value("maximum_network_fee_per_day_satoshis").getInt<int64_t>() >= hour && count > 0 &&
                    limits.find_value("maximum_completed_per_day").getInt<int64_t>() >= count) break;
                std::cout << "Correct these limits: per-payment must be positive and within the advertised ceiling; reserved and hourly budgets must cover it; daily limits must cover hourly limits. Payment counts must be positive.\n";
                edit = true;
            }
            choices.safety.pushKV(model.first, limits);
        }
        if (OperatorSetting("Customize advanced offer-request limits?", false,
                "Adjust concurrent offers and per-customer rate limits. Existing limits are displayed before editing.",
                "Keep the saved limits, or the finite defaults for a new provider.")) {
            do {
                OperatorFields(choices.safety, true);
                const auto total = choices.safety.find_value("maximum_active_quotes_total").getInt<int64_t>();
                if (choices.safety.find_value("maximum_active_quotes_per_netgroup").getInt<int64_t>() <= total &&
                    choices.safety.find_value("maximum_active_quotes_per_recipient").getInt<int64_t>() <= total) break;
                std::cout << "Per-network and per-recipient offer limits must not exceed the total. Please correct them.\n";
            } while (true);
        }
        std::cout << "\nReserves are your operating capital, not an expense. Payment reserves determine concurrent capacity.\n"
                  << "Capacity-check reserves prove availability before an offer; payment reserves fund actual transfers.\n";
        if (!paid) {
            std::cout << "Sponsored-only setup uses zero DD reserve targets. Existing DD outputs are not withdrawn by this change.\n";
            choices.liquidity.pushKV("target_admission_carriers", 0);
            choices.liquidity.pushKV("target_operational_carriers", 0);
        }
        choices.liquidity = SetupSelectLiquidity(std::cin, std::cout, choices.liquidity, paid);
        OperatorFields(choices.liquidity, false);
        if (OperatorCustomize("Reserve counts and refill fee ceilings")) OperatorFields(choices.liquidity, true);
        for (;;) {
            const auto& targets = choices.liquidity;
            std::string target_error;
            if (CheckSetupTargets(targets.find_value("target_admission_dgb").getInt<int64_t>(),
                                  targets.find_value("target_operational_dgb").getInt<int64_t>(),
                                  targets.find_value("target_admission_carriers").getInt<int64_t>(),
                                  targets.find_value("target_operational_carriers").getInt<int64_t>(),
                                  paid, target_error)) break;
            std::cout << "Customer-paid service needs at least 3 DD capacity-check reserves and 1 DD payment reserve. Sponsored-only pool preparation requires zero for both DD counts. Review the targets.\n";
            OperatorFields(choices.liquidity, true);
        }
        const auto capital = CalculateSetupCapital(ReadSetupNetworkFee(choices.policy),
            choices.liquidity.find_value("target_admission_dgb").getInt<int64_t>(), choices.liquidity.find_value("target_operational_dgb").getInt<int64_t>(),
            choices.liquidity.find_value("target_admission_carriers").getInt<int64_t>(), choices.liquidity.find_value("target_operational_carriers").getInt<int64_t>());
        if (!capital) throw std::runtime_error("Reserve capital is unavailable. Review the capacity and offer ceiling.");
        std::cout << "Minimum target capital: " << SetupFormatNumber(capital->dgb_satoshis, 8) << " DGB + "
                  << SetupFormatNumber(capital->carrier_cents, 2) << " DD, before network fees. Existing usable reserves count toward this target.\n"
                  << "The funding preview determines the missing capital. Customer-payment budgets, recurring refill fees and the finite setup fee approval are separate.\n";
        choices.liquidity.pushKV("automatic_replenishment", OperatorSetting("Maintain reserves automatically? (recommended for 24/7)",
            choices.liquidity.find_value("automatic_replenishment").get_bool(),
            "Reuse confirmed change and maintain the selected targets. Paid replacements additionally require the allowance below.",
            "Handle missing reserves manually; service can stop after its available payment capacity is used."));
        if (choices.liquidity.find_value("automatic_replenishment").isTrue()) {
            choices.liquidity.pushKV("paid_maintenance_approved", OperatorSetting("Include paid refill within the displayed limits?",
                choices.liquidity.find_value("paid_maintenance_approved").get_bool(),
                "The final review will authorize automatic refill transactions within these finite DGB limits.",
                "Only reuse existing confirmed outputs. When this is insufficient, wait for manual approval."));
        }
        while (choices.liquidity.find_value("paid_maintenance_approved").isTrue()) {
            const auto per = choices.liquidity.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>();
            const auto hour = choices.liquidity.find_value("maximum_maintenance_fee_per_hour_satoshis").getInt<int64_t>();
            if (per > 0 && hour >= per && choices.liquidity.find_value("maximum_maintenance_fee_per_day_satoshis").getInt<int64_t>() >= hour) break;
            std::cout << "Paid refill needs positive transaction/hour/day limits, with day >= hour >= transaction.\n";
            OperatorFields(choices.liquidity, true);
        }
        for (const auto& names : {std::pair{"admission_dgb_slots", "target_admission_dgb"}, {"operational_dgb_slots", "target_operational_dgb"}, {"admission_carrier_slots", "target_admission_carriers"}, {"operational_carrier_slots", "target_operational_carriers"}})
            choices.pool.pushKV(names.first, choices.liquidity.find_value(names.second));
        choices.pool.pushKV("execute", false);
        OperatorFields(choices.pool, false);
        if (OperatorCustomize("One-time setup fee ceiling")) OperatorFields(choices.pool, true);
        OperatorStep(5, "Choose how the service starts and stays online");
        choices.operation_mode = OperatorSelect("Payment processing", {
            {"automatic", "Automatic (recommended for 24/7)", "Core processes requests and accepted transfers while this node and wallet are available."},
            {"manual", "Manual processing (advanced)", "You must process request and submission queues yourself. Unsuitable for unattended service."}}, choices.operation_mode);
        choices.enabled = OperatorSetting("Enable this provider after saving?", choices.enabled,
            "Allow the approved setup and provider work within the saved limits.", "Keep the provider disabled. New setup signatures and operation remain paused.");
        if (choices.enabled) choices.autostart = OperatorSetting("Autostart whenever this wallet becomes ready? (recommended for 24/7)", *choices.autostart,
            "Start in this node session and after restarts when prerequisites are ready. An encrypted wallet still needs one manual password entry after every restart.",
            "Start the provider manually after each restart. A start requested below applies only to this node session.");
        // Never save an unasked autostart: enabling later only to continue
        // approved setup funding must not also start the service on restart.
        else choices.autostart = false;
        const bool start_requested = choices.enabled && OperatorSetting("Start when this setup is ready?", !existing || provider.find_value("running").isTrue(),
            "Wait for usable funding and confirmed reserves, then start and verify local readiness.", "Save the configuration without a one-time start request. Saved autostart remains independently effective.");
        if (edit_offer) choices.policy = ProjectSetupProviderPolicy(choices.policy);
        CheckSetupChoices(choices);
        OperatorStep(6, "Review and approve the complete configuration");
        std::cout << "Wallet: " << wallet << " | Network: " << snapshot.find_value("network").get_str() << '\n';
        OperatorShowOffer(choices.policy);
        OperatorShowSafety(choices.policy, choices.safety);
        std::cout << DescribeOperatorFeeLimitConflicts(OperatorFeeLimitConflicts(choices.policy, choices.safety));
        OperatorFields(choices.safety, false);
        int64_t daily_ceiling{0};
        for (const auto& model : OperatorBudgetModels(choices.policy)) daily_ceiling += choices.safety.find_value(model.first).find_value("maximum_network_fee_per_day_satoshis").getInt<int64_t>();
        if (choices.liquidity.find_value("automatic_replenishment").isTrue() && choices.liquidity.find_value("paid_maintenance_approved").isTrue())
            daily_ceiling += choices.liquidity.find_value("maximum_maintenance_fee_per_day_satoshis").getInt<int64_t>();
        std::cout << "Combined rolling-day fee ceilings: " << OperatorAmount(daily_ceiling) << " DGB (payment plus enabled refill budgets; not expected cost).\n";
        std::cout << "Reserve targets and separate maintenance allowance:\n";
        OperatorFields(choices.liquidity, false);
        std::cout << "Automatic reserve maintenance: " << (choices.liquidity.find_value("automatic_replenishment").isTrue() ? "yes" : "no")
                  << " | Paid refill approved: " << (choices.liquidity.find_value("paid_maintenance_approved").isTrue() ? "yes" : "no") << '\n';
        OperatorFields(choices.pool, false);
        std::cout << "Processing: " << choices.operation_mode << " | Enabled: " << (choices.enabled ? "yes" : "no")
                  << " | Autostart: " << (*choices.autostart ? "yes" : "no") << " | Start when ready: " << (start_requested ? "yes" : "no") << '\n'
                  << "Applying settings pauses an existing provider temporarily. Its identity and approved work are retained.\n"
                  << "This approves the displayed recurring budgets. Creating pool capital requires its exact preview approval next.\n";
        if (!OperatorConfirm("Apply this reviewed provider configuration and its displayed permissions?")) return EXIT_FAILURE;
        SetupWorkflow workflow{snapshot, choices};
        std::optional<size_t> reported_step;
        while (true) {
            const auto effect = workflow.Next();
            if (effect.kind == SetupWorkflow::EffectKind::COMPLETE) break;
            if (effect.kind == SetupWorkflow::EffectKind::OBSERVE) {
                const auto previous_step = workflow.StepIndex();
                workflow.Observe(OperatorCall(effect.call.method, effect.call.params, wallet));
                snapshot = workflow.Snapshot();
                if (workflow.StepIndex() > previous_step)
                    std::cout << "Saved and verified: " << OperatorStepName(workflow.Steps()[previous_step].method) << '\n';
                continue;
            }
            if (effect.kind == SetupWorkflow::EffectKind::REVIEW_FUNDING) {
                const auto& preview = effect.funding;
                std::cout << "Capital to reserve: " << OperatorAmount(preview.find_value("total_output_satoshis").getInt<int64_t>())
                          << " DGB + " << SetupFormatNumber(preview.find_value("total_carrier_cents").getInt<int64_t>(), 2)
                          << " DD. This remains wallet-owned.\nMaximum total setup network fees: "
                          << OperatorAmount(preview.find_value("maximum_total_fee_satoshis").getInt<int64_t>())
                          << " DGB. This is the separate spending ceiling, not a fee estimate.\n"
                          << "Confirmed and already pending reserves are included; only missing reserves are proposed.\n";
                workflow.ReviewFunding(OperatorConfirm("Authorize exactly this finite setup? Already accepted work keeps its existing authority."));
                continue;
            }
            if (!reported_step || *reported_step != workflow.StepIndex()) {
                reported_step = workflow.StepIndex();
                std::cout << "\nApplying " << workflow.StepIndex() + 1 << '/' << workflow.Steps().size()
                          << ": " << OperatorStepName(effect.call.method) << "...\n" << std::flush;
            }
            bool relock{false};
            try {
                if (effect.call.unlock && workflow.Snapshot().find_value("provider").find_value("wallet_locked").isTrue()) {
                    OperatorUnlock(wallet, 300, false, &workflow.Snapshot());
                    relock = true;
                }
                const auto result = OperatorCall(effect.call.method, effect.call.params, wallet);
                if (effect.kind == SetupWorkflow::EffectKind::PREVIEW_FUNDING) workflow.AcceptFundingPreview(result);
                else workflow.AcceptReply(result);
                if (relock) OperatorCall("walletlock", empty, wallet);
            } catch (const std::exception& failure) {
                if (relock) {
                    try { OperatorCall("walletlock", empty, wallet); } catch (...) {}
                }
                std::cout << "Step failed: " << failure.what() << '\n';
                // Same recovery as the GUI: Retry reconciles the saved state
                // first, and a lost funding reply never approves another plan.
                if (!OperatorConfirm("Reconcile the saved state and retry this step?")) throw;
                workflow.Retry();
                continue;
            } catch (...) {
                if (relock) {
                    try { OperatorCall("walletlock", empty, wallet); } catch (...) {}
                }
                throw;
            }
        }
        OperatorStep(7, "Fund, unlock and verify completion");
        std::cout << "DGB funds network fees and reserves. Customer-paid service also needs DD reserve capital.\n"
                  << "Send funds from a separate wallet. This assistant only receives; it never transfers funds from another wallet.\n";
        const auto funding = OperatorSelect("Funding assistance", {
            {"addresses", "Show new DGB and DD receiving addresses", "Generate both addresses and monitor incoming funds and reserve confirmations."},
            {"watch", "Monitor existing funding", "Use addresses you already have and wait for approved setup to finish."},
            {"skip", "Skip receiving-address assistance", "No addresses are generated. A requested start still waits for usable funding and readiness."}},
            choices.enabled ? (snapshot.find_value("provider").find_value("pool_ready").isTrue() ? "watch" : "addresses") : "skip");
        if (funding != "skip" || start_requested) {
            const auto current = OperatorCall("getpaymasteroperatorinfo", empty, wallet);
            CheckSetupContext(snapshot, current);
            snapshot = current;
            if (!snapshot.find_value("provider").find_value("enabled").isTrue()) {
                if (!OperatorConfirm("Enable the saved provider configuration so approved setup can continue?")) return EXIT_FAILURE;
                CheckSetupContext(snapshot, OperatorCall("getpaymasteroperatorinfo", empty, wallet));
                OperatorCall("setpaymasterenabled", OperatorParams({UniValue{true}}), wallet);
            }
            OperatorOperatingUnlock(wallet, snapshot);
        }
        if (funding == "addresses") OperatorFundingAddresses(wallet, snapshot);
        if (start_requested) {
            CheckSetupContext(snapshot, OperatorCall("getpaymasteroperatorinfo", empty, wallet));
            UniValue options{UniValue::VOBJ};
            options.pushKV("wait_for_readiness", true);
            try {
                OperatorCall("startpaymaster", OperatorParams({options}), wallet);
            } catch (const std::exception&) {
                // A lost reply must not issue a second start. Reconcile the accepted
                // volatile request or running provider through the read-only view.
                const auto reconciled = OperatorCall("getpaymasteroperatorinfo", empty, wallet);
                CheckSetupContext(snapshot, reconciled);
                const auto& state = reconciled.find_value("provider");
                if (!state.find_value("start_requested").isTrue() && !state.find_value("running").isTrue()) throw;
            }
        }
        if ((funding != "skip" || start_requested) && !OperatorAwaitSetup(wallet, snapshot, start_requested)) return EXIT_FAILURE;
        const auto final_status = OperatorCall("getpaymasteroperatorinfo", empty, wallet);
        CheckSetupContext(snapshot, final_status);
        OperatorBriefStatus(final_status);
        if (InspectSetupProgress(final_status, false).complete) {
            OperatorBackup(wallet, final_status);
        } else {
            std::cout << "Setup or reserve preparation is still incomplete. After it completes, use -paymastersetup (backup) to save the resulting wallet state. You can also back up now through that menu, but an interim backup does not prove completed setup.\n";
        }
        if (!start_requested) std::cout << "Configuration saved. No one-time start was requested; the saved autostart setting shown above remains effective.\n";
        std::cout << "Verify external reachability from an independent node; local readiness is not an external payment test.\n";
        return EXIT_SUCCESS;
    }
};
} // namespace

int RunCli(bool setup, const ArgsManager& args, const std::string& rpc_host, const CliRpc& rpc)
{
    return OperatorCli(args, rpc_host, rpc).Run(setup);
}
} // namespace DigiDollar::Paymaster
