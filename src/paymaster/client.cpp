// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Pure client-side offer selection and payment-intent construction.
 * Candidate ranking may choose a provider, but only the later wallet-local
 * authorization manifest can permit DD inputs to be signed.
 */

#include <paymaster/client.h>
#include <hash.h>
#include <paymaster/reservation.h>

#include <algorithm>
#include <limits>
#include <set>

namespace DigiDollar::Paymaster {
namespace {

bool IsP2TR(const CScript& script)
{
    int version{-1};
    std::vector<unsigned char> program;
    return script.IsWitnessProgram(version, program) && version == 1 && program.size() == 32 &&
           XOnlyPubKey{program}.IsFullyValid();
}

} // namespace

uint256 CanonicalClientRequestHash(
    const std::string& request_id, const CScript& recipient_script,
    DDCents order_amount, DDCents fee_cap, const std::vector<COutPoint>& inputs,
    FeeMode mode, PrivacyProfile privacy, SelectionMode selection,
    int maximum_attempts, bool subtract_fee, bool send_all,
    const std::optional<XOnlyPubKey>& restricted_key,
    const std::optional<RestrictedServiceDescriptor>& descriptor,
    const std::optional<SponsorshipCapability>& capability)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster RPC Request v1");
    hasher << request_id << recipient_script << order_amount << fee_cap << inputs
           << static_cast<uint8_t>(mode) << static_cast<uint8_t>(privacy)
           << static_cast<uint8_t>(selection) << maximum_attempts;
    if (subtract_fee || send_all) {
        hasher << std::string{"gross-amount-v1"} << order_amount << subtract_fee << send_all;
    }
    if (restricted_key) {
        hasher << *restricted_key << GetRestrictedDescriptorSignatureHash(*descriptor)
               << GetSponsorshipCapabilityHash(*capability);
    }
    return hasher.GetSHA256();
}

uint256 ProviderFirstClientRequestHash(const uint256& public_request_hash)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Provider-first Client Order v1");
    hasher << public_request_hash;
    return hasher.GetSHA256();
}

uint256 ProviderFirstClientRequestHash(const uint256& public_request_hash, const uint256& previous_session_id)
{
    if (previous_session_id.IsNull()) return ProviderFirstClientRequestHash(public_request_hash);
    HashWriter hasher = TaggedHash("DigiByte Paymaster Provider-first Replacement Order v1");
    hasher << public_request_hash << previous_session_id;
    return hasher.GetSHA256();
}

uint256 ReplacementCapClientRequestHash(const uint256& request_hash, DGBSatoshis maximum_replacement_fee)
{
    if (maximum_replacement_fee.value == 0) return request_hash;
    HashWriter hasher = TaggedHash("DigiByte Paymaster Order Replacement Cap v1");
    return (hasher << request_hash << maximum_replacement_fee).GetSHA256();
}

uint256 MerchantVoucherClientRequestHash(const uint256& public_request_hash, const uint256& voucher_commitment)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Merchant Voucher Client Order v1");
    hasher << public_request_hash << voucher_commitment;
    return hasher.GetSHA256();
}

uint256 BatchClientRequestHash(const uint256& public_request_hash,
                              const std::vector<PaymentBatchRecipient>& recipients,
                              CollaborativeSigningOrder order, const uint256& previous_session_id)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Canonical Batch Order v1");
    return (hasher << public_request_hash << recipients << static_cast<uint8_t>(order) << previous_session_id).GetSHA256();
}

uint256 SponsoredBatchClientRequestHash(const uint256& public_request_hash,
                                        const std::vector<PaymentBatchRecipient>& recipients)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Sponsored Batch Order v1");
    hasher << public_request_hash << recipients;
    return hasher.GetSHA256();
}

bool CanSelectAnotherProvider(const ClientPaymentOrder& order, const PaymentSession& session, int64_t now)
{
    // Provider-first switches require a new order. V1 did not record
    // whether the user had pinned an offer.
    return order.SigningOrder() == CollaborativeSigningOrder::USER_FIRST && order.BaseVersion() >= 2 &&
           order.preferred_provider.IsNull() && order.preferred_offer.IsNull() &&
           session.attempt_ids.size() < order.maximum_attempts && session.created_at > 0 && now > 0 &&
           !TimeDeltaExceeds(now, session.created_at, DEFAULT_RETRY_SECONDS - 1);
}

