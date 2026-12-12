// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Provider policy, pool lifecycle, and wallet-local economic safety limits.
 * Budget reservations are conservative before signing and become consumption
 * only with a durable commit; finite per-transfer and rolling limits can never
 * be overridden by a remote request.
 */

#include <paymaster/provider.h>
#include <paymaster/sponsorship.h>

#include <consensus/amount.h>
#include <crypto/hmac_sha256.h>
#include <hash.h>
#include <paymaster/directory.h>
#include <paymaster/protocol.h>
#include <paymaster/psbt.h>
#include <paymaster/reservation.h>
#include <paymaster/wire.h>
#include <script/standard.h>
#include <streams.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <set>

namespace DigiDollar::Paymaster {
namespace {

static constexpr int64_t SAFETY_HOUR_SECONDS{60 * 60};
static constexpr int64_t SAFETY_DAY_SECONDS{PROVIDER_BUDGET_WINDOW_SECONDS};
static constexpr int64_t QUOTE_REQUEST_WINDOW_SECONDS{60};
static constexpr size_t MAX_BUDGET_LEDGER_ENTRIES{8192};
static constexpr size_t MAX_QUOTE_REQUEST_EVENTS{8192};
static constexpr size_t MAX_CAPACITY_ADMISSION_EVENTS{8192};

bool ValidRecipientBuckets(Span<const uint256> buckets)
{
    return !buckets.empty() && buckets.size() <= MAX_PAYMENT_BATCH_RECIPIENTS &&
           std::none_of(buckets.begin(), buckets.end(), [](const uint256& bucket) { return bucket.IsNull(); }) &&
           std::set<uint256>(buckets.begin(), buckets.end()).size() == buckets.size();
}

bool AddAmount(int64_t& total, int64_t value)
{
    if (value < 0 || total > std::numeric_limits<int64_t>::max() - value) return false;
    total += value;
    return true;
}

bool CheckClientFeeAmount(DDCents fee, DDCents maximum, std::string& error)
{
    if (fee.value < 0 || fee.value > maximum.value) {
        error = "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED";
        return false;
    }
    return true;
}

template <typename T>
uint256 CanonicalObjectHash(const T& object)
{
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << object;
    return Hash(MakeUCharSpan(stream));
}

bool ValidBudgetClass(FundingModel model, SponsorshipScope scope)
{
    if (model != FundingModel::USER_PAID && model != FundingModel::SPONSORED) return false;
    if (scope != SponsorshipScope::PUBLIC && scope != SponsorshipScope::RESTRICTED) return false;
    return model != FundingModel::USER_PAID || scope == SponsorshipScope::PUBLIC;
}

bool SameBudgetClass(const ProviderBudgetReservation& reservation,
                     FundingModel model,
                     SponsorshipScope scope)
{
    return reservation.funding_model == model &&
           (model != FundingModel::SPONSORED || reservation.sponsorship_scope == scope);
}

int64_t EffectiveAccountingTime(int64_t now, int64_t high_water)
{
    return std::max(now, high_water);
}

bool RetainProviderReservation(const ProviderBudgetReservation& reservation, int64_t now)
{
    return reservation.state == BudgetReservationState::RESERVED ||
           reservation.HasReplacementLiability() ||
           !TimeDeltaExceeds(now, reservation.updated_at, SAFETY_DAY_SECONDS);
}

void PruneProviderLedger(ProviderBudgetLedger& ledger, int64_t now)
{
    ledger.reservations.erase(
        std::remove_if(ledger.reservations.begin(), ledger.reservations.end(),
                       [now](const ProviderBudgetReservation& reservation) {
                           return !RetainProviderReservation(reservation, now);
                       }),
        ledger.reservations.end());
    ledger.quote_requests.erase(
        std::remove_if(ledger.quote_requests.begin(), ledger.quote_requests.end(),
                       [now](const ProviderQuoteRequestEvent& event) {
                           return TimeDeltaExceeds(now, event.admitted_at,
                                                   QUOTE_REQUEST_WINDOW_SECONDS - 1);
                       }),
        ledger.quote_requests.end());
    ledger.capacity_admissions.erase(
        std::remove_if(
            ledger.capacity_admissions.begin(),
            ledger.capacity_admissions.end(),
            [now](const ProviderCapacityAdmission& admission) {
                return admission.state != CapacityAdmissionState::RESERVED &&
                       TimeDeltaExceeds(now, admission.updated_at,
                                        SAFETY_DAY_SECONDS);
            }),
        ledger.capacity_admissions.end());
}

void PruneProviderMaintenanceLedger(ProviderMaintenanceLedger& ledger,
                                    int64_t now)
{
    ledger.records.erase(
        std::remove_if(
            ledger.records.begin(), ledger.records.end(),
            [now](const ProviderMaintenanceRecord& record) {
                const bool terminal =
                    record.state == ProviderMaintenanceState::CONFIRMED ||
                    record.state == ProviderMaintenanceState::CONFLICT_SETTLED ||
                    record.state == ProviderMaintenanceState::RELEASED ||
                    (record.state == ProviderMaintenanceState::FAILED &&
                     !record.HasUnresolvedTransaction());
                return terminal &&
                       TimeDeltaExceeds(now, record.updated_at,
                                        SAFETY_DAY_SECONDS);
            }),
        ledger.records.end());
}

bool CheckMaintenanceFeeLimits(const ProviderMaintenanceBudgetUsage& usage,
                               const ProviderLiquidityPolicy& policy,
                               DGBSatoshis maximum_fee, std::string& error)
{
    int64_t hour_total{maximum_fee.value};
    int64_t day_total{maximum_fee.value};
    if (!AddAmount(hour_total, usage.total_last_hour.value) ||
        !AddAmount(day_total, usage.total_last_day.value)) {
        error = "PAYMASTER_MAINTENANCE_BUDGET_OVERFLOW";
        return false;
    }
    if (hour_total > policy.maximum_maintenance_fee_per_hour.value ||
        day_total > policy.maximum_maintenance_fee_per_day.value) {
        error = "PAYMASTER_MAINTENANCE_LIMIT_EXHAUSTED";
        return false;
    }
    return true;
}

void PruneClientLedger(ClientFeeLedger& ledger, int64_t now)
{
    ledger.reservations.erase(
        std::remove_if(ledger.reservations.begin(), ledger.reservations.end(),
                       [now](const ClientFeeReservation& reservation) {
                           return reservation.state != BudgetReservationState::RESERVED &&
                                  TimeDeltaExceeds(now, reservation.updated_at, SAFETY_DAY_SECONDS);
                       }),
        ledger.reservations.end());
}

} // namespace

bool ValidateClientSafetyPolicy(const ClientSafetyPolicy& policy, std::string& error)
{
    error.clear();
    if ((policy.version != 1 && policy.version != ClientSafetyPolicy::CURRENT_VERSION) || policy.updated_at <= 0 ||
        policy.maximum_service_fee_bps < -1 || policy.maximum_service_fee_bps > 10000 ||
        (policy.version == 1 && policy.maximum_service_fee_bps != -1) ||
        policy.maximum_service_fee_per_transaction.value < 0 ||
        policy.maximum_service_fee_per_transaction.value > MAX_DD_OUTPUT_CENTS ||
        policy.maximum_service_fee_per_day.value <
            policy.maximum_service_fee_per_transaction.value ||
        policy.maximum_service_fee_per_day.value > MAX_DD_OUTPUT_CENTS) {
        error = "PAYMASTER_INVALID_CLIENT_SAFETY_POLICY";
        return false;
    }
    return true;
}

bool CheckClientServiceFee(const ClientSafetyPolicy& policy, DDCents recipient_amount,
                           DDCents service_fee, std::string& error)
{
    if (!ValidateClientSafetyPolicy(policy, error)) return false;
    if (recipient_amount.value <= 0 || recipient_amount.value > std::numeric_limits<int64_t>::max() / 10000) {
        error = "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED";
        return false;
    }
    if (!CheckClientFeeAmount(service_fee, policy.maximum_service_fee_per_transaction, error)) return false;
    // Bounds above keep both products within int64_t. Do not round the allowance
    // up: a one-cent fee on one DD is 1%, even if advertised as a lower rate.
    if (policy.maximum_service_fee_bps >= 0 &&
        service_fee.value * 10000 > recipient_amount.value * policy.maximum_service_fee_bps) {
        error = "PAYMASTER_CLIENT_PERCENTAGE_FEE_LIMIT_EXCEEDED";
        return false;
    }
    return true;
}

bool ProviderBudgetReservation::HasValidRecipientBuckets() const
{
    if (recipient_bucket.IsNull()) return false;
    if (BaseVersion() == CURRENT_VERSION) return additional_recipient_buckets.empty();
    return ((BaseVersion() == SPONSORED_BATCH_VERSION && funding_model == FundingModel::SPONSORED) ||
            (BaseVersion() == PAID_BATCH_VERSION && funding_model == FundingModel::USER_PAID)) &&
           additional_recipient_buckets.size() < MAX_PAYMENT_BATCH_RECIPIENTS &&
           ValidRecipientBuckets(additional_recipient_buckets) &&
           std::find(additional_recipient_buckets.begin(), additional_recipient_buckets.end(), recipient_bucket) ==
               additional_recipient_buckets.end();
}

bool ProviderBudgetReservation::HasRecipientBucket(const uint256& bucket) const
{
    return recipient_bucket == bucket ||
           std::find(additional_recipient_buckets.begin(), additional_recipient_buckets.end(), bucket) !=
               additional_recipient_buckets.end();
}

bool ProviderBudgetReservation::MatchesRecipientBuckets(Span<const uint256> buckets) const
{
    return !buckets.empty() && recipient_bucket == buckets.front() &&
           std::equal(additional_recipient_buckets.begin(), additional_recipient_buckets.end(),
                      std::next(buckets.begin()), buckets.end());
}

bool ValidateProviderBudgetLedger(const ProviderBudgetLedger& ledger, std::string& error)
{
    error.clear();
    if (ledger.version != ProviderBudgetLedger::CURRENT_VERSION ||
        ledger.recipient_bucket_secret.IsNull() || ledger.accounting_time_high_water <= 0 ||
        ledger.reservations.size() > MAX_BUDGET_LEDGER_ENTRIES ||
        ledger.quote_requests.size() > MAX_QUOTE_REQUEST_EVENTS ||
        ledger.capacity_admissions.size() > MAX_CAPACITY_ADMISSION_EVENTS) {
        error = "PAYMASTER_INVALID_PROVIDER_BUDGET_LEDGER";
        return false;
    }
    std::set<uint256> commit_keys;
    for (const ProviderBudgetReservation& reservation : ledger.reservations) {
        if (!reservation.HasValidRecipientBuckets() ||
            reservation.commit_key.IsNull() || !commit_keys.insert(reservation.commit_key).second ||
            reservation.network_fee.value <= 0 ||
            (reservation.HasReplacementLiability()
                ? (reservation.state == BudgetReservationState::RELEASED ||
                   !MoneyRange(reservation.replacement_network_fee.value) ||
                   reservation.replacement_network_fee.value <= reservation.network_fee.value)
                : reservation.replacement_network_fee.value != 0) ||
            (reservation.HasSettledReplacement()
                ? (!reservation.HasReplacementLiability() || reservation.state != BudgetReservationState::SPENT ||
                   reservation.settled_replacement_network_fee.value <= reservation.network_fee.value ||
                   reservation.settled_replacement_network_fee.value > reservation.replacement_network_fee.value)
                : reservation.settled_replacement_network_fee.value != 0) ||
            reservation.netgroup_bucket.IsNull() ||
            reservation.reserved_at <= 0 || reservation.updated_at < reservation.reserved_at ||
            reservation.updated_at > ledger.accounting_time_high_water ||
            (reservation.state != BudgetReservationState::RESERVED &&
             reservation.state != BudgetReservationState::SPENT &&
             reservation.state != BudgetReservationState::RELEASED) ||
            (reservation.funding_model != FundingModel::USER_PAID &&
             reservation.funding_model != FundingModel::SPONSORED) ||
            (reservation.sponsorship_scope != SponsorshipScope::PUBLIC &&
             reservation.sponsorship_scope != SponsorshipScope::RESTRICTED) ||
            (reservation.funding_model == FundingModel::USER_PAID &&
             reservation.sponsorship_scope != SponsorshipScope::PUBLIC)) {
            error = "PAYMASTER_INVALID_PROVIDER_BUDGET_RESERVATION";
            return false;
        }
    }
    std::set<uint256> request_keys;
    for (const ProviderQuoteRequestEvent& event : ledger.quote_requests) {
        if (event.version != ProviderQuoteRequestEvent::CURRENT_VERSION ||
            event.request_key.IsNull() || event.request_hash.IsNull() ||
            event.netgroup_bucket.IsNull() ||
            !request_keys.insert(event.request_key).second || event.admitted_at <= 0 ||
            event.admitted_at > ledger.accounting_time_high_water) {
            error = "PAYMASTER_INVALID_PROVIDER_QUOTE_REQUEST_EVENT";
            return false;
        }
    }
    std::set<uint256> capacity_request_keys;
    for (const ProviderCapacityAdmission& admission :
         ledger.capacity_admissions) {
        const bool valid_state =
            admission.state == CapacityAdmissionState::RESERVED ||
            admission.state == CapacityAdmissionState::PROMOTED ||
            admission.state == CapacityAdmissionState::RELEASED;
        const bool valid_model =
            admission.funding_model == FundingModel::USER_PAID ||
            admission.funding_model == FundingModel::SPONSORED;
        const bool valid_state_fields =
            (admission.state == CapacityAdmissionState::RESERVED &&
             admission.commit_key.IsNull()) ||
            (admission.state == CapacityAdmissionState::PROMOTED &&
             !admission.quote_request_hash.IsNull() &&
             !admission.commit_key.IsNull()) ||
            (admission.state == CapacityAdmissionState::RELEASED &&
             admission.commit_key.IsNull());
        if (admission.version != ProviderCapacityAdmission::CURRENT_VERSION ||
            admission.request_key.IsNull() || admission.request_hash.IsNull() ||
            admission.netgroup_bucket.IsNull() || !valid_model ||
            (admission.requires_carrier &&
             admission.funding_model != FundingModel::USER_PAID) ||
            !valid_state || !valid_state_fields ||
            !capacity_request_keys.insert(admission.request_key).second ||
            admission.admitted_at <= 0 ||
            admission.expires_at <= admission.admitted_at ||
            TimeDeltaExceeds(admission.expires_at, admission.admitted_at,
                             MAX_QUOTE_TTL_SECONDS) ||
            admission.updated_at < admission.admitted_at ||
            admission.updated_at > ledger.accounting_time_high_water) {
            error = "PAYMASTER_INVALID_CAPACITY_ADMISSION";
            return false;
        }
    }
    return true;
}

bool ValidateClientFeeLedger(const ClientFeeLedger& ledger, std::string& error)
{
    error.clear();
    if (ledger.version != ClientFeeLedger::CURRENT_VERSION ||
        ledger.accounting_time_high_water <= 0 ||
        ledger.reservations.size() > MAX_BUDGET_LEDGER_ENTRIES) {
        error = "PAYMASTER_INVALID_CLIENT_FEE_LEDGER";
        return false;
    }
    std::set<uint256> commit_keys;
    for (const ClientFeeReservation& reservation : ledger.reservations) {
        if (reservation.version != ClientFeeReservation::CURRENT_VERSION ||
            reservation.commit_key.IsNull() || !commit_keys.insert(reservation.commit_key).second ||
            reservation.service_fee.value < 0 ||
            reservation.service_fee.value > MAX_DD_OUTPUT_CENTS ||
            (reservation.state != BudgetReservationState::RESERVED &&
             reservation.state != BudgetReservationState::SPENT &&
             reservation.state != BudgetReservationState::RELEASED) ||
            reservation.reserved_at <= 0 || reservation.updated_at < reservation.reserved_at ||
            reservation.updated_at > ledger.accounting_time_high_water) {
            error = "PAYMASTER_INVALID_CLIENT_FEE_RESERVATION";
            return false;
        }
    }
    return true;
}

const FundingSafetyLimits& GetFundingSafetyLimits(const ProviderSafetyPolicy& policy,
                                                  FundingModel model,
                                                  SponsorshipScope scope)
{
    if (model == FundingModel::USER_PAID) return policy.user_paid;
    return scope == SponsorshipScope::RESTRICTED ? policy.restricted_sponsored : policy.public_sponsored;
}

uint256 GetRecipientBudgetBucket(const ProviderBudgetLedger& ledger,
                                 const CScript& recipient_script)
{
    if (ledger.recipient_bucket_secret.IsNull() || recipient_script.empty()) return {};
    CDataStream payload{SER_NETWORK, 0};
    payload << std::string{"DigiByte Paymaster Recipient Budget v1"}
            << recipient_script;
    uint256 bucket;
    CHMAC_SHA256{ledger.recipient_bucket_secret.begin(),
                 ledger.recipient_bucket_secret.size()}
        .Write(MakeUCharSpan(payload).data(), payload.size())
        .Finalize(bucket.begin());
    return bucket;
}

std::vector<uint256> GetRecipientBudgetBuckets(const ProviderBudgetLedger& ledger, const PaymentIntent& intent)
{
    if (!intent.IsSponsoredBatch()) return {GetRecipientBudgetBucket(ledger, intent.recipient_script)};
    std::vector<uint256> buckets;
    buckets.reserve(intent.batch_recipients.size());
    for (const auto& recipient : intent.batch_recipients) {
        buckets.push_back(GetRecipientBudgetBucket(ledger, recipient.script_pub_key));
    }
    return buckets;
}

uint256 GetNetgroupBudgetBucket(const ProviderBudgetLedger& ledger,
                                const std::vector<unsigned char>& canonical_netgroup)
{
    if (ledger.recipient_bucket_secret.IsNull() || canonical_netgroup.empty()) {
        return {};
    }
    CDataStream payload{SER_NETWORK, 0};
    payload << std::string{"DigiByte Paymaster Netgroup Budget v2"}
            << canonical_netgroup;
    uint256 bucket;
    CHMAC_SHA256{ledger.recipient_bucket_secret.begin(),
                 ledger.recipient_bucket_secret.size()}
        .Write(MakeUCharSpan(payload).data(), payload.size())
        .Finalize(bucket.begin());
    return bucket;
}

uint256 GetProviderRequestSlotKey(const PaymasterId& provider_id,
                                  const std::string& request_id,
                                  const uint256& session_id)
{
    if (provider_id.IsNull() || request_id.empty() || session_id.IsNull()) {
        return {};
    }
    HashWriter hasher = TaggedHash("DigiByte Paymaster Request Slot v1");
    hasher << provider_id << request_id << session_id;
    return hasher.GetSHA256();
}

bool ReserveProviderCapacityAdmission(ProviderBudgetLedger& ledger,
                                      const ProviderSafetyPolicy& policy,
                                      const uint256& request_key,
                                      const uint256& request_hash,
                                      const uint256& netgroup_bucket,
                                      FundingModel funding_model,
                                      bool requires_carrier,
                                      int64_t expires_at,
                                      int64_t now,
                                      std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateProviderBudgetLedger(ledger, validation_error) ||
        !ValidateProviderSafetyQuoteLimits(policy, validation_error)) {
        error = validation_error;
        return false;
    }
    if (request_key.IsNull() || request_hash.IsNull() ||
        netgroup_bucket.IsNull() ||
        (funding_model != FundingModel::USER_PAID &&
         funding_model != FundingModel::SPONSORED) ||
        (requires_carrier && funding_model != FundingModel::USER_PAID) ||
        now <= 0 || expires_at <= now ||
        TimeDeltaExceeds(expires_at, now, MAX_QUOTE_TTL_SECONDS)) {
        error = "PAYMASTER_INVALID_CAPACITY_ADMISSION";
        return false;
    }
    for (const ProviderCapacityAdmission& admission :
         ledger.capacity_admissions) {
        if (admission.request_key != request_key) continue;
        if (admission.request_hash == request_hash &&
            admission.netgroup_bucket == netgroup_bucket &&
            admission.funding_model == funding_model &&
            admission.requires_carrier == requires_carrier &&
            admission.expires_at == expires_at) {
            return true;
        }
        error = "PAYMASTER_CAPACITY_ADMISSION_CONFLICT";
        return false;
    }

