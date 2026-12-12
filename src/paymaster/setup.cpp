// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#include <algorithm>
#include <consensus/amount.h>
#include <limits>
#include <paymaster/types.h>
#include <paymaster/provider.h>
#include <paymaster/directory.h>
#include <util/strencodings.h>
#include <paymaster/setup.h>
#include <set>
#include <stdexcept>

namespace DigiDollar::Paymaster {
SetupSafetyLimits SetupSafetyProfile(bool conservative, int64_t fee)
{
    return {fee, std::max<int64_t>(conservative ? 20000000 : 100000000, fee),
            std::max<int64_t>(conservative ? 50000000 : 200000000, fee),
            std::max<int64_t>(conservative ? 200000000 : 1000000000, fee),
            conservative ? 5 : 10, conservative ? 25 : 100};
}
UniValue SetupDefaultPolicy()
{
    UniValue result{UniValue::VOBJ};
    UniValue models{UniValue::VARR};
    models.push_back("user_paid");
    result.pushKV("funding_models", models);
    result.pushKV("sponsorship_scope", "public");
    result.pushKV("fee_rate_bps", 50);
    result.pushKV("maximum_user_paid_service_fee_cents", 0);
    result.pushKV("min_amount_cents", 100);
    result.pushKV("max_amount_cents", 100000);
    result.pushKV("quote_ttl", 60);
    result.pushKV("maximum_network_fee_dgb_satoshis", 20000000);
    return result;
}
void RetainSetupNetworkFeeMode(UniValue& draft, const UniValue& saved)
{
    const auto& estimated = saved.find_value("estimate_network_fee");
    if (!estimated.isNull() && !estimated.isBool()) throw std::runtime_error("PAYMASTER_SETUP_STATUS_INCOMPLETE");
    if (estimated.isTrue()) draft.pushKV("estimate_network_fee", true);
}

bool IsMerchantProviderPolicy(const UniValue& policy)
{
    const auto& scope = policy.find_value("sponsorship_scope");
    return scope.isStr() && (scope.get_str() == "merchant_voucher" || scope.get_str() == "merchant_discount");
}

UniValue ProjectSetupProviderPolicy(const UniValue& draft)
{
    const auto& models = draft.find_value("funding_models");
    std::set<std::string> selected;
    if (!draft.isObject() || !models.isArray() || models.empty())
        throw std::invalid_argument("PAYMASTER_INVALID_FUNDING_MODELS");
    for (const auto& model : models.getValues()) {
        if (!model.isStr() || (model.get_str() != "user_paid" && model.get_str() != "sponsored") ||
            !selected.insert(model.get_str()).second)
            throw std::invalid_argument("PAYMASTER_INVALID_FUNDING_MODELS");
    }
    UniValue policy = draft;
    if (selected.count("user_paid") == 0) {
        policy.pushKV("fee_rate_bps", 0);
        policy.pushKV("maximum_user_paid_service_fee_cents", 0);
    }
    return policy;
}

UniValue SetupDefaultSafety(int64_t fee, bool user_paid, bool sponsored, bool restricted)
{
    UniValue result{UniValue::VOBJ};
    const auto limits = SetupSafetyProfile(false, fee);
    for (const auto& mode : {std::string{"user_paid"}, std::string{"public_sponsored"}, std::string{"restricted_sponsored"}}) {
        const bool active = mode == "user_paid" ? user_paid : sponsored && (restricted == (mode == "restricted_sponsored"));
        UniValue values{UniValue::VOBJ};
        values.pushKV("maximum_network_fee_per_transaction_satoshis", active ? limits.per_transaction : 0);
        values.pushKV("maximum_reserved_network_fee_satoshis", active ? limits.reserved : 0);
        values.pushKV("maximum_network_fee_per_hour_satoshis", active ? limits.per_hour : 0);
        values.pushKV("maximum_network_fee_per_day_satoshis", active ? limits.per_day : 0);
        values.pushKV("maximum_completed_per_hour", active ? limits.completed_per_hour : 0);
        values.pushKV("maximum_completed_per_day", active ? limits.completed_per_day : 0);
        result.pushKV(mode, values);
    }
    result.pushKV("maximum_active_quotes_total", 16);
    result.pushKV("maximum_active_quotes_per_netgroup", 4);
    result.pushKV("maximum_active_quotes_per_recipient", 2);
    result.pushKV("maximum_quote_requests_per_netgroup_per_minute", 10);
    return result;
}
UniValue SetupLiquidityPreset(bool user_paid, int capacity)
{
    if (capacity < 1 || capacity > 16) throw std::invalid_argument("Invalid Paymaster capacity");
    // Reserve transactions can have several inputs/outputs and a DD fee floor
    // of 0.10 DGB. Leave room for both DGB and carrier creation; these bounded
    // proposals are not fee estimates. Fragmentation can still require review.
    const int64_t per_transaction = capacity == 1 ? 50000000 :
                                    capacity <= 3 ? 75000000 :
                                    capacity <= 6 ? 100000000 :
                                                    200000000;
    UniValue result{UniValue::VOBJ};
    result.pushKV("automatic_replenishment", false);
    result.pushKV("paid_maintenance_approved", false);
    result.pushKV("target_admission_dgb", 3);
    result.pushKV("target_operational_dgb", capacity);
    result.pushKV("target_admission_carriers", user_paid ? 3 : 0);
    result.pushKV("target_operational_carriers", user_paid ? capacity : 0);
    result.pushKV("maximum_maintenance_fee_per_transaction_satoshis", per_transaction);
    result.pushKV("maximum_maintenance_fee_per_hour_satoshis", 4 * per_transaction);
    result.pushKV("maximum_maintenance_fee_per_day_satoshis", 20 * per_transaction);
    return result;
}
UniValue SetupDefaultLiquidity(bool user_paid)
{
    return SetupLiquidityPreset(user_paid, 1);
}
namespace {
bool CheckSetupTargetCounts(int64_t admission_dgb, int64_t operational_dgb,
    int64_t admission_carriers, int64_t operational_carriers, bool user_paid,
    ProviderTargetRule rule, std::string& error)
{
    // Out-of-range counts become -1 so the shared rule rejects them.
    const auto count = [](int64_t value) {
        return value < 0 || value > MAX_PROVIDER_POOL_TARGET_SLOTS ? -1 : static_cast<int>(value);
    };
    return CheckProviderTargets({count(admission_dgb), count(operational_dgb),
                                 count(admission_carriers), count(operational_carriers)},
                                user_paid, rule, error);
}
} // namespace
bool CheckSetupTargets(int64_t admission_dgb, int64_t operational_dgb,
    int64_t admission_carriers, int64_t operational_carriers, bool user_paid, std::string& error)
{
    return CheckSetupTargetCounts(admission_dgb, operational_dgb, admission_carriers,
                                  operational_carriers, user_paid, ProviderTargetRule::CONFIGURATION, error);
}
SetupNetworkFee ReadSetupNetworkFee(const UniValue& policy, std::optional<int64_t> draft_ceiling)
{
    const auto& mode = policy.find_value("estimate_network_fee");
    if (!mode.isNull() && !mode.isBool()) return {};
    int64_t maximum{0};
    if (draft_ceiling) {
        maximum = *draft_ceiling;
    } else {
        const auto& cap = policy.find_value("maximum_network_fee_dgb_satoshis");
        if (!cap.isNum() || !ParseInt64(cap.getValStr(), &maximum)) return {};
    }
    return {maximum, mode.isTrue()};
}
std::optional<int64_t> SetupCarrierTargetCents(int64_t admission_dgb, int64_t operational_dgb,
    int64_t admission_carriers, int64_t operational_carriers)
{
    std::string error;
    if (!CheckSetupTargetCounts(admission_dgb, operational_dgb, admission_carriers, operational_carriers,
                                /*user_paid=*/false, ProviderTargetRule::STRUCTURE, error)) return std::nullopt;
    return 100 * (admission_carriers + operational_carriers);
}
std::optional<SetupCapital> CalculateSetupCapital(SetupNetworkFee network_fee,
    int64_t admission_dgb, int64_t operational_dgb,
    int64_t admission_carriers, int64_t operational_carriers)
{
    const auto carriers = SetupCarrierTargetCents(admission_dgb, operational_dgb, admission_carriers, operational_carriers);
    if (!carriers || network_fee.maximum_satoshis <= 0 || !MoneyRange(network_fee.maximum_satoshis)) return std::nullopt;
    const int64_t admission = MIN_ADMISSION_DGB_SATOSHIS * admission_dgb;
    // Estimated fees require room for standard change even at the ceiling.
    ProviderPolicy policy;
    policy.maximum_network_fee = DGBSatoshis{network_fee.maximum_satoshis};
    if (network_fee.estimate) policy.version = ProviderPolicy::ESTIMATED_VERSION;
    const int64_t canonical = MinimumProviderOperationalDGBValue(policy);
    if (network_fee.estimate && canonical == std::numeric_limits<int64_t>::max()) return std::nullopt;
    // Preserve the draft for a fixed ceiling below the executable fee.
    const int64_t payment = canonical == std::numeric_limits<int64_t>::max()
        ? std::max(MIN_ADMISSION_DGB_SATOSHIS, network_fee.maximum_satoshis) : canonical;
    if (payment > (MAX_MONEY - admission) / operational_dgb) return std::nullopt;
    return SetupCapital{admission + payment * operational_dgb, *carriers};
}
UniValue SetupNodePrerequisites(const UniValue& snapshot)
{
    const auto& current = snapshot.find_value("node_settings");
    if (!current.isObject()) throw std::runtime_error("PAYMASTER_NODE_SETTINGS_UNKNOWN");
    UniValue changes{UniValue::VOBJ};
    for (const auto& key : {"digidollar", "paymaster", "txindex", "v2transport"})
        if (current.find_value(key).getInt<int>() != 1) changes.pushKV(key, 1);
    if (current.find_value("prune").getInt<int64_t>() != 0) changes.pushKV("prune", 0);
    const int outgoing = current.find_value("paymastermaxoutbound").getInt<int>();
    const int incoming = current.find_value("paymastermaxinbound").getInt<int>();
    if (outgoing < 1 || outgoing > 4) changes.pushKV("paymastermaxoutbound", 1);
    if (incoming < 1 || incoming > 16) changes.pushKV("paymastermaxinbound", 16);
    const int requested_out = outgoing >= 1 && outgoing <= 4 ? outgoing : 1;
    const int requested_in = incoming >= 1 && incoming <= 16 ? incoming : 16;
    const int64_t required = current.find_value("ordinary_outbound_target").getInt<int64_t>() + requested_out + requested_in + std::min(8, requested_in) + 1;
    if (current.find_value("maxconnections").getInt<int64_t>() < required) changes.pushKV("maxconnections", std::max<int64_t>(125, required));
    return changes;
}
int64_t SetupFundingFee(const UniValue& snapshot)
{
    const auto& records = snapshot.find_value("provider").find_value("preparation");
    int64_t fee{0};
    if (records.isArray())
        for (const auto& record : records.getValues()) {
            const auto value = record.find_value("maximum_fee_satoshis").getInt<int64_t>();
            if (value <= 0 || (fee && value != fee)) throw std::runtime_error("PAYMASTER_SETUP_CONFLICTING_APPROVALS");
            fee = value;
        }
    return fee ? fee : 20000000;
}
bool SetupMatches(const UniValue& expected, const UniValue& actual)
{
    if (expected.getType() != actual.getType()) return false;
    if (expected.isObject()) {
        for (const auto& key : expected.getKeys())
            if (!SetupMatches(expected.find_value(key), actual.find_value(key))) return false;
        return true;
    }
    return expected.write() == actual.write();
}
UniValue SetupSafetyBridge(const UniValue& previous, const UniValue& target, int64_t old_fee, int64_t new_fee)
{
    UniValue bridge{UniValue::VOBJ};
    for (const auto& key : target.getKeys())
        if (!target.find_value(key).isObject()) bridge.pushKV(key, previous.find_value(key));
    for (const auto& name : {"user_paid", "public_sponsored", "restricted_sponsored"}) {
        UniValue limits = target.find_value(name);
        if (limits.find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>() == 0) limits = previous.find_value(name);
        auto cap = limits.find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>();
        limits.pushKV("maximum_network_fee_per_transaction_satoshis", std::min({cap, old_fee, new_fee}));
        bridge.pushKV(name, limits);
    }
    return bridge;
}
std::string SetupRecoveryIssue(const UniValue& provider)
{
    std::string issue;
    const auto inspect = [&](const UniValue& value) {
        if (!value.isStr()) return;
        const auto code = value.get_str();
        if (code.rfind("PAYMASTER_PROVIDER_CHECKPOINT_", 0) == 0) issue = code;
        else if (issue.empty() && code == "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED") issue = code;
    };
    const auto& errors = provider.find_value("readiness_errors");
    if (errors.isArray()) for (const auto& error : errors.getValues()) inspect(error);
    inspect(provider.find_value("last_service_error"));
    return issue;
}

void CheckSetupContext(const UniValue& expected, const UniValue& current)
{
    if (!current.find_value("schema_version").isNum() || current.find_value("schema_version").getInt<int>() != 1) throw std::runtime_error("PAYMASTER_SETUP_STATUS_VERSION");
    for (const auto& key : {"wallet_eligible", "wallet_locked", "settings_present", "enabled", "running", "autostart", "ready", "pool_ready"}) {
        if (!current.find_value("provider").find_value(key).isBool()) throw std::runtime_error("PAYMASTER_SETUP_STATUS_INCOMPLETE");
    }
    for (const auto& key : {"network", "wallet", "wallet_generation"}) {
        if (!expected.find_value(key).isStr() || !SetupMatches(expected.find_value(key), current.find_value(key))) throw std::runtime_error("PAYMASTER_SETUP_CONTEXT_CHANGED");
    }
    if (!current.find_value("provider").find_value("wallet_eligible").isTrue()) throw std::runtime_error("PAYMASTER_SETUP_WALLET_INELIGIBLE");
    const auto& id = expected.find_value("provider").find_value("provider_id");
    if (!id.isNull() && !SetupMatches(id, current.find_value("provider").find_value("provider_id"))) throw std::runtime_error("PAYMASTER_SETUP_IDENTITY_CHANGED");
}
void CheckSetupReply(const SetupStep& step, const UniValue& result)
{
    if (step.method == "createpaymasteridentity") {
        for (const auto& key : {"provider_id", "identity_key"}) {
            const auto& field = result.find_value(key);
            if (!field.isStr() || field.get_str().size() != 64 || !std::all_of(field.get_str().begin(), field.get_str().end(), [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) throw std::runtime_error("PAYMASTER_SETUP_IDENTITY_REPLY_INVALID");
        }
        if (!result.find_value("created_at").isNum() || result.find_value("created_at").getInt<int64_t>() <= 0) throw std::runtime_error("PAYMASTER_SETUP_IDENTITY_REPLY_INVALID");
    }
    const auto& value = step.result_field.empty() ? result : result.find_value(step.result_field);
    if (!result.isObject() || !SetupMatches(step.expected, value)) throw std::runtime_error("PAYMASTER_SETUP_REPLY_MISMATCH: " + step.method);
}
void CheckSetupSaved(const SetupStep& step, const UniValue& snapshot)
{
    const auto& provider = snapshot.find_value("provider");
    UniValue saved;
    if (step.method == "setpaymasterpolicy") {
        saved = provider.find_value("policy");
        // A fixed-fee draft omits the optional mode. A subset comparison
        // alone would accept a concurrent switch to estimated fees.
        const auto& estimate = saved.find_value("estimate_network_fee");
        if (!saved.isObject() || !ReviewedProviderPolicyHash(saved) ||
            (!estimate.isNull() && !estimate.isBool()) ||
            estimate.isTrue() != step.expected.find_value("estimate_network_fee").isTrue()) {
            throw std::runtime_error("PAYMASTER_SETUP_STATE_CHANGED: " + step.method);
        }
    } else if (step.method == "setpaymastersafetypolicy")
        saved = snapshot.find_value("safety").find_value("policy");
    else if (step.method == "setpaymasterliquiditypolicy")
        saved = provider.find_value("liquidity").find_value("policy");
    else if (step.method == "setpaymasterenabled" || step.method == "setpaymasterruntimesettings")
        saved = provider;
    else if (step.method == "stoppaymaster") {
        if (!provider.find_value("enabled").isFalse() || !provider.find_value("autostart").isFalse() || !provider.find_value("running").isFalse()) throw std::runtime_error("PAYMASTER_SETUP_PAUSE_NOT_SAVED");
        return;
    } else
        return;
    if (!SetupMatches(step.expected, saved)) throw std::runtime_error("PAYMASTER_SETUP_STATE_CHANGED: " + step.method);
}
bool SetupPoolNeeded(const UniValue& preview)
{
    const auto& id = preview.find_value("plan_id");
    if (!id.isStr() || id.get_str().size() != 64 || !std::all_of(id.get_str().begin(), id.get_str().end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) throw std::runtime_error("PAYMASTER_SETUP_POOL_PREVIEW_INCOMPLETE");
    for (const auto& key : {"total_output_satoshis", "total_carrier_cents", "maximum_fee_satoshis", "maximum_total_fee_satoshis"})
        if (preview.find_value(key).getInt<int64_t>() < 0) throw std::runtime_error("PAYMASTER_SETUP_POOL_PREVIEW_INVALID");
    bool needed{false};
    for (const auto& key : {"missing_admission_dgb_slots", "missing_operational_dgb_slots", "missing_admission_carrier_slots", "missing_operational_carrier_slots"}) {
        const auto count = preview.find_value(key).getInt<int64_t>();
        if (count < 0) throw std::runtime_error("PAYMASTER_SETUP_POOL_PREVIEW_INVALID");
        needed |= count != 0;
    }
    return needed;
}
static void CheckGuidedOffer(const UniValue& policy)
{
    if (IsMerchantProviderPolicy(policy)) throw std::runtime_error("PAYMASTER_MERCHANT_SETUP_REQUIRES_RPC");
}

void CheckSetupChoices(const SetupChoices& choices)
{
    CheckGuidedOffer(choices.policy);
    ProviderPolicy policy;
    for (const auto& model : choices.policy.find_value("funding_models").get_array().getValues()) {
        const auto name = model.get_str();
        const uint8_t bit = name == "user_paid" ? FUNDING_MODEL_USER_PAID : name == "sponsored" ? FUNDING_MODEL_SPONSORED : 0;
        if (!bit || (policy.funding_models & bit)) throw std::runtime_error("PAYMASTER_INVALID_FUNDING_MODELS");
        policy.funding_models |= bit;
    }
    const auto scope = choices.policy.find_value("sponsorship_scope").get_str();
    if (scope != "public" && scope != "restricted") throw std::runtime_error("PAYMASTER_INVALID_SPONSORSHIP_SCOPE");
    policy.sponsorship_scope = scope == "public" ? SponsorshipScope::PUBLIC : SponsorshipScope::RESTRICTED;
    policy.fee_rate_bps = choices.policy.find_value("fee_rate_bps").getInt<uint32_t>();
    policy.maximum_user_paid_service_fee = DDCents{
        choices.policy.find_value(
            "maximum_user_paid_service_fee_cents").getInt<int64_t>()};
    policy.min_payment = DDCents{choices.policy.find_value("min_amount_cents").getInt<int64_t>()};
    policy.max_payment = DDCents{choices.policy.find_value("max_amount_cents").getInt<int64_t>()};
    policy.quote_ttl = choices.policy.find_value("quote_ttl").getInt<int64_t>();
    const auto network_fee = ReadSetupNetworkFee(choices.policy);
    policy.maximum_network_fee = DGBSatoshis{network_fee.maximum_satoshis};
    if (network_fee.estimate) policy.version = ProviderPolicy::ESTIMATED_VERSION;
    std::string error;
    if (!CheckNewSponsorshipScope(policy.sponsorship_scope, error)) throw std::runtime_error(error);
    if (!ValidateProviderPolicy(policy, error)) throw std::runtime_error(error);

    const auto funding_limits = [](const UniValue& value) {
        FundingSafetyLimits limits;
        limits.maximum_network_fee_per_transaction = DGBSatoshis{value.find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>()};
        limits.maximum_reserved_network_fee = DGBSatoshis{value.find_value("maximum_reserved_network_fee_satoshis").getInt<int64_t>()};
        limits.maximum_network_fee_per_hour = DGBSatoshis{value.find_value("maximum_network_fee_per_hour_satoshis").getInt<int64_t>()};
        limits.maximum_network_fee_per_day = DGBSatoshis{value.find_value("maximum_network_fee_per_day_satoshis").getInt<int64_t>()};
        limits.maximum_completed_per_hour = value.find_value("maximum_completed_per_hour").getInt<uint32_t>();
        limits.maximum_completed_per_day = value.find_value("maximum_completed_per_day").getInt<uint32_t>();
        return limits;
    };
    ProviderSafetyPolicy safety;
    safety.user_paid = funding_limits(choices.safety.find_value("user_paid"));
    safety.public_sponsored = funding_limits(choices.safety.find_value("public_sponsored"));
    safety.restricted_sponsored = funding_limits(choices.safety.find_value("restricted_sponsored"));
    safety.maximum_active_quotes_total = choices.safety.find_value("maximum_active_quotes_total").getInt<uint32_t>();
    safety.maximum_active_quotes_per_netgroup = choices.safety.find_value("maximum_active_quotes_per_netgroup").getInt<uint32_t>();
    safety.maximum_active_quotes_per_recipient = choices.safety.find_value("maximum_active_quotes_per_recipient").getInt<uint32_t>();
    safety.maximum_quote_requests_per_netgroup_per_minute = choices.safety.find_value("maximum_quote_requests_per_netgroup_per_minute").getInt<uint32_t>();
    safety.updated_at = 1; // Presence required by Core; no persisted timestamp is changed.
    if (!ValidateProviderSafetyPolicy(safety, policy, error)) throw std::runtime_error(error);

    ProviderLiquidityPolicy liquidity;
    liquidity.automatic_replenishment = choices.liquidity.find_value("automatic_replenishment").get_bool();
    liquidity.paid_maintenance_approved = choices.liquidity.find_value("paid_maintenance_approved").get_bool();
    liquidity.target_admission_dgb = choices.liquidity.find_value("target_admission_dgb").getInt<uint16_t>();
    liquidity.target_operational_dgb = choices.liquidity.find_value("target_operational_dgb").getInt<uint16_t>();
    liquidity.target_admission_carriers = choices.liquidity.find_value("target_admission_carriers").getInt<uint16_t>();
    liquidity.target_operational_carriers = choices.liquidity.find_value("target_operational_carriers").getInt<uint16_t>();
    liquidity.maximum_maintenance_fee_per_transaction = DGBSatoshis{choices.liquidity.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>()};
    liquidity.maximum_maintenance_fee_per_hour = DGBSatoshis{choices.liquidity.find_value("maximum_maintenance_fee_per_hour_satoshis").getInt<int64_t>()};
    liquidity.maximum_maintenance_fee_per_day = DGBSatoshis{choices.liquidity.find_value("maximum_maintenance_fee_per_day_satoshis").getInt<int64_t>()};
    liquidity.updated_at = 1;
    if (!ValidateProviderLiquidityPolicy(liquidity, error) ||
        !CheckProviderTargets(ProviderLiquidityTargets(liquidity), policy, ProviderTargetRule::CONFIGURATION, error))
        throw std::runtime_error(error);

    const int admission = choices.pool.find_value("admission_dgb_slots").getInt<int>();
    const int operational = choices.pool.find_value("operational_dgb_slots").getInt<int>();
    const int carriers = choices.pool.find_value("admission_carrier_slots").getInt<int>();
    const int operational_carriers = choices.pool.find_value("operational_carrier_slots").getInt<int>();
    if (!CheckProviderTargets({admission, operational, carriers, operational_carriers}, policy,
                              ProviderTargetRule::CONFIGURATION, error))
        throw std::runtime_error(error);
    if (!choices.pool.find_value("maximum_fee_satoshis").isNull()) {
        const auto fee = choices.pool.find_value("maximum_fee_satoshis").getInt<int64_t>();
        if (fee <= 0 || fee > MAX_MONEY / 2) throw std::runtime_error("PAYMASTER_POOL_INVALID_FEE_LIMIT");
    }
    if (choices.operation_mode != "automatic" && choices.operation_mode != "manual") throw std::runtime_error("PAYMASTER_INVALID_OPERATION_MODE");
}
std::vector<SetupStep> BuildSetupPlan(const UniValue& snapshot, const SetupChoices& choices)
{
    CheckSetupContext(snapshot, snapshot);
    const auto recovery = SetupRecoveryIssue(snapshot.find_value("provider"));
    if (!recovery.empty()) throw std::runtime_error(recovery + ": review wallet recovery before changing setup; do not reset its checkpoint");
    const auto& provider = snapshot.find_value("provider");
    CheckGuidedOffer(provider.find_value("policy"));
    CheckSetupChoices(choices);
    const auto reviewed_hash = ReviewedProviderPolicyHash(provider.find_value("policy"));
    if (!reviewed_hash) throw std::runtime_error("PAYMASTER_SETUP_STATUS_INCOMPLETE");
    if (provider.find_value("provider_id").isNull() && !IsValidPaymasterDisplayName(choices.display_name))
        throw std::runtime_error("PAYMASTER_INVALID_DISPLAY_NAME");
    // Setup of an existing provider pauses it and saves new policy before it
    // can review new funding. With an earlier finite plan still open, that
    // review fails only afterwards and leaves the provider disabled with a plan
    // its new policy cannot execute. Refuse before any mutation instead. The
    // operator snapshot lists only open preparation records.
    if (provider.find_value("settings_present").isTrue()) {
        const auto& preparation = provider.find_value("preparation");
        if (!preparation.isNull() && !preparation.isArray()) throw std::runtime_error("PAYMASTER_SETUP_STATUS_INCOMPLETE");
        if (preparation.isArray() && !preparation.empty()) {
            throw std::runtime_error("PAYMASTER_SETUP_PREPARATION_PENDING: an earlier reserve-funding plan is still open. "
                                     "Enable the provider so it can finish, or cancel its uncreated preparation, before running setup again");
        }
    }
    std::vector<SetupStep> steps;
    auto add = [&](std::string method, const UniValue& input, const UniValue& expected, std::string field = {}, bool unlock = false) {
        SetupStep step;
        step.method = std::move(method);
        step.params.push_back(input);
        step.expected = expected;
        step.result_field = std::move(field);
        step.unlock = unlock;
        steps.push_back(std::move(step));
    };
    if (provider.find_value("settings_present").isTrue()) {
        UniValue stop{UniValue::VOBJ}, expected{UniValue::VOBJ};
        stop.pushKV("persistent", true);
        stop.pushKV("pause_setup", true);
        expected.pushKV("running", false);
        add("stoppaymaster", stop, expected);
    }
    if (provider.find_value("provider_id").isNull()) {
        UniValue expected{UniValue::VOBJ};
        expected.pushKV("display_name", choices.display_name);
        add("createpaymasteridentity", UniValue{choices.display_name}, expected, {}, true);
    }
    const auto& old_safety = snapshot.find_value("safety").find_value("policy");
    if (old_safety.isObject() && provider.find_value("policy").isObject()) {
        const auto bridge = SetupSafetyBridge(old_safety, choices.safety,
                                              provider.find_value("policy").find_value("maximum_network_fee_dgb_satoshis").getInt<int64_t>(),
                                              choices.policy.find_value("maximum_network_fee_dgb_satoshis").getInt<int64_t>());
        add("setpaymastersafetypolicy", bridge, bridge);
    }
    add("setpaymasterpolicy", choices.policy, choices.policy);
    steps.back().params.push_back(*reviewed_hash);
    add("setpaymastersafetypolicy", choices.safety, choices.safety);
    // Recurring refill must not create the initial pool before the operator
    // approves the exact finite funding plan. Save the targets with refill
    // paused; the chosen refill approval is saved only after that funding
    // step, so a declined or interrupted funding review leaves refill off.
    const bool refill_requested{choices.liquidity.find_value("automatic_replenishment").isTrue() ||
                                choices.liquidity.find_value("paid_maintenance_approved").isTrue()};
    auto paused_liquidity = choices.liquidity;
    if (refill_requested) {
        paused_liquidity.pushKV("automatic_replenishment", false);
        paused_liquidity.pushKV("paid_maintenance_approved", false);
    }
    add("setpaymasterliquiditypolicy", paused_liquidity, paused_liquidity);
    // SetupWorkflow inserts exact preview/approval/execution before these final steps.
    SetupStep pool;
    pool.method = "preparepaymasterpool";
    auto pool_options = choices.pool;
    if (pool_options.find_value("maximum_fee_satoshis").isNull()) pool_options.pushKV("maximum_fee_satoshis", SetupFundingFee(snapshot));
    pool.params.push_back(pool_options);
    steps.push_back(pool);
    if (refill_requested) add("setpaymasterliquiditypolicy", choices.liquidity, choices.liquidity);
    UniValue runtime{UniValue::VOBJ};
    runtime.pushKV("operation_mode", choices.operation_mode);
    runtime.pushKV("autostart", choices.autostart.value_or(provider.find_value("autostart").isTrue()));
    add("setpaymasterruntimesettings", runtime, runtime);
    UniValue enabled{UniValue::VOBJ};
    enabled.pushKV("enabled", choices.enabled);
    add("setpaymasterenabled", UniValue{choices.enabled}, enabled);
    return steps;
}

bool SetupFundingWithinApproval(const UniValue& approved, const UniValue& current)
{
    try {
        for (const char* key : {"admission_dgb_satoshis_each", "operational_dgb_satoshis_each", "carrier_cents_each", "maximum_fee_satoshis",
                               "admission_dgb_slots", "operational_dgb_slots", "admission_carrier_slots", "operational_carrier_slots"}) {
            if (!approved.find_value(key).isNum() || approved.find_value(key).getInt<int64_t>() != current.find_value(key).getInt<int64_t>()) return false;
        }
        for (const char* key : {"total_output_satoshis", "total_carrier_cents", "maximum_total_fee_satoshis",
                               "missing_admission_dgb_slots", "missing_operational_dgb_slots", "missing_admission_carrier_slots", "missing_operational_carrier_slots"}) {
            const auto actual = current.find_value(key).getInt<int64_t>();
            if (actual < 0 || actual > approved.find_value(key).getInt<int64_t>()) return false;
        }
        return true;
    } catch (const std::exception&) { return false; }
}

namespace {
bool SetupHash(const UniValue& value)
{
    return value.isStr() && value.get_str().size() == 64 &&
        value.get_str() != std::string(64, '0') &&
        std::all_of(value.get_str().begin(), value.get_str().end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
}

void CheckWorkflowFundingPreview(const UniValue& preview)
{
    if (!preview.isObject() || !SetupHash(preview.find_value("plan_id")) ||
        !preview.find_value("executed").isFalse() || !preview.find_value("accepted").isFalse() ||
        !preview.find_value("cancelled").isFalse() || !preview.find_value("preparation").isArray())
        throw std::runtime_error("PAYMASTER_SETUP_POOL_PREVIEW_INCOMPLETE");
    for (const char* key : {"maximum_fee_satoshis", "maximum_total_fee_satoshis",
                           "admission_dgb_slots", "operational_dgb_slots", "admission_carrier_slots", "operational_carrier_slots",
                           "missing_admission_dgb_slots", "missing_operational_dgb_slots", "missing_admission_carrier_slots", "missing_operational_carrier_slots",
                           "admission_dgb_satoshis_each", "operational_dgb_satoshis_each", "carrier_cents_each", "total_output_satoshis", "total_carrier_cents"}) {
        if (!preview.find_value(key).isNum() || preview.find_value(key).getInt<int64_t>() < 0)
            throw std::runtime_error("PAYMASTER_SETUP_POOL_PREVIEW_INCOMPLETE");
    }
}
} // namespace

std::optional<std::string> ReviewedProviderPolicyHash(const UniValue& policy)
{
    if (policy.isNull()) return std::string(64, '0');
    const auto& hash = policy.find_value("policy_hash");
    if (!SetupHash(hash)) return std::nullopt;
    return hash.get_str();
}

SetupWorkflow::SetupWorkflow(const UniValue& snapshot, const SetupChoices& choices, UniValue reviewed_funding)
    : m_steps(BuildSetupPlan(snapshot, choices)), m_snapshot(snapshot),
      m_approved_funding(std::move(reviewed_funding))
{
}

void SetupWorkflow::RequirePhase(Phase phase) const
{
    if (m_phase != phase) throw std::runtime_error("PAYMASTER_SETUP_UNEXPECTED_EFFECT");
}

SetupWorkflow::Effect SetupWorkflow::Next() const
{
    if (m_phase == Phase::COMPLETE) return {EffectKind::COMPLETE, {}, {}};
    if (m_phase == Phase::OBSERVE) {
        SetupStep call;
        call.method = "getpaymasteroperatorinfo";
        return {EffectKind::OBSERVE, std::move(call), {}};
    }
    auto call = m_steps.at(m_step);
    if (m_phase == Phase::REVIEW) return {EffectKind::REVIEW_FUNDING, {}, m_funding};
    if (m_phase == Phase::PREVIEW) return {EffectKind::PREVIEW_FUNDING, std::move(call), {}};
    if (m_phase == Phase::FUNDING) {
        auto options = call.params[0];
        options.pushKV("execute", true);
        options.pushKV("plan_id", m_funding.find_value("plan_id"));
        call.params = UniValue{UniValue::VARR};
        call.params.push_back(std::move(options));
        call.unlock = true;
    }
    return {EffectKind::CALL, std::move(call), {}};
}

void SetupWorkflow::VerifyStep(const UniValue& snapshot) const
{
    const auto& step = m_steps.at(m_step);
    if (step.method == "createpaymasteridentity") {
        const auto& provider = snapshot.find_value("provider");
        if (!SetupHash(provider.find_value("provider_id")) ||
            !SetupMatches(step.expected.find_value("display_name"), provider.find_value("display_name")))
            throw std::runtime_error("PAYMASTER_SETUP_IDENTITY_CHANGED");
    } else {
        CheckSetupSaved(step, snapshot);
    }
}

bool SetupWorkflow::StepAlreadySaved(const UniValue& snapshot) const
{
    try {
        VerifyStep(snapshot);
        return true;
    } catch (const std::exception&) { return false; }
}

void SetupWorkflow::Observe(const UniValue& snapshot)
{
    RequirePhase(Phase::OBSERVE);
    CheckSetupContext(m_snapshot, snapshot);
    // A concurrent RPC can change the offer after review or during a retry.
    CheckGuidedOffer(snapshot.find_value("provider").find_value("policy"));
    if (m_step > 0) CheckSetupSaved(m_steps.at(m_step - 1), snapshot);
    const bool reconciled = m_reconcile_call && StepAlreadySaved(snapshot);
    // Reject a stale review before pausing service or touching its limits.
    // A verified or reconciled policy write has already changed the hash.
    const auto next = m_steps.begin() + m_step + (m_verify_reply || reconciled ? 1 : 0);
    const auto offer = std::find_if(m_steps.begin(), m_steps.end(), [](const auto& step) { return step.method == "setpaymasterpolicy"; });
    if (offer < next) {
        // Later funding and enable steps still depend on the exact new offer.
        CheckSetupSaved(*offer, snapshot);
    } else if (offer != m_steps.end() && ReviewedProviderPolicyHash(snapshot.find_value("provider").find_value("policy")) != offer->params[1].get_str()) {
        throw std::runtime_error("PAYMASTER_PROVIDER_POLICY_CHANGED");
    }
    if (m_verify_reply) VerifyStep(snapshot);
    m_snapshot = snapshot;
    if (m_verify_reply || reconciled) ++m_step;
    m_verify_reply = m_reconcile_call = false;
    m_phase = m_step == m_steps.size() ? Phase::COMPLETE :
        m_steps.at(m_step).method == "preparepaymasterpool" ? Phase::PREVIEW : Phase::CALL;
}

void SetupWorkflow::AcceptReply(const UniValue& reply)
{
    if (m_phase == Phase::FUNDING) {
        if (!reply.find_value("accepted").isTrue() ||
            !SetupMatches(m_funding.find_value("plan_id"), reply.find_value("plan_id")))
            throw std::runtime_error("PAYMASTER_SETUP_FUNDING_REPLY_MISMATCH");
        m_uncertain_funding = {};
    } else {
        RequirePhase(Phase::CALL);
        const auto& step = m_steps.at(m_step);
        CheckSetupReply(step, reply);
        if (step.method == "createpaymasteridentity") {
            auto provider = m_snapshot.find_value("provider");
            provider.pushKV("provider_id", reply.find_value("provider_id"));
            m_snapshot.pushKV("provider", std::move(provider));
        }
    }
    m_verify_reply = true;
    m_phase = Phase::OBSERVE;
}

bool SetupWorkflow::FundingAlreadySaved(const UniValue& preview) const
{
    if (!m_uncertain_funding.isObject()) return false;
    bool dgb = m_uncertain_funding.find_value("total_output_satoshis").getInt<int64_t>() == 0;
    bool dd = m_uncertain_funding.find_value("total_carrier_cents").getInt<int64_t>() == 0;
    for (const auto& record : preview.find_value("preparation").getValues()) {
        if (!SetupMatches(m_uncertain_funding.find_value("plan_id"), record.find_value("plan_id"))) continue;
        const auto& state = record.find_value("state");
        if (!state.isStr() || (state.get_str() != "pending_creation" && state.get_str() != "pending_confirmation" &&
            state.get_str() != "complete" && state.get_str() != "conflict") ||
            !SetupMatches(m_uncertain_funding.find_value("maximum_fee_satoshis"), record.find_value("maximum_fee_satoshis")))
            throw std::runtime_error("PAYMASTER_SETUP_FUNDING_STATE_CHANGED");
        const auto& asset = record.find_value("asset");
        if (!asset.isStr()) throw std::runtime_error("PAYMASTER_SETUP_FUNDING_STATE_CHANGED");
        if (asset.get_str() == "dgb") dgb = true;
        else if (asset.get_str() == "dd_carrier") dd = true;
        else throw std::runtime_error("PAYMASTER_SETUP_FUNDING_STATE_CHANGED");
    }
    return dgb && dd;
}

void SetupWorkflow::AcceptFundingPreview(const UniValue& preview)
{
    RequirePhase(Phase::PREVIEW);
    CheckWorkflowFundingPreview(preview);
    if (!SetupPoolNeeded(preview) || FundingAlreadySaved(preview)) {
        m_verify_reply = true;
        m_phase = Phase::OBSERVE;
        m_uncertain_funding = {};
        return;
    }
    m_funding = preview;
    m_phase = SetupFundingWithinApproval(m_approved_funding, preview) ? Phase::FUNDING : Phase::REVIEW;
}

void SetupWorkflow::ReviewFunding(bool approved)
{
    RequirePhase(Phase::REVIEW);
    if (!approved) {
        m_funding = m_approved_funding = {};
        m_phase = Phase::OBSERVE;
        throw std::runtime_error("PAYMASTER_SETUP_FUNDING_NOT_APPROVED");
    }
    m_approved_funding = m_funding;
    m_phase = Phase::FUNDING;
}

void SetupWorkflow::Retry()
{
    if (m_phase == Phase::COMPLETE) return;
    if (m_phase == Phase::FUNDING) {
        m_uncertain_funding = m_funding;
        // A dispatched funding effect may have committed. Reconcile that
        // exact saved plan before considering another execution or approval.
        m_approved_funding = {};
    }
    if (m_phase == Phase::CALL) m_reconcile_call = true;
    // Earlier configuration or read failures leave the frozen review valid.
    // Its scope is still checked against a fresh preview before any funding.
    m_funding = {};
    m_phase = Phase::OBSERVE;
}
} // namespace DigiDollar::Paymaster