bool ValidateClientPaymentOrder(const ClientPaymentOrder& order,
    const PaymentSession& session, const PaymentIntent* intent,
    const uint256& expected_genesis, std::string& error)
{
    error.clear();
    const auto signing_order{order.SigningOrder()};
    const bool provider_first{signing_order == CollaborativeSigningOrder::PROVIDER_FIRST};
    const bool replacement{order.IsLinkedOrder()};
    const bool merchant{order.UsesMerchantVoucher()};
    const bool batch{order.IsSponsoredBatch()};
    const bool fixed_order{merchant || (batch && !order.IsCanonicalBatch())};
    if (batch) {
        const auto total = ValidatePaymentBatch(order.batch_recipients, /*minimum_dd=*/100, error);
        if (!total) return false;
        if (!order.recipient_script.empty() || *total != order.requested_amount || order.subtract_fee || order.send_all ||
            (order.IsCanonicalBatch() && !IsCanonicalPaymentBatch(order.batch_recipients))) {
            error = "PAYMASTER_CLIENT_ORDER_INVALID";
            return false;
        }
    }
    if ((!provider_first && order.version != 1 && order.version != ClientPaymentOrder::CURRENT_VERSION && order.version != ClientPaymentOrder::USER_FIRST_BATCH_VERSION) ||
        order.AllowsFeeReplacement() != (order.maximum_replacement_fee.value != 0) ||
        (order.AllowsFeeReplacement() && (!provider_first || !MoneyRange(order.maximum_replacement_fee.value) ||
         order.maximum_replacement_fee.value <= MIN_PAYMASTER_TX_FEE)) ||
        session.provider_side ||
        replacement != !order.previous_session_id.IsNull() || order.previous_session_id == session.session_id ||
        (replacement && (order.preferred_provider.IsNull() || order.maximum_attempts != 1 || order.subtract_fee || order.send_all)) ||
        merchant != !order.merchant_voucher_commitment.IsNull() ||
        (fixed_order && (order.maximum_attempts != 1 || order.subtract_fee || order.send_all || order.fee_mode != FeeMode::PAYMASTER)) ||
        order.preferred_provider.IsNull() != order.preferred_offer.IsNull() ||
        order.genesis_hash != expected_genesis ||
        order.request_id != session.request_id || !IsCanonicalRequestId(order.request_id) ||
        order.session_id.IsNull() || order.session_id != session.session_id ||
        order.canonical_request_hash.IsNull() || order.canonical_request_hash != session.canonical_request_hash ||
        order.fee_mode != session.fee_mode_requested ||
        (order.fee_mode != FeeMode::PAYMASTER && order.fee_mode != FeeMode::AUTO) ||
        (order.privacy != PrivacyProfile::STANDARD && order.privacy != PrivacyProfile::HIGH) ||
        (order.selection != SelectionMode::LOWEST_TOTAL_COST && order.selection != SelectionMode::PRIVACY_WEIGHTED) ||
        order.maximum_attempts < 1 || order.maximum_attempts > 16 ||
        (order.privacy == PrivacyProfile::HIGH && order.maximum_attempts != 1) ||
        order.requested_amount.value < 100 || order.requested_amount.value > MAX_DD_OUTPUT_CENTS ||
        order.maximum_service_fee.value < 0 || order.maximum_service_fee.value > MAX_DD_OUTPUT_CENTS ||
        order.requested_amount != session.requested_amount ||
        order.subtract_fee != session.subtract_paymaster_fee_from_amount ||
        order.send_all != session.send_all_spendable_dd || (order.send_all && !order.subtract_fee) ||
        (!batch && (!order.batch_recipients.empty() || !IsP2TR(order.recipient_script))) || order.user_inputs.empty() ||
        order.user_inputs.size() > MAX_PAYMENT_INTENT_INPUTS ||
        std::any_of(order.user_inputs.begin(), order.user_inputs.end(), [](const COutPoint& input) { return input.IsNull(); }) ||
        std::set<COutPoint>(order.user_inputs.begin(), order.user_inputs.end()).size() != order.user_inputs.size() ||
        (!session.user_inputs.empty() && order.user_inputs != session.user_inputs)) {
        error = "PAYMASTER_CLIENT_ORDER_INVALID";
        return false;
    }
    // The existing hash implementation remains the sole definition of material
    // request identity. Replay metadata must prove it describes that same order.
    const uint256 public_request_hash{CanonicalClientRequestHash(order.request_id, order.recipient_script,
            order.requested_amount, order.maximum_service_fee, order.user_inputs,
            order.fee_mode, order.privacy, order.selection, order.maximum_attempts,
            order.subtract_fee, order.send_all, std::nullopt, std::nullopt, std::nullopt)};
    const auto authorized_request{merchant ? MerchantVoucherClientRequestHash(public_request_hash, order.merchant_voucher_commitment)
        : public_request_hash};
    const auto request_hash{order.IsCanonicalBatch() ? BatchClientRequestHash(authorized_request, order.batch_recipients, signing_order, order.previous_session_id)
        : batch ? SponsoredBatchClientRequestHash(authorized_request, order.batch_recipients)
        : merchant || !provider_first ? authorized_request : ProviderFirstClientRequestHash(authorized_request, order.previous_session_id)};
    if (ReplacementCapClientRequestHash(request_hash, order.maximum_replacement_fee) != session.canonical_request_hash ||
        (intent && (!PaymentIntentMatchesSigningOrder(*intent, signing_order) || intent->genesis_hash != expected_genesis ||
            merchant != (intent->UsesMerchantVoucher()) ||
            batch != intent->IsSponsoredBatch() || order.IsCanonicalBatch() != intent->IsCanonicalBatch() ||
            intent->maximum_replacement_fee != order.maximum_replacement_fee ||
            intent->AllowsFeeReplacement() != order.AllowsFeeReplacement() ||
            (batch && (intent->batch_recipients != order.batch_recipients || intent->recipient_amount != order.requested_amount)) ||
            (merchant && (intent->sponsorship_authorization_hash != order.merchant_voucher_commitment ||
                          intent->recipient_amount != order.requested_amount)) ||
            intent->session_id != session.session_id ||
            intent->request_id != session.request_id ||
            intent->canonical_request_hash != session.canonical_request_hash ||
            intent->recipient_script != order.recipient_script ||
            intent->user_dd_inputs != order.user_inputs ||
            intent->requested_fee_mode != order.fee_mode ||
            intent->privacy_profile != order.privacy || intent->selection_mode != order.selection ||
            (!order.preferred_provider.IsNull() && (intent->provider_id != order.preferred_provider ||
                intent->offer_id != order.preferred_offer))))) {
        error = "PAYMASTER_CLIENT_ORDER_BINDING_MISMATCH";
        return false;
    }
    return true;
}