    const int64_t effective_now = EffectiveAccountingTime(
        now, ledger.accounting_time_high_water);
    if (expires_at <= effective_now) {
        error = "PAYMASTER_CAPACITY_ADMISSION_EXPIRED";
        return false;
    }
    // Prune on a copy so a rejected admission remains a strictly read-only
    // operation. This also prevents old released/promoted events from
    // permanently filling the ledger before pruning gets a chance to run.
    ProviderBudgetLedger candidate{ledger};
    candidate.version = ProviderBudgetLedger::CURRENT_VERSION;
    candidate.accounting_time_high_water = effective_now;
    PruneProviderLedger(candidate, effective_now);
    size_t active_total{0};
    size_t active_for_netgroup{0};
    size_t requests_for_netgroup{0};
    for (const ProviderBudgetReservation& reservation :
         candidate.reservations) {
        if (reservation.state != BudgetReservationState::RESERVED) continue;
        ++active_total;
        if (reservation.netgroup_bucket.IsNull() ||
            reservation.netgroup_bucket == netgroup_bucket) {
            ++active_for_netgroup;
        }
    }
    for (const ProviderCapacityAdmission& admission :
         candidate.capacity_admissions) {
        if (!TimeDeltaExceeds(effective_now, admission.admitted_at,
                              QUOTE_REQUEST_WINDOW_SECONDS - 1) &&
            admission.netgroup_bucket == netgroup_bucket) {
            ++requests_for_netgroup;
        }
        if (admission.state != CapacityAdmissionState::RESERVED ||
            admission.expires_at <= effective_now) {
            continue;
        }
        ++active_total;
        if (admission.netgroup_bucket == netgroup_bucket) {
            ++active_for_netgroup;
        }
    }
    if (requests_for_netgroup >=
        policy.maximum_quote_requests_per_netgroup_per_minute) {
        error = "PAYMASTER_QUOTE_REQUEST_RATE_EXHAUSTED";
        return false;
    }
    if (active_total >= policy.maximum_active_quotes_total ||
        active_for_netgroup >= policy.maximum_active_quotes_per_netgroup) {
        error = "PAYMASTER_SAFETY_LIMIT_EXHAUSTED";
        return false;
    }
    if (candidate.capacity_admissions.size() >=
        MAX_CAPACITY_ADMISSION_EVENTS) {
        error = "PAYMASTER_CAPACITY_ADMISSION_LEDGER_FULL";
        return false;
    }

    ProviderCapacityAdmission admission;
    admission.request_key = request_key;
    admission.request_hash = request_hash;
    admission.netgroup_bucket = netgroup_bucket;
    admission.funding_model = funding_model;
    admission.requires_carrier = requires_carrier;
    admission.state = CapacityAdmissionState::RESERVED;
    admission.admitted_at = effective_now;
    admission.expires_at = expires_at;
    admission.updated_at = effective_now;
    candidate.capacity_admissions.push_back(std::move(admission));
    ledger = std::move(candidate);
    return true;
}

