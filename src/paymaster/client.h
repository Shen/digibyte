// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Client-side offer selection and payment-session state transitions. */

#ifndef DIGIBYTE_PAYMASTER_CLIENT_H
#define DIGIBYTE_PAYMASTER_CLIENT_H

#include <paymaster/directory.h>
#include <paymaster/reputation.h>
#include <paymaster/wire.h>
#include <random.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace DigiDollar::Paymaster {

struct ClientPaymentOrder;
struct PaymentSession;

/** Stable v1 request identity, including historical Restricted bindings. */
uint256 CanonicalClientRequestHash(
    const std::string& request_id, const CScript& recipient_script,
    DDCents order_amount, DDCents fee_cap, const std::vector<COutPoint>& inputs,
    FeeMode mode, PrivacyProfile privacy, SelectionMode selection,
    int maximum_attempts, bool subtract_fee, bool send_all,
    const std::optional<XOnlyPubKey>& restricted_key,
    const std::optional<RestrictedServiceDescriptor>& descriptor,
    const std::optional<SponsorshipCapability>& capability);

/** Bind the public order to provider-first signing without changing legacy
 * request identities. */
uint256 ProviderFirstClientRequestHash(const uint256& public_request_hash);
uint256 ProviderFirstClientRequestHash(const uint256& public_request_hash, const uint256& previous_session_id);
uint256 ReplacementCapClientRequestHash(const uint256& request_hash, DGBSatoshis maximum_replacement_fee);
uint256 MerchantVoucherClientRequestHash(const uint256& public_request_hash, const uint256& voucher_commitment);
uint256 BatchClientRequestHash(const uint256& public_request_hash,
                              const std::vector<PaymentBatchRecipient>& recipients,
                              CollaborativeSigningOrder order, const uint256& previous_session_id);
uint256 SponsoredBatchClientRequestHash(const uint256& public_request_hash,
                                        const std::vector<PaymentBatchRecipient>& recipients);

/** Replay metadata describes existing authority; it grants no acceptance,
 * signature, refreshed deadline or provider selection. */
bool ValidateClientPaymentOrder(const ClientPaymentOrder& order,
    const PaymentSession& session, const PaymentIntent* intent,
    const uint256& expected_genesis, std::string& error);

/** Limits on selecting a successor after a provider attempt. This does not
 * authorize closing a live attempt, releasing inputs or signing. */
bool CanSelectAnotherProvider(const ClientPaymentOrder& order, const PaymentSession& session, int64_t now);

struct OfferCandidate {
    PaymasterId provider_id;
    XOnlyPubKey identity_key;
    std::string display_name;
    CService endpoint;
    uint64_t announcement_sequence{0};
    int64_t announcement_expires_at{0};
    OfferTerms terms;
    DDCents payment;
    DDCents service_fee;
    DDCents user_total;
    ReliabilitySummary reliability;
    int64_t latency_ewma_ms{0};
    /** New preparation needs a full ordinary intent lifetime. Retained
     * attempts keep their original deadlines and never use this to renew. */
    bool HasPreparationWindow(int64_t now) const
    {
        return TimeDeltaExceeds(announcement_expires_at, now,
                               DEFAULT_QUOTE_TTL_SECONDS - 1);
    }
    // Advisory preference only; a first unsuccessful provider attempt must not
    // win automatic selection over a provider without that local history.
    bool IsRecommendationDeprioritized() const
    {
        return reliability.successful_attempts == 0 &&
            (reliability.provider_failures > 0 || reliability.availability_timeouts > 0);
    }
};

/** Strict weak ordering for advisory recommendations. Missing reliability and
 * latency follow measured values at the same cost. fixed_user_total ranks
 * fees/recipient amount for exact-gross candidates. */
bool OfferCandidateLess(const OfferCandidate& lhs, const OfferCandidate& rhs,
                        bool fixed_user_total = false);

/** Public, non-secret fields needed to construct the intent before wallet
 * keys are accessed. The random session and nonce are supplied by the caller
 * so retries can reproduce the same request exactly. */
struct PaymentIntentParameters {
    uint256 genesis_hash;
    std::string request_id;
    uint256 session_id;
    uint256 client_nonce;
    uint256 canonical_request_hash;
    FeeMode requested_fee_mode{FeeMode::PAYMASTER};
    PrivacyProfile privacy_profile{PrivacyProfile::STANDARD};
    SelectionMode selection_mode{SelectionMode::LOWEST_TOTAL_COST};
    std::vector<COutPoint> user_dd_inputs;
    CScript recipient_script;
    CScript user_dd_change_script;
    int64_t expires_at{0};
    uint256 sponsorship_authorization_hash;
    bool merchant_voucher{false};
    bool canonical_batch{false};
    std::vector<PaymentBatchRecipient> batch_recipients;
    DGBSatoshis maximum_replacement_fee;
};