bool OfferCandidateLess(const OfferCandidate& lhs, const OfferCandidate& rhs,
                        bool fixed_user_total)
{
    if (lhs.IsRecommendationDeprioritized() != rhs.IsRecommendationDeprioritized()) {
        return !lhs.IsRecommendationDeprioritized();
    }
    if (fixed_user_total) {
        if (lhs.service_fee.value != rhs.service_fee.value) return lhs.service_fee.value < rhs.service_fee.value;
        if (lhs.payment.value != rhs.payment.value) return lhs.payment.value > rhs.payment.value;
    } else if (lhs.user_total.value != rhs.user_total.value) {
        return lhs.user_total.value < rhs.user_total.value;
    }
    if (lhs.reliability.sufficient_data != rhs.reliability.sufficient_data) {
        return lhs.reliability.sufficient_data;
    }
    if (lhs.reliability.sufficient_data &&
        lhs.reliability.success_rate_basis_points != rhs.reliability.success_rate_basis_points) {
        return lhs.reliability.success_rate_basis_points > rhs.reliability.success_rate_basis_points;
    }
    const bool lhs_measured = lhs.latency_ewma_ms > 0;
    const bool rhs_measured = rhs.latency_ewma_ms > 0;
    if (lhs_measured != rhs_measured) return lhs_measured;
    if (lhs_measured && lhs.latency_ewma_ms != rhs.latency_ewma_ms) {
        return lhs.latency_ewma_ms < rhs.latency_ewma_ms;
    }
    if (lhs.provider_id != rhs.provider_id) return lhs.provider_id < rhs.provider_id;
    return lhs.terms.offer_id < rhs.terms.offer_id;
}

bool IsEndpointAllowedForPrivacyProfile(
    const CService& endpoint,
    PrivacyProfile privacy_profile,
    bool allow_local_endpoint)
{
    if (!IsSupportedPaymasterEndpoint(endpoint, allow_local_endpoint)) {
        return false;
    }
    switch (privacy_profile) {
    case PrivacyProfile::STANDARD:
        return true;
    case PrivacyProfile::HIGH:
        return endpoint.IsTor();
    }
    return false;
}