bool BindProviderCapacityQuote(ProviderBudgetLedger& ledger,
                               const uint256& request_key,
                               const uint256& quote_request_hash,
                               const uint256& netgroup_bucket,
                               int64_t now,
                               std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateProviderBudgetLedger(ledger, validation_error)) {
        error = validation_error;
        return false;
    }
    if (request_key.IsNull() || quote_request_hash.IsNull() ||
        netgroup_bucket.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_QUOTE_BINDING";
        return false;
    }
    const int64_t effective_now = EffectiveAccountingTime(
        now, ledger.accounting_time_high_water);
    for (ProviderCapacityAdmission& admission : ledger.capacity_admissions) {
        if (admission.request_key != request_key) continue;
        if (admission.netgroup_bucket != netgroup_bucket) {
            error = "PAYMASTER_CAPACITY_ADMISSION_NETGROUP_CONFLICT";
            return false;
        }
        if (admission.state == CapacityAdmissionState::RELEASED ||
            (admission.state == CapacityAdmissionState::RESERVED &&
             admission.expires_at <= effective_now)) {
            error = "PAYMASTER_CAPACITY_ADMISSION_EXPIRED";
            return false;
        }
        if (!admission.quote_request_hash.IsNull()) {
            if (admission.quote_request_hash == quote_request_hash) return true;
            error = "PAYMASTER_CAPACITY_QUOTE_CONFLICT";
            return false;
        }
        if (admission.state != CapacityAdmissionState::RESERVED) {
            error = "PAYMASTER_CAPACITY_ADMISSION_CONFLICT";
            return false;
        }
        ledger.version = ProviderBudgetLedger::CURRENT_VERSION;
        ledger.accounting_time_high_water = effective_now;
        admission.quote_request_hash = quote_request_hash;
        admission.updated_at = effective_now;
        PruneProviderLedger(ledger, effective_now);
        return true;
    }
    error = "PAYMASTER_CAPACITY_ADMISSION_MISSING";
    return false;
}

bool PromoteProviderCapacityAdmission(ProviderBudgetLedger& ledger,
                                      const uint256& request_key,
                                      const uint256& quote_request_hash,
                                      const uint256& commit_key,
                                      int64_t now,
                                      std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateProviderBudgetLedger(ledger, validation_error)) {
        error = validation_error;
        return false;
    }
    if (request_key.IsNull() || quote_request_hash.IsNull() ||
        commit_key.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_PROMOTION";
        return false;
    }
    const int64_t effective_now = EffectiveAccountingTime(
        now, ledger.accounting_time_high_water);
    for (ProviderCapacityAdmission& admission : ledger.capacity_admissions) {
        if (admission.request_key != request_key) continue;
        if (admission.state == CapacityAdmissionState::PROMOTED) {
            if (admission.quote_request_hash == quote_request_hash &&
                admission.commit_key == commit_key) {
                return true;
            }
            error = "PAYMASTER_CAPACITY_PROMOTION_CONFLICT";
            return false;
        }
        if (admission.state != CapacityAdmissionState::RESERVED ||
            admission.expires_at <= effective_now) {
            error = "PAYMASTER_CAPACITY_ADMISSION_EXPIRED";
            return false;
        }
        if (admission.quote_request_hash != quote_request_hash) {
            error = "PAYMASTER_CAPACITY_QUOTE_CONFLICT";
            return false;
        }
        ledger.version = ProviderBudgetLedger::CURRENT_VERSION;
        ledger.accounting_time_high_water = effective_now;
        admission.state = CapacityAdmissionState::PROMOTED;
        admission.commit_key = commit_key;
        admission.updated_at = effective_now;
        PruneProviderLedger(ledger, effective_now);
        return true;
    }
    error = "PAYMASTER_CAPACITY_ADMISSION_MISSING";
    return false;
}

bool ReleaseProviderCapacityAdmission(ProviderBudgetLedger& ledger,
                                      const uint256& request_key,
                                      const uint256& request_hash,
                                      int64_t now,
                                      std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateProviderBudgetLedger(ledger, validation_error)) {
        error = validation_error;
        return false;
    }
    if (request_key.IsNull() || request_hash.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_CAPACITY_RELEASE";
        return false;
    }
    const int64_t effective_now = EffectiveAccountingTime(
        now, ledger.accounting_time_high_water);
    for (ProviderCapacityAdmission& admission : ledger.capacity_admissions) {
        if (admission.request_key != request_key) continue;
        if (admission.request_hash != request_hash) {
            error = "PAYMASTER_CAPACITY_ADMISSION_CONFLICT";
            return false;
        }
        if (admission.state == CapacityAdmissionState::RELEASED) return true;
        if (admission.state != CapacityAdmissionState::RESERVED) {
            error = "PAYMASTER_CAPACITY_ADMISSION_PROMOTED";
            return false;
        }
        ledger.version = ProviderBudgetLedger::CURRENT_VERSION;
        ledger.accounting_time_high_water = effective_now;
        admission.state = CapacityAdmissionState::RELEASED;
        admission.updated_at = effective_now;
        PruneProviderLedger(ledger, effective_now);
        return true;
    }
    error = "PAYMASTER_CAPACITY_ADMISSION_MISSING";
    return false;
}

bool RecordProviderQuoteRequest(ProviderBudgetLedger& ledger,
                                const ProviderSafetyPolicy& policy,
                                const uint256& request_key,
                                const uint256& netgroup_bucket,
                                int64_t now,
                                std::string& error)
{
    return RecordProviderQuoteRequest(ledger, policy, request_key, request_key,
                                      netgroup_bucket, now, error);
}

bool RecordProviderQuoteRequest(ProviderBudgetLedger& ledger,
                                const ProviderSafetyPolicy& policy,
                                const uint256& request_key,
                                const uint256& request_hash,
                                const uint256& netgroup_bucket,
                                int64_t now,
                                std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateProviderBudgetLedger(ledger, validation_error) ||
        !ValidateProviderSafetyQuoteLimits(policy, validation_error)) {
        error = validation_error;
        return false;
    }
    if (request_key.IsNull() || request_hash.IsNull() ||
        netgroup_bucket.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_QUOTE_REQUEST_BUDGET_EVENT";
        return false;
    }
    for (const ProviderQuoteRequestEvent& event : ledger.quote_requests) {
        if (event.request_key != request_key) continue;
        const bool exact =
            event.version == ProviderQuoteRequestEvent::CURRENT_VERSION &&
            event.request_hash == request_hash;
        if (exact &&
            event.netgroup_bucket == netgroup_bucket) {
            return true;
        }
        error = "PAYMASTER_QUOTE_REQUEST_BUDGET_CONFLICT";
        return false;
    }

    const int64_t effective_now = EffectiveAccountingTime(now, ledger.accounting_time_high_water);
    size_t active_for_netgroup{0};
    size_t retained_events{0};
    for (const ProviderQuoteRequestEvent& event : ledger.quote_requests) {
        if (TimeDeltaExceeds(effective_now, event.admitted_at,
                             QUOTE_REQUEST_WINDOW_SECONDS - 1)) {
            continue;
        }
        ++retained_events;
        if (event.netgroup_bucket == netgroup_bucket) ++active_for_netgroup;
    }
    if (active_for_netgroup >= policy.maximum_quote_requests_per_netgroup_per_minute) {
        error = "PAYMASTER_QUOTE_REQUEST_RATE_EXHAUSTED";
        return false;
    }
    if (retained_events >= MAX_QUOTE_REQUEST_EVENTS) {
        error = "PAYMASTER_QUOTE_REQUEST_LEDGER_FULL";
        return false;
    }

    ledger.version = ProviderBudgetLedger::CURRENT_VERSION;
    ledger.accounting_time_high_water = effective_now;
    PruneProviderLedger(ledger, effective_now);
    ledger.quote_requests.push_back({ProviderQuoteRequestEvent::CURRENT_VERSION,
                                     request_key, request_hash, netgroup_bucket,
                                     effective_now});
    return true;
}

static ProviderSafetyStatus EvaluateProviderSafetyForRecipients(const ProviderBudgetLedger& ledger,
                                                  const ProviderSafetyPolicy& policy,
                                                  FundingModel model,
                                                  SponsorshipScope scope,
                                                  Span<const uint256> recipient_buckets,
                                                  DGBSatoshis proposed_network_fee,
                                                  int64_t now,
                                                  const uint256& netgroup_bucket)
{
    ProviderSafetyStatus status;
    std::string validation_error;
    if (!ValidateProviderBudgetLedger(ledger, validation_error) ||
        !ValidateProviderSafetyQuoteLimits(policy, validation_error)) {
        status.errors.push_back(validation_error);
        return status;
    }
    if (!ValidBudgetClass(model, scope)) {
        status.errors.push_back("PAYMASTER_INVALID_FUNDING_MODEL_OR_SCOPE");
        return status;
    }
    const FundingSafetyLimits& limits = GetFundingSafetyLimits(policy, model, scope);
    if (!ValidateProviderFundingSafetyLimits(
            limits, /*required=*/true,
            DGBSatoshis{std::numeric_limits<int64_t>::max()}, validation_error)) {
        status.errors.push_back(validation_error);
        return status;
    }
    if (now <= 0 || proposed_network_fee.value <= 0 || !ValidRecipientBuckets(recipient_buckets)) {
        status.errors.push_back("PAYMASTER_INVALID_BUDGET_RESERVATION");
        return status;
    }
    const int64_t effective_now = EffectiveAccountingTime(now, ledger.accounting_time_high_water);
    int64_t projected_reserved{0};
    int64_t projected_hour{0};
    int64_t projected_day{0};
    uint32_t projected_count_hour{0};
    uint32_t projected_count_day{0};
    std::map<uint256, uint32_t> recipient_active;
    for (const auto& bucket : recipient_buckets) recipient_active.emplace(bucket, 0);
    bool arithmetic_ok{true};
    for (const ProviderCapacityAdmission& admission :
         ledger.capacity_admissions) {
        if (admission.state != CapacityAdmissionState::RESERVED ||
            admission.expires_at <= effective_now) {
            continue;
        }
        ++status.active_quotes;
        if (!netgroup_bucket.IsNull() &&
            admission.netgroup_bucket == netgroup_bucket) {
            ++status.active_quotes_for_netgroup;
        }
    }
    for (const ProviderBudgetReservation& reservation : ledger.reservations) {
        if (reservation.state == BudgetReservationState::RESERVED) {
            ++status.active_quotes;
            for (auto& [bucket, active] : recipient_active) {
                if (reservation.HasRecipientBucket(bucket)) ++active;
            }
            if (!netgroup_bucket.IsNull() &&
                (reservation.netgroup_bucket.IsNull() ||
                 reservation.netgroup_bucket == netgroup_bucket)) {
                ++status.active_quotes_for_netgroup;
            }
        }
        if (!SameBudgetClass(reservation, model, scope)) continue;
        if (reservation.state == BudgetReservationState::RELEASED) continue;

        // Report actual charges and reservations. Until the family retires, a
        // disconnect can restore its highest signed fee even after a rolling
        // window expires. Project that fee once, in place of the current winner.
        const bool reserved = reservation.state == BudgetReservationState::RESERVED;
        const bool exposed = reserved || reservation.HasReplacementLiability();
        const CAmount liability = reservation.OutstandingNetworkFee();
        const CAmount settlement = reservation.SettledNetworkFee();
        const bool spent_hour = !reserved && !TimeDeltaExceeds(effective_now, reservation.updated_at, SAFETY_HOUR_SECONDS);
        const bool spent_day = !reserved && !TimeDeltaExceeds(effective_now, reservation.updated_at, SAFETY_DAY_SECONDS);
        if (reserved) arithmetic_ok &= AddAmount(status.reserved_network_fee.value, liability);
        if (spent_hour) {
            arithmetic_ok &= AddAmount(status.spent_network_fee_last_hour.value, settlement);
            if (status.completed_last_hour != std::numeric_limits<uint32_t>::max()) ++status.completed_last_hour;
        }
        if (spent_day) {
            arithmetic_ok &= AddAmount(status.spent_network_fee_last_day.value, settlement);
            if (status.completed_last_day != std::numeric_limits<uint32_t>::max()) ++status.completed_last_day;
        }
        if (exposed) arithmetic_ok &= AddAmount(projected_reserved, liability);
        if (exposed || spent_hour) {
            arithmetic_ok &= AddAmount(projected_hour, liability);
            if (projected_count_hour != std::numeric_limits<uint32_t>::max()) ++projected_count_hour;
        }
        if (exposed || spent_day) {
            arithmetic_ok &= AddAmount(projected_day, liability);
            if (projected_count_day != std::numeric_limits<uint32_t>::max()) ++projected_count_day;
        }
    }
    arithmetic_ok &= AddAmount(projected_reserved, proposed_network_fee.value);
    arithmetic_ok &= AddAmount(projected_hour, proposed_network_fee.value);
    arithmetic_ok &= AddAmount(projected_day, proposed_network_fee.value);
    const bool count_overflow = projected_count_hour == std::numeric_limits<uint32_t>::max() ||
                                projected_count_day == std::numeric_limits<uint32_t>::max();
    if (!count_overflow) {
        ++projected_count_hour;
        ++projected_count_day;
    }
    if (!arithmetic_ok || count_overflow ||
        proposed_network_fee.value > limits.maximum_network_fee_per_transaction.value ||
        projected_reserved > limits.maximum_reserved_network_fee.value ||
        projected_hour > limits.maximum_network_fee_per_hour.value ||
        projected_day > limits.maximum_network_fee_per_day.value ||
        projected_count_hour > limits.maximum_completed_per_hour ||
        projected_count_day > limits.maximum_completed_per_day ||
        status.active_quotes >= policy.maximum_active_quotes_total ||
        (!netgroup_bucket.IsNull() &&
         status.active_quotes_for_netgroup >= policy.maximum_active_quotes_per_netgroup) ||
        std::any_of(recipient_active.begin(), recipient_active.end(), [&](const auto& entry) {
            return entry.second >= policy.maximum_active_quotes_per_recipient;
        })) {
        status.errors.push_back("PAYMASTER_SAFETY_LIMIT_EXHAUSTED");
        return status;
    }
    status.can_accept_quote = true;
    return status;
}

