// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#include <paymaster/provider.h>

#include <consensus/amount.h>
#include <paymaster/directory.h>
#include <paymaster/txbuilder.h>
#include <policy/feerate.h>
#include <policy/policy.h>

#include <limits>

namespace DigiDollar::Paymaster {
namespace {
constexpr size_t MAX_BUDGET_LEDGER_ENTRIES{8192};
constexpr size_t MAX_QUOTE_REQUEST_EVENTS{8192};
bool LimitsDisabled(const FundingSafetyLimits& limits)
{
    return limits.maximum_network_fee_per_transaction.value == 0 &&
           limits.maximum_reserved_network_fee.value == 0 &&
           limits.maximum_network_fee_per_hour.value == 0 &&
           limits.maximum_network_fee_per_day.value == 0 &&
           limits.maximum_completed_per_hour == 0 &&
           limits.maximum_completed_per_day == 0;
}
} // namespace

bool ValidateProviderFundingSafetyLimits(const FundingSafetyLimits& limits,
                                 bool required,
                                 DGBSatoshis advertised_maximum,
                                 std::string& error)
{
    if (LimitsDisabled(limits)) {
        if (required) error = "PAYMASTER_SAFETY_LIMITS_REQUIRED";
        return !required;
    }
    if (limits.maximum_network_fee_per_transaction.value <= 0 ||
        !MoneyRange(limits.maximum_network_fee_per_transaction.value) ||
        !MoneyRange(limits.maximum_reserved_network_fee.value) ||
        !MoneyRange(limits.maximum_network_fee_per_hour.value) ||
        !MoneyRange(limits.maximum_network_fee_per_day.value) ||
        limits.maximum_network_fee_per_transaction.value > advertised_maximum.value ||
        limits.maximum_reserved_network_fee.value <
            limits.maximum_network_fee_per_transaction.value ||
        limits.maximum_network_fee_per_hour.value <
            limits.maximum_network_fee_per_transaction.value ||
        limits.maximum_network_fee_per_day.value <
            limits.maximum_network_fee_per_hour.value ||
        limits.maximum_completed_per_hour == 0 ||
        limits.maximum_completed_per_day < limits.maximum_completed_per_hour) {
        error = "PAYMASTER_INVALID_SAFETY_LIMITS";
        return false;
    }
    return true;
}

bool ValidateProviderSafetyQuoteLimits(const ProviderSafetyPolicy& safety, std::string& error)
{
    if (safety.version != ProviderSafetyPolicy::CURRENT_VERSION || safety.updated_at <= 0) {
        error = "PAYMASTER_INVALID_SAFETY_POLICY";
        return false;
    }
    if (safety.maximum_active_quotes_total == 0 ||
        safety.maximum_active_quotes_total > MAX_BUDGET_LEDGER_ENTRIES ||
        safety.maximum_active_quotes_per_netgroup == 0 ||
        safety.maximum_active_quotes_per_recipient == 0 ||
        safety.maximum_quote_requests_per_netgroup_per_minute == 0 ||
        safety.maximum_quote_requests_per_netgroup_per_minute > MAX_QUOTE_REQUEST_EVENTS ||
        safety.maximum_active_quotes_per_netgroup > safety.maximum_active_quotes_total ||
        safety.maximum_active_quotes_per_recipient > safety.maximum_active_quotes_total) {
        error = "PAYMASTER_INVALID_SAFETY_QUOTE_LIMITS";
        return false;
    }
    return true;
}

bool PolicyAllowsFundingModel(const ProviderPolicy& policy, FundingModel model)
{
    if (model != FundingModel::USER_PAID && model != FundingModel::SPONSORED) return false;
    const uint8_t bit{static_cast<uint8_t>(1U << static_cast<uint8_t>(model))};
    return (policy.funding_models & bit) != 0;
}

bool CheckNewSponsorshipScope(SponsorshipScope scope, std::string& error)
{
    error.clear();
    if (scope == SponsorshipScope::PUBLIC) return true;
    error = scope == SponsorshipScope::RESTRICTED
        ? "PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED"
        : "PAYMASTER_INVALID_SPONSORSHIP_SCOPE";
    return false;
}

bool ValidateProviderPolicy(const ProviderPolicy& policy, std::string& error)
{
    error.clear();
    if (!ProviderPolicy::SupportsVersion(policy.version) || policy.funding_models == 0 ||
        (policy.funding_models & ~FUNDING_MODEL_ALL) != 0) {
        error = "PAYMASTER_INVALID_FUNDING_MODELS";
        return false;
    }
    if ((policy.sponsorship_scope != SponsorshipScope::PUBLIC && policy.sponsorship_scope != SponsorshipScope::RESTRICTED) ||
        (policy.UsesMerchantVouchers() && !policy.UsesMerchantTariff() && policy.sponsorship_scope != SponsorshipScope::RESTRICTED) ||
        (policy.UsesMerchantTariff() && policy.sponsorship_scope != SponsorshipScope::PUBLIC)) {
        error = "PAYMASTER_INVALID_SPONSORSHIP_SCOPE";
        return false;
    }
    if (policy.sponsorship_scope == SponsorshipScope::RESTRICTED &&
        (policy.funding_models != FUNDING_MODEL_SPONSORED ||
         policy.fee_rate_bps != 0 ||
         policy.maximum_user_paid_service_fee.value != 0)) {
        error = "PAYMASTER_INVALID_RESTRICTED_POLICY";
        return false;
    }
    if (policy.UsesMerchantTariff() && (policy.funding_models != FUNDING_MODEL_USER_PAID || policy.fee_rate_bps < 20)) {
        error = "PAYMASTER_INVALID_MERCHANT_TARIFF";
        return false;
    }
    if (!PolicyAllowsFundingModel(policy, FundingModel::USER_PAID) &&
        (policy.fee_rate_bps != 0 ||
         policy.maximum_user_paid_service_fee.value != 0)) {
        error = "PAYMASTER_SPONSORED_FEE";
        return false;
    }
    if (policy.fee_rate_bps > MAX_RATE_BPS || policy.fee_rate_bps % 10 != 0) {
        error = "PAYMASTER_INVALID_RATE";
        return false;
    }
    if (policy.min_payment.value < 100 || policy.max_payment.value > MAX_DD_OUTPUT_CENTS ||
        policy.min_payment.value > policy.max_payment.value) {
        error = "PAYMASTER_INVALID_PAYMENT_RANGE";
        return false;
    }
    if (policy.maximum_user_paid_service_fee.value < 0 ||
        policy.maximum_user_paid_service_fee.value > MAX_DD_OUTPUT_CENTS ||
        (policy.version == ProviderPolicy::LEGACY_VERSION &&
         policy.maximum_user_paid_service_fee.value != 0)) {
        error = "PAYMASTER_INVALID_SERVICE_FEE_CAP";
        return false;
    }
    if (policy.quote_ttl <= 0 || policy.quote_ttl > MAX_QUOTE_TTL_SECONDS) {
        error = "PAYMASTER_INVALID_QUOTE_TTL";
        return false;
    }
    if (policy.maximum_network_fee.value <= 0 ||
        !MoneyRange(policy.maximum_network_fee.value)) {
        error = "PAYMASTER_INVALID_NETWORK_FEE_CAP";
        return false;
    }
    if (policy.EstimatesNetworkFee() &&
        MinimumProviderOperationalDGBValue(policy) == std::numeric_limits<int64_t>::max()) {
        error = "PAYMASTER_INVALID_NETWORK_FEE_CAP";
        return false;
    }
    return true;
}

std::optional<DGBSatoshis> GetProviderNetworkFee(const ProviderPolicy& policy, std::string& error)
{
    if (!ValidateProviderPolicy(policy, error)) return std::nullopt;
    return GetProviderNetworkFee(policy.maximum_network_fee, error);
}

std::optional<DGBSatoshis> GetProviderNetworkFee(DGBSatoshis maximum_network_fee, std::string& error)
{
    if (!MoneyRange(maximum_network_fee.value) || maximum_network_fee.value < MIN_PAYMASTER_TX_FEE) {
        error = "PAYMASTER_NETWORK_FEE_CAP_TOO_LOW";
        return std::nullopt;
    }
    error.clear();
    return DGBSatoshis{MIN_PAYMASTER_TX_FEE};
}

static CAmount ProviderOperationalDGBChangeDust()
{
    static const CAmount threshold = GetDustThreshold(
        CTxOut{0, CScript{} << OP_1 << std::vector<unsigned char>(32)},
        CFeeRate{DUST_RELAY_TX_FEE});
    return threshold;
}

int64_t MinimumProviderOperationalDGBValue(DGBSatoshis maximum_network_fee)
{
    std::string error;
    const auto fee = GetProviderNetworkFee(maximum_network_fee, error);
    if (!fee) return std::numeric_limits<int64_t>::max();

    const int64_t minimum = std::max(MIN_ADMISSION_DGB_SATOSHIS, maximum_network_fee.value);
    return minimum == fee->value ? minimum : std::max(minimum, fee->value + ProviderOperationalDGBChangeDust());
}

bool IsProviderOperationalDGBValue(DGBSatoshis value, DGBSatoshis maximum_network_fee)
{
    std::string error;
    const auto fee = GetProviderNetworkFee(maximum_network_fee, error);
    if (!fee || value.value < std::max(MIN_ADMISSION_DGB_SATOSHIS, maximum_network_fee.value) ||
        !MoneyRange(value.value)) return false;
    return value.value == fee->value || value.value - fee->value >= ProviderOperationalDGBChangeDust();
}

int64_t MinimumProviderOperationalDGBValue(const ProviderPolicy& policy)
{
    if (!policy.EstimatesNetworkFee()) return MinimumProviderOperationalDGBValue(policy.maximum_network_fee);
    const CAmount cap = policy.maximum_network_fee.value;
    const CAmount dust = ProviderOperationalDGBChangeDust();
    if (cap < MIN_PAYMASTER_TX_FEE || cap > MAX_MONEY - dust) return std::numeric_limits<int64_t>::max();
    return cap + dust;
}

bool IsProviderOperationalDGBValue(DGBSatoshis value, const ProviderPolicy& policy)
{
    if (!policy.EstimatesNetworkFee()) return IsProviderOperationalDGBValue(value, policy.maximum_network_fee);
    return MoneyRange(value.value) && value.value >= MinimumProviderOperationalDGBValue(policy);
}

bool CheckProviderTargets(const ProviderPoolTargets& targets, bool user_paid,
                          ProviderTargetRule rule, std::string& error)
{
    error.clear();
    constexpr int required{static_cast<int>(REQUIRED_ADMISSION_SLOTS)};
    const auto in_range = [](int value, int minimum) {
        return value >= minimum && value <= MAX_PROVIDER_POOL_TARGET_SLOTS;
    };
    // Operational carriers are only usable after admission proofs, so a
    // carrier pool is either absent or has every admission carrier.
    const bool carriers_paired = targets.admission_carriers == 0
        ? targets.operational_carriers == 0
        : targets.admission_carriers >= required;
    if (!in_range(targets.admission, required) || !in_range(targets.operational, 1) ||
        !in_range(targets.admission_carriers, 0) || !in_range(targets.operational_carriers, 0) ||
        !carriers_paired) {
        error = "PAYMASTER_INVALID_POOL_TARGET";
        return false;
    }
    if (rule == ProviderTargetRule::STRUCTURE) return true;
    if (user_paid && (targets.admission_carriers < required || targets.operational_carriers < 1)) {
        error = "PAYMASTER_USER_PAID_REQUIRES_CARRIER_POOL";
        return false;
    }
    if (rule == ProviderTargetRule::CONFIGURATION && !user_paid &&
        (targets.admission_carriers != 0 || targets.operational_carriers != 0)) {
        error = "PAYMASTER_SPONSORED_POOL_HAS_CARRIERS";
        return false;
    }
    return true;
}

bool CheckProviderTargets(const ProviderPoolTargets& targets, const ProviderPolicy& policy,
                          ProviderTargetRule rule, std::string& error)
{
    return CheckProviderTargets(targets, PolicyAllowsFundingModel(policy, FundingModel::USER_PAID),
                                rule, error);
}

ProviderPoolTargets ProviderLiquidityTargets(const ProviderLiquidityPolicy& policy)
{
    return {policy.target_admission_dgb, policy.target_operational_dgb,
            policy.target_admission_carriers, policy.target_operational_carriers};
}

bool ValidateProviderSafetyPolicy(const ProviderSafetyPolicy& safety,
                                  const ProviderPolicy& advertised,
                                  std::string& error)
{
    error.clear();
    std::string policy_error;
    if (!ValidateProviderPolicy(advertised, policy_error)) {
        error = policy_error.empty() ? "PAYMASTER_INVALID_SAFETY_POLICY" : policy_error;
        return false;
    }
    if (!ValidateProviderSafetyQuoteLimits(safety, error)) return false;
    const bool user_paid = PolicyAllowsFundingModel(advertised, FundingModel::USER_PAID);
    const bool sponsored = PolicyAllowsFundingModel(advertised, FundingModel::SPONSORED);
    const bool public_sponsored = sponsored &&
                                  advertised.sponsorship_scope == SponsorshipScope::PUBLIC;
    const bool restricted_sponsored = sponsored &&
                                      advertised.sponsorship_scope == SponsorshipScope::RESTRICTED;
    if (!ValidateProviderFundingSafetyLimits(safety.user_paid, user_paid,
                                     advertised.maximum_network_fee, error) ||
        !ValidateProviderFundingSafetyLimits(safety.public_sponsored, public_sponsored,
                                     advertised.maximum_network_fee, error) ||
        !ValidateProviderFundingSafetyLimits(safety.restricted_sponsored, restricted_sponsored,
                                     advertised.maximum_network_fee, error)) {
        return false;
    }
    return true;
}

bool ValidateProviderLiquidityPolicy(const ProviderLiquidityPolicy& policy,
                                     std::string& error)
{
    const bool pool_targets_valid = CheckProviderTargets(
        ProviderLiquidityTargets(policy), /*user_paid=*/false, ProviderTargetRule::STRUCTURE, error);
    const bool finite_limits =
        policy.maximum_maintenance_fee_per_transaction.value > 0 &&
        policy.maximum_maintenance_fee_per_hour.value >=
            policy.maximum_maintenance_fee_per_transaction.value &&
        policy.maximum_maintenance_fee_per_day.value >=
            policy.maximum_maintenance_fee_per_hour.value;
    if (policy.version != ProviderLiquidityPolicy::CURRENT_VERSION ||
        policy.updated_at <= 0 ||
        !pool_targets_valid ||
        !MoneyRange(policy.maximum_maintenance_fee_per_transaction.value) ||
        !MoneyRange(policy.maximum_maintenance_fee_per_hour.value) ||
        !MoneyRange(policy.maximum_maintenance_fee_per_day.value) ||
        (policy.paid_maintenance_approved && !finite_limits)) {
        error = "PAYMASTER_INVALID_LIQUIDITY_POLICY";
        return false;
    }
    return true;
}

bool ProviderLiquidityTargetsSatisfyPolicy(
    const ProviderLiquidityPolicy& liquidity_policy,
    const ProviderPolicy& provider_policy)
{
    // RELEASE_SLOT may store a USER_PAID offer whose last operational carrier
    // was released. That state is valid but not startable until the operator
    // raises the target again; sponsored-only offers need no DD carriers.
    std::string error;
    return ValidateProviderLiquidityPolicy(liquidity_policy, error) &&
           ValidateProviderPolicy(provider_policy, error) &&
           CheckProviderTargets(ProviderLiquidityTargets(liquidity_policy), provider_policy,
                                ProviderTargetRule::READINESS, error);
}
} // namespace DigiDollar::Paymaster