bool CheckPaymentRelayProfile(PrivacyProfile privacy, CollaborativeSigningOrder order, std::string& error)
{
    error.clear();
    if ((privacy != PrivacyProfile::STANDARD && privacy != PrivacyProfile::HIGH) ||
        (order != CollaborativeSigningOrder::USER_FIRST && order != CollaborativeSigningOrder::PROVIDER_FIRST)) {
        error = "PAYMASTER_INVALID_CLIENT_OPTIONS";
        return false;
    }
    // A provider-first client publishes the final itself. Its node can fall
    // back to ordinary relay when the Dandelion stem path is unavailable.
    if (privacy == PrivacyProfile::HIGH && order == CollaborativeSigningOrder::PROVIDER_FIRST) {
        error = "PAYMASTER_HIGH_PRIVACY_RELAY_UNAVAILABLE";
        return false;
    }
    return true;
}

std::optional<PaymentIntent> BuildUnsignedPaymentIntent(
    const OfferCandidate& offer,
    const PaymentIntentParameters& parameters,
    int64_t now,
    std::string& error)
{
    return BuildUnsignedPaymentIntent(offer, parameters, now, CollaborativeSigningOrder::USER_FIRST, error);
}

std::optional<PaymentIntent> BuildUnsignedPaymentIntent(
    const OfferCandidate& offer,
    const PaymentIntentParameters& parameters,
    int64_t now,
    CollaborativeSigningOrder order,
    std::string& error)
{
    const OfferTerms& terms = offer.terms;
    const bool batch = !parameters.batch_recipients.empty();
    const auto expected_fee = ComputePaymasterFee(
        offer.payment, terms.fee_rate_bps,
        terms.maximum_user_paid_service_fee);
    if (parameters.genesis_hash.IsNull() || offer.provider_id.IsNull() ||
        !IsCanonicalRequestId(parameters.request_id) || parameters.session_id.IsNull() ||
        parameters.client_nonce.IsNull() || parameters.canonical_request_hash.IsNull() ||
        (parameters.requested_fee_mode != FeeMode::PAYMASTER &&
         parameters.requested_fee_mode != FeeMode::AUTO) ||
        (parameters.privacy_profile != PrivacyProfile::STANDARD &&
         parameters.privacy_profile != PrivacyProfile::HIGH) ||
        (parameters.selection_mode != SelectionMode::LOWEST_TOTAL_COST &&
         parameters.selection_mode != SelectionMode::PRIVACY_WEIGHTED) ||
        parameters.user_dd_inputs.empty() ||
        parameters.user_dd_inputs.size() > MAX_PAYMENT_INTENT_INPUTS ||
        (!batch && !IsP2TR(parameters.recipient_script)) ||
        (batch && !parameters.canonical_batch && order != CollaborativeSigningOrder::PROVIDER_FIRST) ||
        (parameters.maximum_replacement_fee.value != 0 &&
         (order != CollaborativeSigningOrder::PROVIDER_FIRST || !MoneyRange(parameters.maximum_replacement_fee.value) ||
          parameters.maximum_replacement_fee.value <= MIN_PAYMASTER_TX_FEE)) ||
        (!parameters.user_dd_change_script.empty() && !IsP2TR(parameters.user_dd_change_script)) ||
        offer.payment.value < 100 || offer.payment.value > MAX_DD_OUTPUT_CENTS ||
        offer.payment.value < terms.min_payment.value || offer.payment.value > terms.max_payment.value ||
        !expected_fee || !(*expected_fee == offer.service_fee) ||
        terms.offer_id.IsNull() || terms.policy_hash.IsNull() || parameters.expires_at <= now ||
        TimeDeltaExceeds(parameters.expires_at, now, MAX_DIRECT_MESSAGE_TTL_SECONDS) ||
        parameters.expires_at > offer.announcement_expires_at) {
        error = "PAYMASTER_INVALID_INTENT_PARAMETERS";
        return std::nullopt;
    }
    std::set<COutPoint> unique_inputs;
    for (const COutPoint& input : parameters.user_dd_inputs) {
        if (input.IsNull() || !unique_inputs.insert(input).second) {
            error = "PAYMASTER_INVALID_INTENT_INPUTS";
            return std::nullopt;
        }
    }
    if (!ValidateSponsorshipBinding(terms.funding_model, terms.scope, terms.fee_rate_bps,
                                    offer.service_fee,
                                    parameters.sponsorship_authorization_hash, error, parameters.merchant_voucher)) {
        return std::nullopt;
    }

    PaymentIntent intent;
    if (parameters.canonical_batch && batch) {
        if (parameters.merchant_voucher) {
            intent.version = PaymentIntent::MERCHANT_INVOICE_BATCH_VERSION;
        } else {
            intent.version = order == CollaborativeSigningOrder::PROVIDER_FIRST
                ? PaymentIntent::PROVIDER_FIRST_BATCH_VERSION : PaymentIntent::USER_FIRST_BATCH_VERSION;
        }
    } else if (order == CollaborativeSigningOrder::PROVIDER_FIRST) {
        if (parameters.merchant_voucher) {
            intent.version = batch ? PaymentIntent::MERCHANT_BATCH_VERSION : PaymentIntent::MERCHANT_VOUCHER_VERSION;
        } else {
            intent.version = batch ? PaymentIntent::SPONSORED_BATCH_VERSION : PaymentIntent::PROVIDER_FIRST_VERSION;
        }
    }
    if (parameters.maximum_replacement_fee.value != 0) {
        intent.version |= FEE_REPLACEMENT_VERSION_FLAG;
        intent.maximum_replacement_fee = parameters.maximum_replacement_fee;
    }
    intent.genesis_hash = parameters.genesis_hash;
    intent.provider_id = offer.provider_id;
    intent.request_id = parameters.request_id;
    intent.session_id = parameters.session_id;
    intent.client_nonce = parameters.client_nonce;
    intent.canonical_request_hash = parameters.canonical_request_hash;
    intent.requested_fee_mode = parameters.requested_fee_mode;
    intent.privacy_profile = parameters.privacy_profile;
    intent.selection_mode = parameters.selection_mode;
    intent.user_dd_inputs = parameters.user_dd_inputs;
    intent.recipient_script = parameters.recipient_script;
    intent.recipient_amount = offer.payment;
    intent.batch_recipients = parameters.batch_recipients;
    intent.user_dd_change_script = parameters.user_dd_change_script;
    intent.offer_id = terms.offer_id;
    intent.funding_model = terms.funding_model;
    intent.sponsorship_scope = terms.scope;
    if (!PaymentIntentMatchesSigningOrder(intent, order)) {
        error = "PAYMASTER_INVALID_SIGNING_ORDER";
        return std::nullopt;
    }
    intent.policy_hash = terms.policy_hash;
    intent.sponsorship_authorization_hash = parameters.sponsorship_authorization_hash;
    intent.expires_at = parameters.expires_at;
    if (batch && !ValidateIntentRecipients(intent, error)) return std::nullopt;
    error.clear();
    return intent;
}