ProviderSafetyStatus EvaluateProviderSafetyStatus(const ProviderBudgetLedger& ledger,
                                                  const ProviderSafetyPolicy& policy,
                                                  FundingModel model, SponsorshipScope scope,
                                                  const uint256& recipient_bucket,
                                                  DGBSatoshis proposed_network_fee, int64_t now,
                                                  const uint256& netgroup_bucket)
{
    return EvaluateProviderSafetyForRecipients(ledger, policy, model, scope, {&recipient_bucket, 1},
        proposed_network_fee, now, netgroup_bucket);
}

ProviderSafetyStatus EvaluateProviderCapacityContinuationPreflight(
    const ProviderBudgetLedger& ledger,
    const ProviderSafetyPolicy& policy,
    const PaymasterCapacityRequest& capacity_request,
    const PaymasterQuoteRequest& quote_request,
    const uint256& quote_request_hash,
    bool requires_carrier,
    const uint256& recipient_bucket,
    DGBSatoshis proposed_network_fee,
    int64_t now,
    const uint256& netgroup_bucket)
{
    const auto rejected = [](std::string error) {
        ProviderSafetyStatus status;
        status.errors.push_back(std::move(error));
        return status;
    };

    std::string error;
    if (!ValidateProviderBudgetLedger(ledger, error)) {
        return rejected(std::move(error));
    }
    const int64_t effective_now = EffectiveAccountingTime(
        now, ledger.accounting_time_high_water);
    const auto order{SigningOrderForDirectVersion(quote_request.version)};
    if (!ValidateCapacityRequestEnvelope(
            capacity_request, quote_request.intent.genesis_hash,
            effective_now, order, error) ||
        !ValidateQuoteRequestEnvelope(
            quote_request, capacity_request.genesis_hash,
            effective_now, order, error)) {
        return rejected(std::move(error));
    }

    PaymasterQuoteRequest redacted_request{quote_request};
    redacted_request.RedactSponsorshipAuthority();
    const uint256 canonical_quote_request_hash{
        CanonicalObjectHash(redacted_request)};
    const uint256 capacity_request_hash{
        CanonicalObjectHash(capacity_request)};
    const uint256 request_key{GetProviderRequestSlotKey(
        capacity_request.provider_id, capacity_request.request_id,
        capacity_request.session_id)};
    const auto expected_recipient_buckets = GetRecipientBudgetBuckets(ledger, quote_request.intent);
    if (request_key.IsNull() || quote_request_hash.IsNull() ||
        quote_request_hash != canonical_quote_request_hash ||
        capacity_request_hash.IsNull() || netgroup_bucket.IsNull() ||
        recipient_bucket.IsNull() ||
        expected_recipient_buckets.empty() || recipient_bucket != expected_recipient_buckets.front() ||
        capacity_request.genesis_hash != quote_request.intent.genesis_hash ||
        capacity_request.provider_id != quote_request.intent.provider_id ||
        capacity_request.request_id != quote_request.intent.request_id ||
        capacity_request.session_id != quote_request.intent.session_id ||
        capacity_request.client_nonce != quote_request.intent.client_nonce ||
        capacity_request.funding_model !=
            quote_request.intent.funding_model ||
        capacity_request.requires_carrier != requires_carrier ||
        capacity_request.expires_at > quote_request.intent.expires_at) {
        return rejected("PAYMASTER_CAPACITY_CONTINUATION_MISMATCH");
    }

    const auto admission = std::find_if(
        ledger.capacity_admissions.begin(),
        ledger.capacity_admissions.end(),
        [&](const ProviderCapacityAdmission& candidate) {
            return candidate.request_key == request_key;
        });
    if (admission == ledger.capacity_admissions.end()) {
        return rejected("PAYMASTER_CAPACITY_ADMISSION_MISSING");
    }
    if (admission->netgroup_bucket != netgroup_bucket) {
        return rejected("PAYMASTER_CAPACITY_ADMISSION_NETGROUP_CONFLICT");
    }
    if (admission->state != CapacityAdmissionState::RESERVED) {
        return rejected("PAYMASTER_CAPACITY_ADMISSION_CONFLICT");
    }
    if (admission->expires_at <= effective_now) {
        return rejected("PAYMASTER_CAPACITY_ADMISSION_EXPIRED");
    }
    if (admission->request_hash != capacity_request_hash ||
        admission->funding_model != capacity_request.funding_model ||
        admission->requires_carrier != capacity_request.requires_carrier ||
        admission->expires_at != capacity_request.expires_at) {
        return rejected("PAYMASTER_CAPACITY_ADMISSION_CONFLICT");
    }
    if (!admission->quote_request_hash.IsNull() &&
        admission->quote_request_hash != quote_request_hash) {
        return rejected("PAYMASTER_CAPACITY_QUOTE_CONFLICT");
    }

    ProviderBudgetLedger candidate{ledger};
    if (!BindProviderCapacityQuote(
            candidate, request_key, quote_request_hash,
            netgroup_bucket, effective_now, error)) {
        return rejected(std::move(error));
    }
    HashWriter simulated_commit = TaggedHash(
        "DigiByte Paymaster Capacity Continuation Preflight v1");
    simulated_commit << request_key << capacity_request_hash
                     << quote_request_hash;
    if (!PromoteProviderCapacityAdmission(
            candidate, request_key, quote_request_hash,
            simulated_commit.GetSHA256(), effective_now, error)) {
        return rejected(std::move(error));
    }
    return EvaluateProviderSafetyForRecipients(
        candidate, policy, quote_request.intent.funding_model,
        quote_request.intent.sponsorship_scope, expected_recipient_buckets,
        proposed_network_fee, effective_now, netgroup_bucket);
}

bool ReserveProviderBudget(ProviderBudgetLedger& ledger,
                           const ProviderSafetyPolicy& policy,
                           FundingModel model,
                           SponsorshipScope scope,
                           const uint256& commit_key,
                           DGBSatoshis network_fee,
                           const uint256& recipient_bucket,
                           int64_t now,
                           std::string& error,
                           const uint256& netgroup_bucket)
{
    return ReserveProviderBudgetForRecipients(ledger, policy, model, scope, commit_key,
        network_fee, {&recipient_bucket, 1}, now, error, netgroup_bucket);
}

bool ReserveProviderReplacementBudget(ProviderBudgetLedger& ledger, const ProviderSafetyPolicy& policy,
                                      const uint256& commit_key, DGBSatoshis fee,
                                      DGBSatoshis authorized_cap, int64_t now, std::string& error,
                                      BudgetReservationState expected_state)
{
    if (!ValidateProviderBudgetLedger(ledger, error)) return false;
    const auto entry = std::find_if(ledger.reservations.begin(), ledger.reservations.end(),
        [&](const ProviderBudgetReservation& reservation) { return reservation.commit_key == commit_key; });
    if (entry == ledger.reservations.end() || entry->state != expected_state ||
        (expected_state != BudgetReservationState::RESERVED &&
         (expected_state != BudgetReservationState::SPENT || entry->HasReplacementLiability())) ||
        !MoneyRange(authorized_cap.value) || fee.value > authorized_cap.value || fee.value <= entry->OutstandingNetworkFee()) {
        error = "PAYMASTER_REPLACEMENT_BUDGET_BINDING";
        return false;
    }

    // The conflict family can settle only once. Project the highest new fee
    // in the existing budget rules in place of its previous reservation.
    auto other_commitments = ledger;
    other_commitments.reservations.erase(other_commitments.reservations.begin() +
        std::distance(ledger.reservations.begin(), entry));
    std::vector<uint256> recipients{entry->recipient_bucket};
    recipients.insert(recipients.end(), entry->additional_recipient_buckets.begin(), entry->additional_recipient_buckets.end());
    const auto status = EvaluateProviderSafetyForRecipients(other_commitments, policy, entry->funding_model,
        entry->sponsorship_scope, recipients, fee, now, entry->netgroup_bucket);
    if (!status.can_accept_quote) {
        error = status.errors.front();
        return false;
    }
    entry->version |= FEE_REPLACEMENT_VERSION_FLAG;
    entry->replacement_network_fee = fee;
    ledger.accounting_time_high_water = EffectiveAccountingTime(now, ledger.accounting_time_high_water);
    if (expected_state == BudgetReservationState::SPENT) {
        entry->state = BudgetReservationState::RESERVED;
        entry->updated_at = ledger.accounting_time_high_water;
    }
    return true;
}