/** Return whether an endpoint is usable for the selected privacy profile.
 * Unknown profiles and invalid endpoints fail closed. */
bool IsEndpointAllowedForPrivacyProfile(
    const CService& endpoint,
    PrivacyProfile privacy_profile,
    bool allow_local_endpoint = false);

/** Gate new payments and signatures separately from decoding saved orders.
 * Existing sessions must remain observable and eligible for safe closure. */
bool CheckPaymentRelayProfile(PrivacyProfile privacy, CollaborativeSigningOrder order, std::string& error);

std::optional<PaymentIntent> BuildUnsignedPaymentIntent(
    const OfferCandidate& offer,
    const PaymentIntentParameters& parameters,
    int64_t now,
    std::string& error);
std::optional<PaymentIntent> BuildUnsignedPaymentIntent(
    const OfferCandidate& offer,
    const PaymentIntentParameters& parameters,
    int64_t now,
    CollaborativeSigningOrder order,
    std::string& error);

/** Attach externally produced input-control signatures and validate the exact
 * request envelope. Private keys never cross this API boundary. */
std::optional<PaymasterQuoteRequest> FinalizeQuoteRequest(
    PaymentIntent intent,
    const std::vector<XOnlyPubKey>& user_output_keys,
    const std::vector<std::vector<unsigned char>>& input_signatures,
    std::optional<RestrictedServiceDescriptor> restricted_descriptor,
    std::optional<SponsorshipCapability> restricted_capability,
    int64_t now,
    std::string& error);
std::optional<PaymasterQuoteRequest> FinalizeQuoteRequest(
    PaymentIntent intent,
    const std::vector<XOnlyPubKey>& user_output_keys,
    const std::vector<std::vector<unsigned char>>& input_signatures,
    std::optional<RestrictedServiceDescriptor> restricted_descriptor,
    std::optional<SponsorshipCapability> restricted_capability,
    int64_t now,
    CollaborativeSigningOrder order,
    std::string& error);
std::optional<PaymasterQuoteRequest> FinalizeQuoteRequest(
    PaymasterQuoteRequest request, const std::vector<XOnlyPubKey>& user_output_keys,
    const std::vector<std::vector<unsigned char>>& input_signatures, int64_t now,
    CollaborativeSigningOrder order, std::string& error);

/** Validate all response bindings before any quote is persisted or shown to
 * the user. */
bool ValidateQuoteResponseForRequest(
    const PaymasterQuoteResponse& response,
    const PaymasterQuoteRequest& request,
    const OfferTerms& offer,
    const XOnlyPubKey& provider_identity_key,
    DDCents maximum_service_fee,
    int64_t now,
    std::string& error);

std::vector<OfferCandidate> BuildOfferCandidates(
    const std::vector<Announcement>& announcements,
    DDCents payment,
    uint8_t allowed_funding_models,
    DDCents maximum_service_fee,
    const std::map<PaymasterId, PaymasterReliabilityRecord>& reliability,
    int64_t now,
    std::string& error,
    bool allow_local_endpoint = false);

/** Use a signed directory entry and a voucher for the specific invoice the
 * wallet is preparing. Ordinary offer selection excludes this scope. */
std::optional<OfferCandidate> BuildMerchantVoucherOffer(
    const Announcement& announcement, const MerchantVoucher& voucher,
    const uint256& genesis, const uint256& invoice_commitment,
    const CScript& recipient_script, DDCents amount, int64_t now,
    std::string& error, bool allow_local_endpoint = false, const uint256& batch_commitment = {});

/** Rank public user-paid recovery tariffs against aggregate reserved inputs.
 * The fee is deducted; payment is the total wallet return across one or more
 * outputs and user_total remains input_total. Ordinary recipient min/max
 * limits do not constrain this separate recovery operation. */
std::vector<OfferCandidate> BuildRecoveryOfferCandidates(
    const std::vector<Announcement>& announcements,
    DDCents input_total,
    DDCents maximum_service_fee,
    const std::map<PaymasterId, PaymasterReliabilityRecord>& reliability,
    int64_t now,
    std::string& error,
    bool allow_local_endpoint = false);

/** Build candidates when amount is the maximum total DD wallet outflow.
 * Only offers with an exact cent-granular payment + rounded-fee solution are
 * returned. */
std::vector<OfferCandidate> BuildGrossOfferCandidates(
    const std::vector<Announcement>& announcements,
    DDCents gross_amount,
    uint8_t allowed_funding_models,
    DDCents maximum_service_fee,
    const std::map<PaymasterId, PaymasterReliabilityRecord>& reliability,
    int64_t now,
    std::string& error,
    bool allow_local_endpoint = false);

std::optional<OfferCandidate> SelectOfferCandidate(
    const std::vector<OfferCandidate>& sorted_candidates,
    SelectionMode mode,
    DDCents privacy_fee_tolerance,
    FastRandomContext& rng,
    std::string& error,
    bool fixed_user_total = false);

} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_CLIENT_H