std::optional<PaymasterQuoteRequest> FinalizeQuoteRequest(
    PaymentIntent intent,
    const std::vector<XOnlyPubKey>& user_output_keys,
    const std::vector<std::vector<unsigned char>>& input_signatures,
    std::optional<RestrictedServiceDescriptor> restricted_descriptor,
    std::optional<SponsorshipCapability> restricted_capability,
    int64_t now,
    std::string& error)
{
    return FinalizeQuoteRequest(std::move(intent), user_output_keys, input_signatures,
        std::move(restricted_descriptor), std::move(restricted_capability), now,
        CollaborativeSigningOrder::USER_FIRST, error);
}

std::optional<PaymasterQuoteRequest> FinalizeQuoteRequest(
    PaymentIntent intent,
    const std::vector<XOnlyPubKey>& user_output_keys,
    const std::vector<std::vector<unsigned char>>& input_signatures,
    std::optional<RestrictedServiceDescriptor> restricted_descriptor,
    std::optional<SponsorshipCapability> restricted_capability,
    int64_t now,
    CollaborativeSigningOrder order,
    std::string& error)
{
    PaymasterQuoteRequest request;
    if (order == CollaborativeSigningOrder::PROVIDER_FIRST || intent.IsCanonicalBatch()) request.version = ProviderFirstQuoteVersion(intent);
    request.intent = std::move(intent);
    request.restricted_descriptor = std::move(restricted_descriptor);
    request.restricted_capability = std::move(restricted_capability);
    return FinalizeQuoteRequest(std::move(request), user_output_keys, input_signatures, now, order, error);
}

std::optional<PaymasterQuoteRequest> FinalizeQuoteRequest(
    PaymasterQuoteRequest request, const std::vector<XOnlyPubKey>& user_output_keys,
    const std::vector<std::vector<unsigned char>>& input_signatures, int64_t now,
    CollaborativeSigningOrder order, std::string& error)
{
    auto& intent{request.intent};
    if (input_signatures.size() != intent.user_dd_inputs.size()) {
        error = "PAYMASTER_INVALID_INTENT_SIGNATURE_COUNT";
        return std::nullopt;
    }
    intent.user_input_proofs.clear();
    intent.user_input_proofs.reserve(input_signatures.size());
    for (size_t index = 0; index < input_signatures.size(); ++index) {
        intent.user_input_proofs.push_back(
            UserInputControlProof{intent.user_dd_inputs[index], input_signatures[index]});
    }
    if (!ValidatePaymentIntent(intent, intent.genesis_hash, now, user_output_keys, order, error)) {
        return std::nullopt;
    }
    if (!ValidateQuoteRequestEnvelope(request, request.intent.genesis_hash, now, order, error)) {
        return std::nullopt;
    }
    error.clear();
    return request;
}