bool ReserveProviderBudgetForRecipients(ProviderBudgetLedger& ledger,
                                        const ProviderSafetyPolicy& policy,
                                        FundingModel model, SponsorshipScope scope,
                                        const uint256& commit_key, DGBSatoshis network_fee,
                                        Span<const uint256> recipient_buckets, int64_t now,
                                        std::string& error, const uint256& netgroup_bucket)
{
    error.clear();
    std::string ledger_error;
    if (!ValidateProviderBudgetLedger(ledger, ledger_error)) {
        error = ledger_error;
        return false;
    }
    if (!ValidBudgetClass(model, scope)) {
        error = "PAYMASTER_INVALID_FUNDING_MODEL_OR_SCOPE";
        return false;
    }
    if (commit_key.IsNull() || netgroup_bucket.IsNull() || now <= 0 || !ValidRecipientBuckets(recipient_buckets)) {
        error = "PAYMASTER_INVALID_BUDGET_RESERVATION";
        return false;
    }
    for (const ProviderBudgetReservation& reservation : ledger.reservations) {
        if (reservation.commit_key != commit_key) continue;
        if (reservation.funding_model == model && reservation.sponsorship_scope == scope &&
            reservation.network_fee == network_fee &&
            reservation.MatchesRecipientBuckets(recipient_buckets) &&
            reservation.netgroup_bucket == netgroup_bucket &&
            reservation.state != BudgetReservationState::RELEASED) return true;
        error = "PAYMASTER_BUDGET_RESERVATION_CONFLICT";
        return false;
    }
    const ProviderSafetyStatus status = EvaluateProviderSafetyForRecipients(
        ledger, policy, model, scope, recipient_buckets, network_fee, now,
        netgroup_bucket);
    if (!status.can_accept_quote) {
        error = status.errors.empty() ? "PAYMASTER_SAFETY_LIMIT_EXHAUSTED" : status.errors.front();
        return false;
    }
    const int64_t effective_now = EffectiveAccountingTime(now, ledger.accounting_time_high_water);
    const size_t retained_reservations = std::count_if(
        ledger.reservations.begin(), ledger.reservations.end(),
        [effective_now](const ProviderBudgetReservation& reservation) {
            return RetainProviderReservation(reservation, effective_now);
        });
    if (retained_reservations >= MAX_BUDGET_LEDGER_ENTRIES) {
        error = "PAYMASTER_BUDGET_LEDGER_FULL";
        return false;
    }
    ledger.version = ProviderBudgetLedger::CURRENT_VERSION;
    ledger.accounting_time_high_water = effective_now;
    PruneProviderLedger(ledger, effective_now);
    ProviderBudgetReservation reservation;
    reservation.commit_key = commit_key;
    reservation.funding_model = model;
    reservation.sponsorship_scope = scope;
    reservation.network_fee = network_fee;
    reservation.recipient_bucket = recipient_buckets.front();
    if (recipient_buckets.size() > 1) {
        reservation.version = model == FundingModel::USER_PAID ? ProviderBudgetReservation::PAID_BATCH_VERSION
                                                              : ProviderBudgetReservation::SPONSORED_BATCH_VERSION;
        reservation.additional_recipient_buckets.assign(std::next(recipient_buckets.begin()), recipient_buckets.end());
    }
    reservation.netgroup_bucket = netgroup_bucket;
    reservation.state = BudgetReservationState::RESERVED;
    reservation.reserved_at = effective_now;
    reservation.updated_at = effective_now;
    ledger.reservations.push_back(std::move(reservation));
    return true;
}

bool SpendProviderBudget(ProviderBudgetLedger& ledger,
                         const uint256& commit_key,
                         int64_t now,
                         std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateProviderBudgetLedger(ledger, validation_error)) {
        error = validation_error;
        return false;
    }
    if (commit_key.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_BUDGET_COMMIT";
        return false;
    }
    for (ProviderBudgetReservation& reservation : ledger.reservations) {
        if (reservation.commit_key != commit_key) continue;
        if (reservation.state == BudgetReservationState::SPENT) return true;
        if (reservation.state != BudgetReservationState::RESERVED) {
            error = "PAYMASTER_BUDGET_RESERVATION_RELEASED";
            return false;
        }
        const int64_t effective_now = EffectiveAccountingTime(
            now, ledger.accounting_time_high_water);
        ledger.version = ProviderBudgetLedger::CURRENT_VERSION;
        ledger.accounting_time_high_water = effective_now;
        reservation.state = BudgetReservationState::SPENT;
        reservation.updated_at = effective_now;
        PruneProviderLedger(ledger, effective_now);
        return true;
    }
    error = "PAYMASTER_BUDGET_RESERVATION_MISSING";
    return false;
}

bool UpdateProviderReplacementBudget(ProviderBudgetLedger& ledger, const uint256& commit_key,
    std::optional<DGBSatoshis> confirmed_fee, int64_t now, std::string& error)
{
    if (!ValidateProviderBudgetLedger(ledger, error)) return false;
    if (commit_key.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_BUDGET_COMMIT";
        return false;
    }
    const auto entry = std::find_if(ledger.reservations.begin(), ledger.reservations.end(),
        [&](const ProviderBudgetReservation& reservation) { return reservation.commit_key == commit_key; });
    if (entry == ledger.reservations.end() || !entry->HasReplacementLiability() ||
        entry->state == BudgetReservationState::RELEASED ||
        (confirmed_fee && (confirmed_fee->value < entry->network_fee.value ||
                           confirmed_fee->value > entry->OutstandingNetworkFee()))) {
        error = "PAYMASTER_REPLACEMENT_BUDGET_BINDING";
        return false;
    }
    const auto state = confirmed_fee ? BudgetReservationState::SPENT : BudgetReservationState::RESERVED;
    const DGBSatoshis replacement_fee = confirmed_fee && *confirmed_fee != entry->network_fee
        ? *confirmed_fee : DGBSatoshis{};
    if (entry->state == state && entry->settled_replacement_network_fee == replacement_fee) return true;

    entry->version &= ~ProviderBudgetReservation::SETTLED_REPLACEMENT_VERSION_FLAG;
    if (replacement_fee.value > 0) entry->version |= ProviderBudgetReservation::SETTLED_REPLACEMENT_VERSION_FLAG;
    entry->settled_replacement_network_fee = replacement_fee;
    entry->state = state;
    entry->updated_at = EffectiveAccountingTime(now, ledger.accounting_time_high_water);
    ledger.accounting_time_high_water = entry->updated_at;
    PruneProviderLedger(ledger, ledger.accounting_time_high_water);
    return true;
}

bool ReleaseProviderBudget(ProviderBudgetLedger& ledger,
                           const uint256& commit_key,
                           int64_t now,
                           std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateProviderBudgetLedger(ledger, validation_error)) {
        error = validation_error;
        return false;
    }
    if (commit_key.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_BUDGET_RELEASE";
        return false;
    }
    for (ProviderBudgetReservation& reservation : ledger.reservations) {
        if (reservation.commit_key != commit_key) continue;
        if (reservation.state == BudgetReservationState::RELEASED) return true;
        if (reservation.HasReplacementLiability()) {
            error = "PAYMASTER_REPLACEMENT_BUDGET_BINDING";
            return false;
        }
        if (reservation.state != BudgetReservationState::RESERVED) {
            error = "PAYMASTER_BUDGET_ALREADY_SPENT";
            return false;
        }
        const int64_t effective_now = EffectiveAccountingTime(
            now, ledger.accounting_time_high_water);
        ledger.version = ProviderBudgetLedger::CURRENT_VERSION;
        ledger.accounting_time_high_water = effective_now;
        reservation.state = BudgetReservationState::RELEASED;
        reservation.updated_at = effective_now;
        PruneProviderLedger(ledger, effective_now);
        return true;
    }
    error = "PAYMASTER_BUDGET_RESERVATION_MISSING";
    return false;
}

bool ValidateProviderBudgetReservationBinding(
    const ProviderAuthorizationManifest& manifest,
    const ProviderAttempt& attempt,
    const ProviderBudgetReservation& reservation,
    const ProviderSafetyPolicy& policy,
    BudgetReservationState expected_state,
    bool allow_historical_policy,
    std::string& error)
{
    error.clear();
    if (manifest.version != ProviderAuthorizationManifest::CURRENT_VERSION ||
        manifest.manifest_id.IsNull() ||
        manifest.manifest_id != GetProviderAuthorizationManifestId(manifest)) {
        error = "PAYMASTER_PROVIDER_AUTH_MANIFEST_INVALID";
        return false;
    }

    const uint256 expected_commit_key = GetPaymasterCommitKey(
        attempt.provider_id, attempt.client_nonce, attempt.intent_hash,
        attempt.quote_id, attempt.template_commitment);
    if (attempt.provider_manifest.manifest_id != manifest.manifest_id ||
        expected_commit_key.IsNull() ||
        attempt.commit_key != expected_commit_key ||
        reservation.commit_key != expected_commit_key ||
        reservation.funding_model != manifest.funding_model ||
        reservation.sponsorship_scope != manifest.sponsorship_scope ||
        !(reservation.network_fee == manifest.network_fee) ||
        reservation.state != expected_state ||
        manifest.safety_policy_hash.IsNull() ||
        (!allow_historical_policy &&
         manifest.safety_policy_hash != GetProviderSafetyPolicyHash(policy))) {
        error = "PAYMASTER_PROVIDER_BUDGET_BINDING_MISMATCH";
        return false;
    }

    if ((reservation.version != ProviderBudgetReservation::CURRENT_VERSION &&
         !reservation.HasValidRecipientBuckets()) ||
        manifest.budget_reservation_id != expected_commit_key ||
        !(manifest.maximum_network_fee == reservation.network_fee) ||
        !(manifest.maximum_network_fee == manifest.network_fee) ||
        manifest.maximum_network_fee.value <= 0 ||
        reservation.netgroup_bucket.IsNull() ||
        reservation.netgroup_bucket != attempt.provider_netgroup_bucket) {
        error = "PAYMASTER_PROVIDER_BUDGET_BINDING_MISMATCH";
        return false;
    }
    return true;
}

bool ObserveClientFeeBudget(const ClientFeeLedger& ledger, const ClientSafetyPolicy& policy,
                            int64_t now, ClientFeeBudget& budget, std::string& error)
{
    budget = {};
    if (!ValidateClientFeeLedger(ledger, error) || !ValidateClientSafetyPolicy(policy, error)) return false;
    if (now <= 0) { error = "PAYMASTER_INVALID_TIME"; return false; }
    ClientFeeBudget result;
    result.effective_now = EffectiveAccountingTime(now, ledger.accounting_time_high_water);
    result.maximum_per_transaction = policy.maximum_service_fee_per_transaction;
    for (const auto& reservation : ledger.reservations) {
        const bool recent = !TimeDeltaExceeds(result.effective_now, reservation.updated_at, SAFETY_DAY_SECONDS);
        if (reservation.state == BudgetReservationState::RESERVED) {
            ++result.active_reservations;
            if (!AddAmount(result.reserved.value, reservation.service_fee.value)) {
                error = "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED";
                return false;
            }
        } else if (reservation.state == BudgetReservationState::SPENT && recent) {
            if (!AddAmount(result.spent_last_day.value, reservation.service_fee.value)) {
                error = "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED";
                return false;
            }
        }
        if (reservation.state == BudgetReservationState::RESERVED || recent) ++result.retained_reservations;
    }
    int64_t exposure{result.reserved.value};
    if (!AddAmount(exposure, result.spent_last_day.value)) {
        error = "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED";
        return false;
    }
    result.over_daily_limit = exposure > policy.maximum_service_fee_per_day.value;
    result.available_today = DDCents{result.over_daily_limit ? 0 : policy.maximum_service_fee_per_day.value - exposure};
    result.maximum_new_fee = DDCents{std::min(result.maximum_per_transaction.value, result.available_today.value)};
    result.ledger_full = result.retained_reservations >= MAX_BUDGET_LEDGER_ENTRIES;
    budget = result;
    error.clear();
    return true;
}

bool CheckNewClientFeeBudget(const ClientFeeBudget& budget, DDCents service_fee, std::string& error)
{
    error.clear();
    if (budget.effective_now <= 0) {
        error = "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED";
        return false;
    }
    if (!CheckClientFeeAmount(service_fee, budget.maximum_per_transaction, error)) return false;
    if (budget.over_daily_limit || service_fee.value > budget.available_today.value) {
        error = "PAYMASTER_CLIENT_DAILY_FEE_LIMIT_EXCEEDED";
        return false;
    }
    if (budget.ledger_full) { error = "PAYMASTER_CLIENT_FEE_LEDGER_FULL"; return false; }
    return true;
}

bool ReserveClientFee(ClientFeeLedger& ledger,
                      const ClientSafetyPolicy& policy,
                      const uint256& commit_key,
                      DDCents service_fee,
                      int64_t now,
                      std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateClientFeeLedger(ledger, validation_error) ||
        !ValidateClientSafetyPolicy(policy, validation_error)) {
        error = validation_error;
        return false;
    }
    if (commit_key.IsNull() || now <= 0) {
        error = "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED";
        return false;
    }
    if (!CheckClientFeeAmount(service_fee, policy.maximum_service_fee_per_transaction, error)) return false;
    for (const ClientFeeReservation& reservation : ledger.reservations) {
        if (reservation.commit_key != commit_key) continue;
        if (reservation.service_fee == service_fee &&
            reservation.state != BudgetReservationState::RELEASED) return true;
        error = "PAYMASTER_CLIENT_FEE_RESERVATION_CONFLICT";
        return false;
    }
    ClientFeeBudget budget;
    if (!ObserveClientFeeBudget(ledger, policy, now, budget, error) ||
        !CheckNewClientFeeBudget(budget, service_fee, error)) return false;
    const int64_t effective_now = budget.effective_now;
    ledger.accounting_time_high_water = effective_now;
    PruneClientLedger(ledger, effective_now);
    ledger.reservations.push_back({ClientFeeReservation::CURRENT_VERSION, commit_key,
                                   service_fee, BudgetReservationState::RESERVED,
                                   effective_now, effective_now});
    return true;
}