bool ValidateQuoteResponseForRequest(
    const PaymasterQuoteResponse& response,
    const PaymasterQuoteRequest& request,
    const OfferTerms& offer,
    const XOnlyPubKey& provider_identity_key,
    DDCents maximum_service_fee,
    int64_t now,
    std::string& error)
{
    const auto order{SigningOrderForDirectVersion(request.version)};
    if (!PaymentIntentMatchesSigningOrder(request.intent, order) ||
        !QuoteVersionMatchesSigningOrder(request.version, request.intent, order) ||
        !QuoteVersionMatchesSigningOrder(response.version, request.intent, order)) {
        error = "PAYMASTER_INVALID_SIGNING_ORDER";
        return false;
    }
    if (!ValidateQuoteResponseEnvelope(response, request.intent.genesis_hash, now, order, error)) return false;
    if (response.request_id != request.intent.request_id ||
        response.session_id != request.intent.session_id) {
        error = "PAYMASTER_QUOTE_RESPONSE_SESSION_MISMATCH";
        return false;
    }
    if (IsMerchantVoucherDirectProtocolVersion(request.version) &&
        !ValidateMerchantVoucherForQuote(request, response.quote, provider_identity_key, now, error)) return false;
    return ValidatePaymasterQuoteForClient(response.quote, request.intent, offer,
                                           provider_identity_key, maximum_service_fee,
                                           now, error);
}

namespace {
/** Shared advisory eligibility; amount projection and financial validation stay
 * with the normal, fixed-total and recovery candidate builders. */
template <typename Visitor>
void ForEachEligiblePublicOffer(
    const std::vector<Announcement>& announcements, uint8_t allowed_funding_models,
    const std::map<PaymasterId, PaymasterReliabilityRecord>& reliability,
    int64_t now, bool allow_local_endpoint, Visitor&& visit)
{
    for (const Announcement& announcement : announcements) {
        if (announcement.expires_at <= now || announcement.SupportsMerchantVouchers() || !announcement.identity_key.IsFullyValid() ||
            !IsSupportedPaymasterEndpoint(announcement.endpoint, allow_local_endpoint)) continue;
        const PaymasterId provider_id = GetPaymasterId(announcement.identity_key);
        ReliabilitySummary summary;
        int64_t latency_ewma_ms{0};
        const auto reputation = reliability.find(provider_id);
        if (reputation != reliability.end()) {
            if (!ValidateReliabilityRecord(reputation->second) || reputation->second.cooldown_until > now) continue;
            summary = SummarizeReliability(reputation->second, now);
            latency_ewma_ms = reputation->second.latency_ewma_ms;
        }
        for (const OfferTerms& terms : announcement.offers) {
            const uint8_t model_bit = uint8_t{1} << static_cast<uint8_t>(terms.funding_model);
            if ((allowed_funding_models & model_bit) == 0 || terms.scope != SponsorshipScope::PUBLIC) continue;
            if (terms.funding_model == FundingModel::SPONSORED && terms.fee_rate_bps != 0) continue;
            visit(announcement, terms, provider_id, summary, latency_ewma_ms);
        }
    }
}

std::vector<OfferCandidate> BuildCandidates(
    const std::vector<Announcement>& announcements,
    DDCents payment,
    uint8_t allowed_funding_models,
    DDCents maximum_service_fee,
    const std::map<PaymasterId, PaymasterReliabilityRecord>& reliability,
    int64_t now,
    std::string& error,
    bool recovery,
    bool allow_local_endpoint)
{
    std::vector<OfferCandidate> result;
    const int64_t maximum_basis = recovery ? MAX_DD_OUTPUT_CENTS * MAX_PAYMENT_INTENT_INPUTS : MAX_DD_OUTPUT_CENTS;
    if (payment.value < 100 || payment.value > maximum_basis ||
        maximum_service_fee.value < 0 || allowed_funding_models == 0 || now <= 0) {
        error = "PAYMASTER_INVALID_OFFER_REQUEST";
        return result;
    }
    ForEachEligiblePublicOffer(announcements, allowed_funding_models, reliability, now, allow_local_endpoint,
        [&](const Announcement& announcement, const OfferTerms& terms, const PaymasterId& provider_id,
            const ReliabilitySummary& summary, int64_t latency_ewma_ms) {
            if (!recovery && (payment.value < terms.min_payment.value || payment.value > terms.max_payment.value)) return;
            const auto fee = recovery
                ? ComputePaymasterRecoveryFee(payment, terms.fee_rate_bps, terms.maximum_user_paid_service_fee)
                : ComputePaymasterFee(payment, terms.fee_rate_bps, terms.maximum_user_paid_service_fee);
            if (!fee || fee->value > maximum_service_fee.value ||
                fee->value > std::numeric_limits<int64_t>::max() - payment.value) return;
            result.push_back(OfferCandidate{
                provider_id, announcement.identity_key, announcement.display_name, announcement.endpoint,
                announcement.sequence, announcement.expires_at, terms,
                recovery ? DDCents{payment.value - fee->value} : payment, *fee,
                recovery ? payment : DDCents{payment.value + fee->value}, summary, latency_ewma_ms});
        });
    std::sort(result.begin(), result.end(), [recovery](const OfferCandidate& lhs, const OfferCandidate& rhs) {
        return OfferCandidateLess(lhs, rhs, /*fixed_user_total=*/recovery);
    });
    error.clear();
    return result;
}
} // namespace