bool SpendClientFee(ClientFeeLedger& ledger,
                    const uint256& commit_key,
                    int64_t now,
                    std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateClientFeeLedger(ledger, validation_error)) {
        error = validation_error;
        return false;
    }
    if (commit_key.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_CLIENT_FEE_COMMIT";
        return false;
    }
    for (ClientFeeReservation& reservation : ledger.reservations) {
        if (reservation.commit_key != commit_key) continue;
        if (reservation.state == BudgetReservationState::SPENT) return true;
        if (reservation.state != BudgetReservationState::RESERVED) {
            error = "PAYMASTER_CLIENT_FEE_RESERVATION_RELEASED";
            return false;
        }
        const int64_t effective_now = EffectiveAccountingTime(
            now, ledger.accounting_time_high_water);
        ledger.accounting_time_high_water = effective_now;
        reservation.state = BudgetReservationState::SPENT;
        reservation.updated_at = effective_now;
        PruneClientLedger(ledger, effective_now);
        return true;
    }
    error = "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING";
    return false;
}

bool ReleaseClientFee(ClientFeeLedger& ledger,
                      const uint256& commit_key,
                      int64_t now,
                      std::string& error)
{
    error.clear();
    std::string validation_error;
    if (!ValidateClientFeeLedger(ledger, validation_error)) {
        error = validation_error;
        return false;
    }
    if (commit_key.IsNull() || now <= 0) {
        error = "PAYMASTER_INVALID_CLIENT_FEE_RELEASE";
        return false;
    }
    for (ClientFeeReservation& reservation : ledger.reservations) {
        if (reservation.commit_key != commit_key) continue;
        if (reservation.state == BudgetReservationState::RELEASED) return true;
        if (reservation.state != BudgetReservationState::RESERVED) {
            error = "PAYMASTER_CLIENT_FEE_ALREADY_SPENT";
            return false;
        }
        const int64_t effective_now = EffectiveAccountingTime(
            now, ledger.accounting_time_high_water);
        ledger.accounting_time_high_water = effective_now;
        reservation.state = BudgetReservationState::RELEASED;
        reservation.updated_at = effective_now;
        PruneClientLedger(ledger, effective_now);
        return true;
    }
    error = "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING";
    return false;
}

bool ValidateProviderIdentityRecord(const ProviderIdentityRecord& identity)
{
    if (identity.version != ProviderIdentityRecord::CURRENT_VERSION ||
        !identity.identity_key.IsFullyValid() ||
        identity.provider_id != GetPaymasterId(identity.identity_key) ||
        !IsValidPaymasterDisplayName(identity.display_name) || identity.created_at <= 0) return false;
    TaprootBuilder builder;
    builder.Finalize(identity.identity_key);
    return identity.identity_script == GetScriptForDestination(builder.GetOutput());
}

bool ValidateProviderBackupStatus(const ProviderBackupStatus& status,
                                  std::string& error)
{
    error.clear();
    if (status.version != ProviderBackupStatus::CURRENT_VERSION ||
        status.genesis_hash.IsNull() || status.provider_id.IsNull() ||
        status.identity_created_at <= 0 ||
        status.reminder_updated_at < status.identity_created_at ||
        status.last_successful_backup_at < 0 ||
        status.external_backup_acknowledged_at < 0) {
        error = "PAYMASTER_INVALID_BACKUP_STATUS";
        return false;
    }
    return true;
}

bool ProviderBackupRequired(const ProviderBackupStatus& status)
{
    std::string error;
    if (!ValidateProviderBackupStatus(status, error)) return true;
    return std::max(status.last_successful_backup_at,
                    status.external_backup_acknowledged_at) <
           status.reminder_updated_at;
}

bool IsActiveProviderPoolState(PoolEntryState state)
{
    return state == PoolEntryState::AVAILABLE ||
           state == PoolEntryState::RESERVED ||
           state == PoolEntryState::PENDING_SUCCESSOR ||
           state == PoolEntryState::COMMITTED;
}

void SettleProviderPoolSuccessorConflict(ProviderPoolEntry& entry, int64_t now)
{
    entry.state = PoolEntryState::RELEASED;
    entry.reservation_id.SetNull();
    entry.confirmation_height = 0;
    entry.updated_at = std::max(entry.updated_at, now);
}

bool ValidateProviderCarrierWithdrawalPlan(
    const ProviderCarrierWithdrawalPlan& plan,
    std::string& error)
{
    error.clear();
    if (plan.version != ProviderCarrierWithdrawalPlan::CURRENT_VERSION ||
        plan.plan_id.IsNull() || plan.operation_id.IsNull() ||
        plan.source_carriers.empty() || plan.source_carriers.size() > 64 ||
        plan.liquidity_policy_updated_at <= 0 || plan.created_at <= 0 ||
        plan.expires_at <= plan.created_at ||
        plan.expires_at - plan.created_at > 15 * 60) {
        error = "PAYMASTER_INVALID_CARRIER_WITHDRAWAL_PLAN";
        return false;
    }
    std::set<COutPoint> sources;
    for (const COutPoint& source : plan.source_carriers) {
        if (source.IsNull() || !sources.insert(source).second) {
            error = "PAYMASTER_INVALID_CARRIER_WITHDRAWAL_PLAN";
            return false;
        }
    }
    if (plan.mode == CarrierWithdrawalMode::RELEASE_SLOT) {
        if (plan.source_carriers.size() != 1 ||
            !plan.replacement_carriers.empty() ||
            !plan.excess_script_pub_key.empty() ||
            plan.excess_amount.value != 0 || plan.estimated_fee.value != 0 ||
            plan.target_operational_carriers_after_release > 15) {
            error = "PAYMASTER_INVALID_CARRIER_WITHDRAWAL_PLAN";
            return false;
        }
        return true;
    }
    if (plan.mode != CarrierWithdrawalMode::ALL_EXCESS ||
        plan.replacement_carriers.size() != plan.source_carriers.size() ||
        plan.excess_amount.value <= 0 ||
        plan.excess_amount.value > MAX_DD_OUTPUT_CENTS ||
        plan.estimated_fee.value <= 0 ||
        !MoneyRange(plan.estimated_fee.value) ||
        plan.target_operational_carriers_after_release != 0) {
        error = "PAYMASTER_INVALID_CARRIER_WITHDRAWAL_PLAN";
        return false;
    }
    int witness_version{-1};
    std::vector<unsigned char> witness_program;
    if (!plan.excess_script_pub_key.IsWitnessProgram(
            witness_version, witness_program) ||
        witness_version != 1 || witness_program.size() != 32 ||
        !XOnlyPubKey{witness_program}.IsFullyValid()) {
        error = "PAYMASTER_INVALID_CARRIER_WITHDRAWAL_PLAN";
        return false;
    }
    std::set<CScript> scripts{plan.excess_script_pub_key};
    for (const ProviderMaintenanceOutput& output :
         plan.replacement_carriers) {
        witness_version = -1;
        witness_program.clear();
        if ((output.purpose != PoolPurpose::ADMISSION &&
             output.purpose != PoolPurpose::OPERATIONAL) ||
            output.asset != PoolAsset::DD_CARRIER ||
            output.carrier_value.value != 100 ||
            output.dgb_value.value != 0 ||
            !scripts.insert(output.script_pub_key).second ||
            !output.script_pub_key.IsWitnessProgram(
                witness_version, witness_program) ||
            witness_version != 1 || witness_program.size() != 32 ||
            !XOnlyPubKey{witness_program}.IsFullyValid()) {
            error = "PAYMASTER_INVALID_CARRIER_WITHDRAWAL_PLAN";
            return false;
        }
    }
    return true;
}

uint256 GetPaymasterMaintenanceConflictAuthority(const ProviderMaintenanceRecord& record)
{
    return (HashWriter{} << std::string{"DigiByte Paymaster maintenance conflict v1"} << record.operation_id
        << record.plan_id << static_cast<uint8_t>(record.kind) << record.outputs << record.source_inputs
        << record.withdrawal_excess_script_pub_key << record.withdrawal_excess_amount << record.transaction_id
        << record.maximum_fee << record.created_at << record.preparation_authorization << record.preparation_request).GetHash();
}

bool ValidateProviderMaintenanceLedger(const ProviderMaintenanceLedger& ledger,
                                       std::string& error)
{
    error.clear();
    if ((ledger.version != 1 && ledger.version != ProviderMaintenanceLedger::CURRENT_VERSION) ||
        ledger.accounting_time_high_water < 0 || ledger.records.size() > 256) {
        error = "PAYMASTER_INVALID_MAINTENANCE_LEDGER";
        return false;
    }
    std::set<uint256> operation_ids;
    for (const ProviderMaintenanceRecord& record : ledger.records) {
        const bool valid_kind =
            record.kind == ProviderMaintenanceKind::REPLENISH_DGB ||
            record.kind == ProviderMaintenanceKind::REPLENISH_CARRIER ||
            record.kind == ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS ||
            record.IsPreparation();
        const bool valid_state =
            record.state == ProviderMaintenanceState::PLANNED ||
            record.state == ProviderMaintenanceState::BROADCAST ||
            record.state == ProviderMaintenanceState::CONFIRMED ||
            record.state == ProviderMaintenanceState::RELEASED ||
            record.state == ProviderMaintenanceState::FAILED ||
            (record.version >= 5 && record.state == ProviderMaintenanceState::CONFLICT_SETTLED);
        const bool current_record =
            (record.version == 3 || record.version == 4 || record.version == ProviderMaintenanceRecord::CURRENT_VERSION);
        if (!current_record ||
            !valid_kind || !valid_state ||
            record.operation_id.IsNull() || record.plan_id.IsNull() ||
            !operation_ids.insert(record.operation_id).second ||
            record.outputs.empty() || record.outputs.size() > 64 ||
            record.maximum_fee.value <= 0 ||
            !MoneyRange(record.maximum_fee.value) ||
            !MoneyRange(record.actual_fee.value) ||
            record.actual_fee.value > record.maximum_fee.value ||
            record.created_at <= 0 || record.updated_at < record.created_at ||
            ((record.state == ProviderMaintenanceState::BROADCAST ||
              record.state == ProviderMaintenanceState::CONFIRMED ||
              record.state == ProviderMaintenanceState::CONFLICT_SETTLED) &&
             record.transaction_id.IsNull()) ||
            ((record.state == ProviderMaintenanceState::PLANNED ||
              record.state == ProviderMaintenanceState::RELEASED) &&
             !record.transaction_id.IsNull())) {
            error = "PAYMASTER_INVALID_MAINTENANCE_RECORD";
            return false;
        }
        if ((record.IsPreparation() &&
             (record.version < 4 || record.preparation_authorization.IsNull() || record.preparation_request.IsNull())) ||
            (!record.IsPreparation() &&
             (!record.preparation_authorization.IsNull() || !record.preparation_request.IsNull() || !record.preparation_error.empty())) ||
            record.preparation_error.size() > 256) {
            error = "PAYMASTER_INVALID_PREPARATION_AUTHORIZATION";
            return false;
        }
        std::set<COutPoint> source_inputs;
        if (record.source_inputs.size() > 64 ||
            std::any_of(record.source_inputs.begin(),
                        record.source_inputs.end(),
                        [&](const COutPoint& source) {
                            return source.IsNull() ||
                                   !source_inputs.insert(source).second;
                        }) ||
            (record.kind ==
                     ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS
                 ? record.source_inputs.empty()
                 : !record.source_inputs.empty())) {
            error = "PAYMASTER_INVALID_MAINTENANCE_SOURCE_INPUTS";
            return false;
        }
        if (current_record) {
            const bool withdrawal =
                record.kind ==
                ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS;
            int witness_version{-1};
            std::vector<unsigned char> witness_program;
            const bool valid_excess =
                record.withdrawal_excess_amount.value > 0 &&
                record.withdrawal_excess_amount.value <=
                    MAX_DD_OUTPUT_CENTS &&
                record.withdrawal_excess_script_pub_key.IsWitnessProgram(
                    witness_version, witness_program) &&
                witness_version == 1 && witness_program.size() == 32 &&
                XOnlyPubKey{witness_program}.IsFullyValid();
            if ((withdrawal && !valid_excess) ||
                (!withdrawal &&
                 (!record.withdrawal_excess_script_pub_key.empty() ||
                  record.withdrawal_excess_amount.value != 0))) {
                error = "PAYMASTER_INVALID_MAINTENANCE_EXCESS_OUTPUT";
                return false;
            }
        }
        std::set<CScript> scripts;
        if (current_record &&
            record.kind ==
                ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS) {
            scripts.insert(record.withdrawal_excess_script_pub_key);
        }
        int64_t total_dgb{0};
        for (const ProviderMaintenanceOutput& output : record.outputs) {
            int witness_version{-1};
            std::vector<unsigned char> witness_program;
            if (!AddAmount(total_dgb, output.dgb_value.value) || !MoneyRange(total_dgb) ||
                (record.kind == ProviderMaintenanceKind::PREPARE_DGB && output.asset != PoolAsset::DGB) ||
                (record.kind == ProviderMaintenanceKind::PREPARE_CARRIER && output.asset != PoolAsset::DD_CARRIER) ||
                (output.purpose != PoolPurpose::ADMISSION &&
                 output.purpose != PoolPurpose::OPERATIONAL) ||
                (output.asset != PoolAsset::DGB &&
                 output.asset != PoolAsset::DD_CARRIER) ||
                !scripts.insert(output.script_pub_key).second ||
                !output.script_pub_key.IsWitnessProgram(
                    witness_version, witness_program) ||
                witness_version != 1 || witness_program.size() != 32 ||
                !XOnlyPubKey{witness_program}.IsFullyValid() ||
                (output.asset == PoolAsset::DGB
                     ? !MoneyRange(output.dgb_value.value) ||
                           output.dgb_value.value == 0 ||
                           output.carrier_value.value != 0
                     : output.dgb_value.value != 0 ||
                           output.carrier_value.value < 100 ||
                           output.carrier_value.value >
                               MAX_DD_OUTPUT_CENTS)) {
                error = "PAYMASTER_INVALID_MAINTENANCE_OUTPUT";
                return false;
            }
        }
    }
    return true;
}