std::vector<OfferCandidate> BuildOfferCandidates(
    const std::vector<Announcement>& announcements, DDCents payment,
    uint8_t allowed_funding_models, DDCents maximum_service_fee,
    const std::map<PaymasterId, PaymasterReliabilityRecord>& reliability,
    int64_t now, std::string& error, bool allow_local_endpoint)
{
    return BuildCandidates(announcements, payment, allowed_funding_models,
                           maximum_service_fee, reliability, now, error, /*recovery=*/false, allow_local_endpoint);
}

std::optional<OfferCandidate> BuildMerchantVoucherOffer(
    const Announcement& announcement, const MerchantVoucher& voucher,
    const uint256& genesis, const uint256& invoice_commitment,
    const CScript& recipient_script, DDCents amount, int64_t now,
    std::string& error, bool allow_local_endpoint, const uint256& batch_commitment)
{
    if (!announcement.SupportsMerchantVouchers() ||
        (voucher.version == MerchantVoucher::CANONICAL_BATCH_VERSION &&
         !(announcement.capability_flags & ANNOUNCEMENT_CAP_CANONICAL_BATCH))) {
        error = "PAYMASTER_MERCHANT_VOUCHER_UNAVAILABLE";
        return std::nullopt;
    }
    if (!ValidateAnnouncementEnvelope(announcement, genesis, now, error, allow_local_endpoint)) return std::nullopt;

    const auto terms = std::find_if(announcement.offers.begin(), announcement.offers.end(), [&](const OfferTerms& offer) {
        return offer.funding_model == voucher.funding_model &&
               amount.value >= offer.min_payment.value && amount.value <= offer.max_payment.value;
    });
    if (terms == announcement.offers.end()) {
        error = "PAYMASTER_MERCHANT_VOUCHER_UNAVAILABLE";
        return std::nullopt;
    }
    auto negotiated{*terms};
    DDCents service_fee{0};
    DDCents total{amount};
    if (voucher.funding_model == FundingModel::USER_PAID) {
        const auto price{PriceMerchantTariff(amount, terms->fee_rate_bps, terms->maximum_user_paid_service_fee)};
        negotiated.fee_rate_bps = DiscountedMerchantRate(terms->fee_rate_bps);
        if (!price || voucher.terms_commitment != GetMerchantTariffId(terms->policy_hash, terms->offer_id, negotiated.fee_rate_bps)) {
            error = "PAYMASTER_MERCHANT_VOUCHER_TARIFF";
            return std::nullopt;
        }
        service_fee = price->service_fee;
        total = price->total;
    }
    const bool valid = batch_commitment.IsNull()
        ? ValidateMerchantVoucher(voucher, announcement.identity_key, genesis, invoice_commitment, recipient_script,
            amount, terms->funding_model, voucher.maximum_network_fee, service_fee, now, error)
        : ValidateMerchantBatchVoucher(voucher, announcement.identity_key, genesis, invoice_commitment, batch_commitment,
            amount, voucher.maximum_network_fee, now, error, service_fee);
    if (!valid) return std::nullopt;
    return OfferCandidate{voucher.provider_id, announcement.identity_key, announcement.display_name,
        announcement.endpoint, announcement.sequence, std::min(announcement.expires_at, voucher.expires_at),
        negotiated, amount, service_fee, total, {}, 0};
}

std::vector<OfferCandidate> BuildRecoveryOfferCandidates(
    const std::vector<Announcement>& announcements, DDCents input_total,
    DDCents maximum_service_fee,
    const std::map<PaymasterId, PaymasterReliabilityRecord>& reliability,
    int64_t now, std::string& error, bool allow_local_endpoint)
{
    return BuildCandidates(announcements, input_total, FUNDING_MODEL_USER_PAID,
                           maximum_service_fee, reliability, now, error, /*recovery=*/true, allow_local_endpoint);
}

std::vector<OfferCandidate> BuildGrossOfferCandidates(
    const std::vector<Announcement>& announcements,
    DDCents gross_amount,
    uint8_t allowed_funding_models,
    DDCents maximum_service_fee,
    const std::map<PaymasterId, PaymasterReliabilityRecord>& reliability,
    int64_t now,
    std::string& error,
    bool allow_local_endpoint)
{
    std::vector<OfferCandidate> result;
    if (gross_amount.value < 100 || gross_amount.value > MAX_DD_OUTPUT_CENTS ||
        maximum_service_fee.value < 0 || allowed_funding_models == 0 || now <= 0) {
        error = "PAYMASTER_INVALID_OFFER_REQUEST";
        return result;
    }
    ForEachEligiblePublicOffer(announcements, allowed_funding_models, reliability, now, allow_local_endpoint,
        [&](const Announcement& announcement, const OfferTerms& terms, const PaymasterId& provider_id,
            const ReliabilitySummary& summary, int64_t latency_ewma_ms) {
            const auto payment = ComputePaymasterPaymentFromGross(
                gross_amount, terms.fee_rate_bps,
                terms.maximum_user_paid_service_fee);
            if (!payment || payment->value < 100 ||
                payment->value < terms.min_payment.value || payment->value > terms.max_payment.value) return;
            const auto fee = ComputePaymasterFee(
                *payment, terms.fee_rate_bps,
                terms.maximum_user_paid_service_fee);
            if (!fee || fee->value > maximum_service_fee.value ||
                payment->value + fee->value != gross_amount.value) return;
            result.push_back(OfferCandidate{
                provider_id, announcement.identity_key, announcement.display_name, announcement.endpoint,
                announcement.sequence, announcement.expires_at, terms, *payment, *fee,
                gross_amount, summary, latency_ewma_ms});
        });
    std::sort(result.begin(), result.end(), [](const OfferCandidate& lhs, const OfferCandidate& rhs) {
        return OfferCandidateLess(lhs, rhs, /*fixed_user_total=*/true);
    });
    error.clear();
    return result;
}

std::optional<OfferCandidate> SelectOfferCandidate(
    const std::vector<OfferCandidate>& sorted_candidates,
    SelectionMode mode,
    DDCents privacy_fee_tolerance,
    FastRandomContext& rng,
    std::string& error,
    bool fixed_user_total)
{
    if (privacy_fee_tolerance.value < 0 ||
        static_cast<uint8_t>(mode) > static_cast<uint8_t>(SelectionMode::PRIVACY_WEIGHTED)) {
        error = "PAYMASTER_INVALID_SELECTION_POLICY";
        return std::nullopt;
    }
    if (sorted_candidates.empty()) {
        error = "PAYMASTER_NO_ELIGIBLE_OFFER";
        return std::nullopt;
    }
    if (mode == SelectionMode::LOWEST_TOTAL_COST || privacy_fee_tolerance.value == 0) {
        error.clear();
        return sorted_candidates.front();
    }
    const int64_t lowest = fixed_user_total
                               ? sorted_candidates.front().service_fee.value
                               : sorted_candidates.front().user_total.value;
    const int64_t ceiling = privacy_fee_tolerance.value > std::numeric_limits<int64_t>::max() - lowest
                                ? std::numeric_limits<int64_t>::max()
                                : lowest + privacy_fee_tolerance.value;
    size_t eligible{0};
    while (eligible < sorted_candidates.size()) {
        if (sorted_candidates[eligible].IsRecommendationDeprioritized() !=
            sorted_candidates.front().IsRecommendationDeprioritized()) break;
        const int64_t cost = fixed_user_total
                                 ? sorted_candidates[eligible].service_fee.value
                                 : sorted_candidates[eligible].user_total.value;
        if (cost > ceiling) break;
        ++eligible;
    }
    error.clear();
    return sorted_candidates[static_cast<size_t>(rng.randrange(eligible))];
}

} // namespace DigiDollar::Paymaster