bool ValidateProviderSetupAuthorization(const ProviderSetupAuthorization& authorization,
                                        std::string& error)
{
    if (authorization.version != ProviderSetupAuthorization::CURRENT_VERSION ||
        authorization.genesis_hash.IsNull() ||
        (authorization.generation == 0
             ? !authorization.plan_id.IsNull() || authorization.revoked
             : authorization.provider_id.IsNull() || authorization.plan_id.IsNull())) {
        error = "PAYMASTER_INVALID_SETUP_AUTHORIZATION";
        return false;
    }
    error.clear();
    return true;
}

bool PrepareProviderMaintenanceAdmission(ProviderMaintenanceLedger& ledger,
                                         size_t additional_records, int64_t now,
                                         std::string& error)
{
    if (!ValidateProviderMaintenanceLedger(ledger, error)) return false;
    if (now <= 0 || additional_records > 256) {
        error = "PAYMASTER_INVALID_MAINTENANCE_RESERVATION";
        return false;
    }
    ProviderMaintenanceLedger candidate{ledger};
    candidate.version = ProviderMaintenanceLedger::CURRENT_VERSION;
    candidate.accounting_time_high_water = EffectiveAccountingTime(now, candidate.accounting_time_high_water);
    PruneProviderMaintenanceLedger(candidate, candidate.accounting_time_high_water);
    if (candidate.records.size() > 256 - additional_records) {
        error = "PAYMASTER_MAINTENANCE_RECORD_LIMIT";
        return false;
    }
    ledger = std::move(candidate);
    return true;
}

bool SummarizeProviderMaintenanceBudget(const ProviderMaintenanceLedger& ledger,
                                        int64_t now,
                                        ProviderMaintenanceBudgetUsage& usage,
                                        std::string& error)
{
    usage = {};
    if (!ValidateProviderMaintenanceLedger(ledger, error)) return false;
    if (now <= 0) {
        error = "PAYMASTER_INVALID_MAINTENANCE_TIME";
        return false;
    }
    ProviderMaintenanceBudgetUsage result;
    result.accounting_time = EffectiveAccountingTime(now, ledger.accounting_time_high_water);
    for (const ProviderMaintenanceRecord& record : ledger.records) {
        if (record.IsPreparation()) continue;
        bool valid{true};
        if (record.state == ProviderMaintenanceState::PLANNED) {
            valid = AddAmount(result.planned_fee.value, record.maximum_fee.value) &&
                    AddAmount(result.reserved_fee.value, record.maximum_fee.value);
        } else if (record.HasUnresolvedTransaction()) {
            // Conflicts and local abandonment can reverse. Their retained
            // signatures remain outstanding, even beyond the rolling windows.
            // An older record without an observed fee retains its full limit.
            const int64_t exposure = record.actual_fee.value > 0
                ? record.actual_fee.value : record.maximum_fee.value;
            valid = AddAmount(result.broadcast_fee.value, exposure) &&
                    AddAmount(result.reserved_fee.value, exposure);
        } else if (record.state == ProviderMaintenanceState::CONFIRMED ||
                   record.state == ProviderMaintenanceState::CONFLICT_SETTLED) {
            if (record.updated_at >= result.accounting_time - SAFETY_HOUR_SECONDS) {
                valid = AddAmount(result.spent_last_hour.value, record.actual_fee.value);
            }
            if (record.updated_at >= result.accounting_time - SAFETY_DAY_SECONDS) {
                valid = valid && AddAmount(result.spent_last_day.value, record.actual_fee.value);
            }
        }
        if (!valid) {
            error = "PAYMASTER_MAINTENANCE_BUDGET_OVERFLOW";
            return false;
        }
    }
    result.total_last_hour = result.reserved_fee;
    result.total_last_day = result.reserved_fee;
    if (!AddAmount(result.total_last_hour.value, result.spent_last_hour.value) ||
        !AddAmount(result.total_last_day.value, result.spent_last_day.value)) {
        error = "PAYMASTER_MAINTENANCE_BUDGET_OVERFLOW";
        return false;
    }
    usage = result;
    return true;
}

bool CheckProviderRefillBudget(const ProviderMaintenanceLedger& ledger,
                               const ProviderLiquidityPolicy& policy,
                               int64_t now, std::string& error)
{
    if (!ValidateProviderLiquidityPolicy(policy, error)) return false;
    if (!policy.automatic_replenishment || !policy.paid_maintenance_approved) {
        error = "PAYMASTER_MAINTENANCE_APPROVAL_REQUIRED";
        return false;
    }
    ProviderMaintenanceBudgetUsage usage;
    if (!SummarizeProviderMaintenanceBudget(ledger, now, usage, error) ||
        !CheckMaintenanceFeeLimits(usage, policy, policy.maximum_maintenance_fee_per_transaction, error)) {
        return false;
    }
    ProviderMaintenanceLedger candidate{ledger};
    return PrepareProviderMaintenanceAdmission(candidate, 1, usage.accounting_time, error);
}

bool ReserveProviderMaintenanceBudget(ProviderMaintenanceLedger& ledger,
                                      const ProviderLiquidityPolicy& policy,
                                      ProviderMaintenanceRecord record,
                                      int64_t now,
                                      std::string& error)
{
    if (!ValidateProviderLiquidityPolicy(policy, error) ||
        !ValidateProviderMaintenanceLedger(ledger, error)) {
        return false;
    }
    // A carrier withdrawal carries its own exact plan approval. It must not
    // require recurring paid refill approval, which would force operators to
    // enable refill to withdraw earned DD. Its fee still counts against the
    // shared maintenance fee limits, including unresolved signed exposure.
    const bool approved{policy.paid_maintenance_approved || record.IsCarrierWithdrawal()};
    if (record.IsPreparation() || !approved ||
        record.version != ProviderMaintenanceRecord::CURRENT_VERSION ||
        record.maximum_fee.value <= 0 ||
        record.maximum_fee.value >
            policy.maximum_maintenance_fee_per_transaction.value ||
        record.state != ProviderMaintenanceState::PLANNED ||
        !record.transaction_id.IsNull() || record.actual_fee.value != 0 ||
        now <= 0) {
        error = approved
            ? "PAYMASTER_INVALID_MAINTENANCE_RESERVATION"
            : "PAYMASTER_MAINTENANCE_APPROVAL_REQUIRED";
        return false;
    }
    const auto existing = std::find_if(
        ledger.records.begin(), ledger.records.end(),
        [&](const ProviderMaintenanceRecord& candidate) {
            return candidate.operation_id == record.operation_id;
        });
    if (existing != ledger.records.end()) {
        if (existing->plan_id == record.plan_id &&
            existing->kind == record.kind &&
            existing->outputs == record.outputs &&
            existing->source_inputs == record.source_inputs &&
            existing->withdrawal_excess_script_pub_key ==
                record.withdrawal_excess_script_pub_key &&
            existing->withdrawal_excess_amount ==
                record.withdrawal_excess_amount &&
            existing->maximum_fee == record.maximum_fee) {
            return true;
        }
        error = "PAYMASTER_MAINTENANCE_OPERATION_CONFLICT";
        return false;
    }
    ProviderMaintenanceBudgetUsage usage;
    if (!SummarizeProviderMaintenanceBudget(ledger, now, usage, error)) return false;
    const int64_t effective_now = usage.accounting_time;
    record.created_at = effective_now;
    record.updated_at = effective_now;
    ProviderMaintenanceLedger shape_check;
    shape_check.accounting_time_high_water = effective_now;
    shape_check.records.push_back(record);
    if (!ValidateProviderMaintenanceLedger(shape_check, error)) {
        return false;
    }
    if (!CheckMaintenanceFeeLimits(usage, policy, record.maximum_fee, error)) return false;
    ProviderMaintenanceLedger updated{ledger};
    if (!PrepareProviderMaintenanceAdmission(updated, 1, effective_now, error)) return false;
    updated.records.push_back(std::move(record));
    if (!ValidateProviderMaintenanceLedger(updated, error)) return false;
    ledger = std::move(updated);
    return true;
}

bool SpendProviderMaintenanceBudget(ProviderMaintenanceLedger& ledger,
                                    const uint256& operation_id,
                                    const uint256& transaction_id,
                                    DGBSatoshis actual_fee,
                                    int64_t now,
                                    std::string& error)
{
    if (!ValidateProviderMaintenanceLedger(ledger, error) ||
        operation_id.IsNull() || transaction_id.IsNull() ||
        !MoneyRange(actual_fee.value) || now <= 0) {
        if (error.empty()) error = "PAYMASTER_INVALID_MAINTENANCE_SPEND";
        return false;
    }
    for (ProviderMaintenanceRecord& record : ledger.records) {
        if (record.operation_id != operation_id) continue;
        if (record.state == ProviderMaintenanceState::BROADCAST ||
            record.state == ProviderMaintenanceState::CONFIRMED) {
            if (record.transaction_id == transaction_id &&
                record.actual_fee == actual_fee) return true;
            error = "PAYMASTER_MAINTENANCE_OPERATION_CONFLICT";
            return false;
        }
        if (record.state != ProviderMaintenanceState::PLANNED ||
            actual_fee.value > record.maximum_fee.value) {
            error = "PAYMASTER_MAINTENANCE_FEE_EXCEEDED";
            return false;
        }
        const int64_t effective_now = EffectiveAccountingTime(
            now, ledger.accounting_time_high_water);
        ledger.accounting_time_high_water = effective_now;
        record.transaction_id = transaction_id;
        record.actual_fee = actual_fee;
        record.state = ProviderMaintenanceState::BROADCAST;
        record.updated_at = effective_now;
        return true;
    }
    error = "PAYMASTER_MAINTENANCE_RESERVATION_MISSING";
    return false;
}

bool ReleaseProviderMaintenanceBudget(ProviderMaintenanceLedger& ledger,
                                      const uint256& operation_id,
                                      int64_t now,
                                      std::string& error)
{
    if (!ValidateProviderMaintenanceLedger(ledger, error) ||
        operation_id.IsNull() || now <= 0) {
        if (error.empty()) error = "PAYMASTER_INVALID_MAINTENANCE_RELEASE";
        return false;
    }
    for (ProviderMaintenanceRecord& record : ledger.records) {
        if (record.operation_id != operation_id) continue;
        if (record.state == ProviderMaintenanceState::RELEASED) return true;
        if (record.state != ProviderMaintenanceState::PLANNED) {
            error = "PAYMASTER_MAINTENANCE_ALREADY_BROADCAST";
            return false;
        }
        const int64_t effective_now = EffectiveAccountingTime(
            now, ledger.accounting_time_high_water);
        ledger.accounting_time_high_water = effective_now;
        record.state = ProviderMaintenanceState::RELEASED;
        record.updated_at = effective_now;
        return true;
    }
    error = "PAYMASTER_MAINTENANCE_RESERVATION_MISSING";
    return false;
}

bool ValidateProviderPoolEntries(const std::vector<ProviderPoolEntry>& entries,
                                 std::string& error)
{
    error.clear();
    if (entries.size() > 256) {
        error = "PAYMASTER_POOL_TOO_LARGE";
        return false;
    }
    std::set<COutPoint> outpoints;
    for (const ProviderPoolEntry& entry : entries) {
        int witness_version{-1};
        std::vector<unsigned char> witness_program;
        if (entry.version != ProviderPoolEntry::CURRENT_VERSION ||
            (entry.purpose != PoolPurpose::ADMISSION && entry.purpose != PoolPurpose::OPERATIONAL) ||
            (entry.asset != PoolAsset::DGB && entry.asset != PoolAsset::DD_CARRIER) ||
            (entry.state != PoolEntryState::AVAILABLE && entry.state != PoolEntryState::RESERVED &&
             entry.state != PoolEntryState::PENDING_SUCCESSOR && entry.state != PoolEntryState::SPENT &&
             entry.state != PoolEntryState::COMMITTED && entry.state != PoolEntryState::RELEASED &&
             entry.state != PoolEntryState::INVALIDATED) ||
            entry.outpoint.IsNull() ||
            !outpoints.insert(entry.outpoint).second || entry.updated_at <= 0 ||
            !entry.script_pub_key.IsWitnessProgram(witness_version, witness_program) ||
            witness_version != 1 || witness_program.size() != 32 ||
            !XOnlyPubKey{witness_program}.IsFullyValid()) {
            error = "PAYMASTER_INVALID_POOL_ENTRY";
            return false;
        }
        const bool requires_binding = entry.state == PoolEntryState::RESERVED ||
                                      entry.state == PoolEntryState::PENDING_SUCCESSOR ||
                                      entry.state == PoolEntryState::COMMITTED;
        if (requires_binding != !entry.reservation_id.IsNull()) {
            error = "PAYMASTER_INVALID_POOL_RESERVATION";
            return false;
        }
        const bool successor_state = entry.state == PoolEntryState::PENDING_SUCCESSOR;
        if ((successor_state && entry.origin_commit_key.IsNull()) ||
            (successor_state && entry.reservation_id != entry.origin_commit_key)) {
            error = "PAYMASTER_INVALID_POOL_PROVENANCE";
            return false;
        }
        if (entry.asset == PoolAsset::DGB) {
            if (!MoneyRange(entry.dgb_value.value) ||
                entry.dgb_value.value == 0 ||
                entry.carrier_value.value != 0 ||
                (entry.purpose == PoolPurpose::ADMISSION &&
                 entry.dgb_value.value < MIN_ADMISSION_DGB_SATOSHIS)) {
                error = "PAYMASTER_INVALID_POOL_DGB";
                return false;
            }
        } else if (entry.dgb_value.value != 0 || entry.carrier_value.value < 100 ||
                   entry.carrier_value.value > MAX_DD_OUTPUT_CENTS) {
            error = "PAYMASTER_INVALID_POOL_CARRIER";
            return false;
        }
    }
    return true;
}

uint8_t SupportedProviderPoolFundingModels(const ProviderPoolReadiness& pool, const ProviderPolicy& policy)
{
    if (pool.admission_dgb < REQUIRED_ADMISSION_SLOTS || pool.operational_dgb == 0) return 0;
    uint8_t models{0};
    if (PolicyAllowsFundingModel(policy, FundingModel::SPONSORED)) models |= FUNDING_MODEL_SPONSORED;
    if (PolicyAllowsFundingModel(policy, FundingModel::USER_PAID) &&
        pool.admission_carriers >= REQUIRED_ADMISSION_SLOTS && pool.operational_carriers > 0) models |= FUNDING_MODEL_USER_PAID;
    return models;
}

bool IsProviderCarrierUsable(DDCents carrier, const ProviderPolicy* policy)
{
    std::string error;
    if (policy && !ValidateProviderPolicy(*policy, error)) return false;
    if (carrier.value < 100 || carrier.value > MAX_DD_OUTPUT_CENTS) return false;
    // Zero-rate offers retain the existing carrier-pool requirement, although
    // their actual Capacity requests do not consume a fee carrier.
    if (policy && policy->fee_rate_bps == 0) return true;
    const DDCents headroom{policy && policy->maximum_user_paid_service_fee.value > 0
                              ? std::min<int64_t>(99, policy->maximum_user_paid_service_fee.value)
                              : 99};
    return ComputeCarrierSuccessor(carrier, headroom, error).has_value();
}

bool IsProviderPoolEntryReady(const ProviderPoolEntry& entry, const ProviderPolicy& policy,
                              int32_t tip_height, int32_t minimum_confirmations,
                              const std::set<COutPoint>& unavailable_inputs)
{
    if (entry.state != PoolEntryState::AVAILABLE || unavailable_inputs.count(entry.outpoint) ||
        minimum_confirmations <= 0 || entry.confirmation_height <= 0 || entry.confirmation_height > tip_height ||
        tip_height - entry.confirmation_height + 1 < minimum_confirmations) return false;
    if (entry.purpose == PoolPurpose::ADMISSION) return true;
    return entry.asset == PoolAsset::DGB ? IsProviderOperationalDGBValue(entry.dgb_value, policy)
                                         : IsProviderCarrierUsable(entry.carrier_value, &policy);
}

ProviderPoolReadiness EvaluateProviderPoolReadiness(
    const std::vector<ProviderPoolEntry>& entries,
    const ProviderPolicy& policy,
    int32_t tip_height,
    int32_t minimum_confirmations,
    const std::set<COutPoint>& unavailable_inputs)
{
    ProviderPoolReadiness result;
    std::string error;
    if (!ValidateProviderPolicy(policy, error)) {
        result.errors.push_back(error);
        return result;
    }
    if (!ValidateProviderPoolEntries(entries, error)) {
        result.errors.push_back(error);
        return result;
    }
    if (tip_height < 0 || minimum_confirmations <= 0) {
        result.errors.push_back("PAYMASTER_INVALID_CONFIRMATION_POLICY");
        return result;
    }
    for (const ProviderPoolEntry& entry : entries) {
        if (!IsProviderPoolEntryReady(entry, policy, tip_height, minimum_confirmations, unavailable_inputs)) continue;
        if (entry.purpose == PoolPurpose::ADMISSION && entry.asset == PoolAsset::DGB) {
            ++result.admission_dgb;
        } else if (entry.purpose == PoolPurpose::ADMISSION) {
            ++result.admission_carriers;
        } else if (entry.asset == PoolAsset::DGB) {
            ++result.operational_dgb;
        } else {
            ++result.operational_carriers;
        }
    }
    const bool user_paid = PolicyAllowsFundingModel(policy, FundingModel::USER_PAID);
    const uint8_t models = SupportedProviderPoolFundingModels(result, policy);
    result.complete_operational_slots = (models & FUNDING_MODEL_SPONSORED)
        ? result.operational_dgb : (models & FUNDING_MODEL_USER_PAID)
        ? std::min(result.operational_dgb, result.operational_carriers) : 0;
    if (result.admission_dgb < REQUIRED_ADMISSION_SLOTS) {
        result.errors.push_back("PAYMASTER_ADMISSION_DGB_MISSING");
    }
    if (models == 0 && user_paid && result.admission_carriers < REQUIRED_ADMISSION_SLOTS) {
        result.errors.push_back("PAYMASTER_ADMISSION_CARRIERS_MISSING");
    }
    if (result.complete_operational_slots == 0) {
        result.errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    }
    result.ready = result.errors.empty();
    return result;
}

uint256 GetProviderPolicyHash(const ProviderPolicy& policy)
{
    HashWriter hasher = TaggedHash(
        policy.version == ProviderPolicy::LEGACY_VERSION
            ? "DigiByte Paymaster Policy v1"
            : "DigiByte Paymaster Policy v2");
    hasher << policy;
    return hasher.GetSHA256();
}

uint256 GetProviderSafetyPolicyHash(const ProviderSafetyPolicy& policy)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Safety Policy v1");
    hasher << policy;
    return hasher.GetSHA256();
}

uint32_t ProviderServiceFeeRate(const ProviderPolicy& policy, FundingModel model)
{
    if (model != FundingModel::USER_PAID) return 0;
    return policy.UsesMerchantTariff() ? DiscountedMerchantRate(policy.fee_rate_bps) : policy.fee_rate_bps;
}

std::optional<ServiceFeePlan> EvaluateServiceFee(const ProviderPolicy& policy,
                                                 FundingModel model,
                                                 DDCents payment,
                                                 std::string& error)
{
    if (!ValidateProviderPolicy(policy, error)) return std::nullopt;
    if (!PolicyAllowsFundingModel(policy, model)) {
        error = "PAYMASTER_FUNDING_MODEL_NOT_ALLOWED";
        return std::nullopt;
    }
    if (payment.value < policy.min_payment.value || payment.value > policy.max_payment.value) {
        error = "PAYMASTER_PAYMENT_OUTSIDE_POLICY";
        return std::nullopt;
    }

    DDCents fee{0};
    if (policy.UsesMerchantTariff()) {
        const auto priced{PriceMerchantTariff(payment, policy.fee_rate_bps, policy.maximum_user_paid_service_fee)};
        if (!priced) {
            error = "PAYMASTER_INVALID_MERCHANT_TARIFF";
            return std::nullopt;
        }
        fee = priced->service_fee;
    } else if (model == FundingModel::USER_PAID) {
        const auto computed = ComputePaymasterFee(
            payment, ProviderServiceFeeRate(policy, model),
            policy.maximum_user_paid_service_fee);
        if (!computed) {
            error = "PAYMASTER_INVALID_SERVICE_FEE";
            return std::nullopt;
        }
        fee = *computed;
    }
    ServiceFeePlan result;
    result.payment = payment;
    result.service_fee = fee;
    result.total_user_charge = DDCents{payment.value + fee.value};
    if (fee.value == 0)
        result.output_kind = FeeOutputKind::NONE;
    else if (fee.value < 100)
        result.output_kind = FeeOutputKind::CARRIER_SUCCESSOR;
    else
        result.output_kind = FeeOutputKind::PROVIDER_OUTPUT;
    error.clear();
    return result;
}

} // namespace DigiDollar::Paymaster
