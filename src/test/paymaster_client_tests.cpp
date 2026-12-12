// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Client selection, fee caps, and session-transition invariants. */

#include <boost/test/unit_test.hpp>

#include <key.h>
#include <netbase.h>
#include <paymaster/client.h>
#include <paymaster/provider.h>
#include <paymaster/reservation.h>
#include <script/standard.h>
#include <streams.h>
#include <test/util/setup_common.h>

#include <algorithm>
#include <array>
#include <set>

using namespace DigiDollar::Paymaster;

namespace {
Announcement MakeAnnouncement(CKey& key, uint256 offer_id, FundingModel model,
                                uint32_t rate, int64_t now)
{
    key.MakeNewKey(true);
    Announcement announcement;
    announcement.identity_key = XOnlyPubKey{key.GetPubKey()};
    announcement.display_name = "Provider";
    announcement.sequence = 1;
    announcement.created_at = now;
    announcement.expires_at = now + 60;
    announcement.endpoint = LookupNumeric("8.8.8.8", 12025);
    announcement.offers.push_back(OfferTerms{offer_id, uint256::ONE, model,
                                              SponsorshipScope::PUBLIC, rate,
                                              DDCents{100}, DDCents{100000}});
    return announcement;
}

CScript TaprootScript(const CKey& key)
{
    return GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
}
} // namespace

BOOST_FIXTURE_TEST_SUITE(paymaster_client_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(sponsored_batch_replay_requires_the_original_recipient_order)
{
    CKey first, second;
    first.MakeNewKey(true);
    second.MakeNewKey(true);
    ClientPaymentOrder order;
    order.version = ClientPaymentOrder::SPONSORED_BATCH_VERSION;
    order.genesis_hash = uint256S("01");
    order.request_id = "550e8400-e29b-41d4-a716-446655440095";
    order.session_id = uint256S("02");
    order.user_inputs = {COutPoint{uint256S("03"), 0}};
    order.batch_recipients = {{TaprootScript(first), DDCents{500}}, {TaprootScript(second), DDCents{300}}};
    order.requested_amount = DDCents{800};
    order.maximum_attempts = 1;
    const auto base = CanonicalClientRequestHash(order.request_id, order.recipient_script,
        order.requested_amount, order.maximum_service_fee, order.user_inputs, order.fee_mode,
        order.privacy, order.selection, order.maximum_attempts, false, false, std::nullopt, std::nullopt, std::nullopt);
    order.canonical_request_hash = SponsoredBatchClientRequestHash(base, order.batch_recipients);
    PaymentSession session;
    session.request_id = order.request_id;
    session.session_id = order.session_id;
    session.canonical_request_hash = order.canonical_request_hash;
    session.requested_amount = order.requested_amount;
    session.fee_mode_requested = order.fee_mode;
    session.user_inputs = order.user_inputs;

    DataStream stream;
    stream << order;
    ClientPaymentOrder restored;
    stream >> restored;
    BOOST_CHECK(stream.empty());
    std::string error;
    BOOST_REQUIRE_MESSAGE(ValidateClientPaymentOrder(restored, session, nullptr, order.genesis_hash, error), error);
    std::swap(restored.batch_recipients[0], restored.batch_recipients[1]);
    BOOST_CHECK(!ValidateClientPaymentOrder(restored, session, nullptr, order.genesis_hash, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_ORDER_BINDING_MISMATCH");
}

BOOST_AUTO_TEST_CASE(merchant_voucher_offer_requires_a_signed_matching_announcement)
{
    constexpr int64_t now{210000};
    const uint256 genesis{uint256S("01")};
    CKey issuer, merchant;
    auto announcement = MakeAnnouncement(issuer, uint256S("93"), FundingModel::SPONSORED, 0, now);
    merchant.MakeNewKey(true);
    announcement.genesis_hash = genesis;
    announcement.offers.front().scope = SponsorshipScope::RESTRICTED;
    announcement.capability_flags = ANNOUNCEMENT_CAP_PROVIDER_FIRST | ANNOUNCEMENT_CAP_MERCHANT_VOUCHER;
    for (size_t i{0}; i < REQUIRED_ADMISSION_SLOTS; ++i) {
        auto& slot{announcement.admission_slots.emplace_back()};
        slot.dgb_outpoint = COutPoint{uint256::ONE, uint32_t(i)};
        slot.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        slot.reference_block = genesis;
        slot.expires_at = announcement.expires_at;
        slot.dgb_control_signature.resize(64);
    }
    announcement.identity_signature.resize(64);
    BOOST_REQUIRE(issuer.SignSchnorr(GetAnnouncementSignatureHash(announcement), announcement.identity_signature,
        nullptr, uint256{}));

    MerchantVoucher voucher;
    voucher.genesis_hash = genesis;
    voucher.provider_id = GetPaymasterId(announcement.identity_key);
    voucher.nonce = uint256S("02");
    voucher.invoice_commitment = uint256S("03");
    voucher.recipient_script = TaprootScript(merchant);
    voucher.amount = DDCents{500};
    voucher.maximum_network_fee = DGBSatoshis{10000000};
    voucher.issued_at = now - 1;
    voucher.expires_at = now + 30;
    voucher.issuer_signature.resize(64);
    BOOST_REQUIRE(issuer.SignSchnorr(GetMerchantVoucherSignatureHash(voucher), voucher.issuer_signature,
        nullptr, uint256{}));

    std::string error;
    const auto select = [&](const Announcement& candidate, const uint256& invoice) {
        return BuildMerchantVoucherOffer(candidate, voucher, genesis, invoice, voucher.recipient_script,
                                         voucher.amount, now, error);
    };
    const auto offer{select(announcement, voucher.invoice_commitment)};
    BOOST_REQUIRE_MESSAGE(offer, error);
    BOOST_CHECK(offer->provider_id == voucher.provider_id);
    BOOST_CHECK_EQUAL(offer->announcement_expires_at, voucher.expires_at);
    BOOST_CHECK_EQUAL(offer->payment.value, 500);
    BOOST_CHECK_EQUAL(offer->service_fee.value, 0);
    BOOST_CHECK_EQUAL(offer->user_total.value, 500);
    BOOST_CHECK(BuildOfferCandidates({announcement}, voucher.amount, FUNDING_MODEL_SPONSORED,
                                     DDCents{0}, {}, now, error).empty());
    BOOST_CHECK(!select(announcement, uint256S("04")));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MERCHANT_VOUCHER_INVOICE");

    auto unnegotiated{announcement};
    unnegotiated.capability_flags = ANNOUNCEMENT_CAP_PROVIDER_FIRST;
    BOOST_CHECK(!select(unnegotiated, voucher.invoice_commitment));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MERCHANT_VOUCHER_UNAVAILABLE");
    auto forged{announcement};
    forged.endpoint = LookupNumeric("8.8.4.4", 12025);
    BOOST_CHECK(!select(forged, voucher.invoice_commitment));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_ANNOUNCEMENT_SIGNATURE");

    auto& terms{announcement.offers.front()};
    terms.scope = SponsorshipScope::PUBLIC;
    terms.funding_model = FundingModel::USER_PAID;
    terms.fee_rate_bps = 200;
    for (auto& slot : announcement.admission_slots) {
        slot.carrier_outpoint = COutPoint{uint256::ONE, slot.dgb_outpoint.n + 8};
        slot.carrier_value = DDCents{100};
        slot.carrier_control_signature.resize(64);
    }
    BOOST_REQUIRE(issuer.SignSchnorr(GetAnnouncementSignatureHash(announcement), announcement.identity_signature,
        nullptr, uint256{}));
    voucher.version = MerchantVoucher::DISCOUNTED_TARIFF_VERSION;
    voucher.funding_model = FundingModel::USER_PAID;
    voucher.terms_commitment = GetMerchantTariffId(terms.policy_hash, terms.offer_id, DiscountedMerchantRate(terms.fee_rate_bps));
    voucher.maximum_service_fee = DDCents{5};
    BOOST_REQUIRE(issuer.SignSchnorr(GetMerchantVoucherSignatureHash(voucher), voucher.issuer_signature, nullptr, uint256{}));
    const auto discounted{select(announcement, voucher.invoice_commitment)};
    BOOST_REQUIRE_MESSAGE(discounted, error);
    BOOST_CHECK_EQUAL(discounted->terms.fee_rate_bps, 100U);
    BOOST_CHECK_EQUAL(discounted->service_fee.value, 5);
    BOOST_CHECK_EQUAL(discounted->user_total.value, 505);
    BOOST_CHECK(BuildOfferCandidates({announcement}, voucher.amount, FUNDING_MODEL_USER_PAID,
                                     DDCents{10}, {}, now, error).empty());
    const auto price{PriceMerchantTariff(voucher.amount, terms.fee_rate_bps, DDCents{0})};
    BOOST_REQUIRE(price);
    BOOST_CHECK_EQUAL(price->discount.value, 5);
    BOOST_CHECK(!PriceMerchantTariff(DDCents{100}, 20, DDCents{0}));
    BOOST_CHECK(!PriceMerchantTariff(voucher.amount, terms.fee_rate_bps, DDCents{3}));
    terms.policy_hash = uint256S("1407");
    BOOST_REQUIRE(issuer.SignSchnorr(GetAnnouncementSignatureHash(announcement), announcement.identity_signature,
        nullptr, uint256{}));
    BOOST_CHECK(!select(announcement, voucher.invoice_commitment));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MERCHANT_VOUCHER_TARIFF");
}

BOOST_AUTO_TEST_CASE(recovery_offers_price_aggregate_inputs_and_preserve_transfer_limits)
{
    constexpr int64_t now{210000};
    CKey cheap_key, expensive_key, sponsored_key;
    auto cheap = MakeAnnouncement(cheap_key, uint256S("91"), FundingModel::USER_PAID, 10, now);
    const auto expensive = MakeAnnouncement(expensive_key, uint256S("92"), FundingModel::USER_PAID, 20, now);
    const auto sponsored = MakeAnnouncement(sponsored_key, uint256S("93"), FundingModel::SPONSORED, 0, now);
    // Recipient limits apply to transfers, not aggregate recovery principal.
    BOOST_CHECK_EQUAL(cheap.offers.front().max_payment.value, 100000);
    std::string error;
    auto recovery = BuildRecoveryOfferCandidates({expensive, cheap, sponsored},
        DDCents{12000000}, DDCents{30000}, {}, now, error);
    BOOST_REQUIRE_MESSAGE(error.empty(), error);
    BOOST_REQUIRE_EQUAL(recovery.size(), 2U);
    BOOST_CHECK_EQUAL(recovery.front().service_fee.value, 12000);
    BOOST_CHECK_EQUAL(recovery.front().payment.value, 11988000);
    BOOST_CHECK_EQUAL(recovery.front().user_total.value, 12000000);
    BOOST_CHECK(recovery.front().provider_id == GetPaymasterId(cheap.identity_key));
    recovery = BuildRecoveryOfferCandidates({expensive, cheap}, DDCents{12000000},
        DDCents{12000}, {}, now, error);
    BOOST_REQUIRE_EQUAL(recovery.size(), 1U);
    cheap.offers.front().max_payment = DDCents{MAX_DD_OUTPUT_CENTS};
    const auto ordinary = BuildOfferCandidates({cheap}, DDCents{MAX_DD_OUTPUT_CENTS},
        FUNDING_MODEL_USER_PAID, DDCents{30000}, {}, now, error);
    BOOST_CHECK(ordinary.empty());
    recovery = BuildRecoveryOfferCandidates({cheap}, DDCents{MAX_DD_OUTPUT_CENTS},
        DDCents{30000}, {}, now, error);
    BOOST_REQUIRE_EQUAL(recovery.size(), 1U);
    BOOST_CHECK_EQUAL(recovery.front().service_fee.value, 10000);
    BOOST_CHECK_EQUAL(recovery.front().payment.value, 9990000);
}

BOOST_AUTO_TEST_CASE(candidate_builders_share_public_eligibility_and_reputation_filters)
{
    constexpr int64_t now{300000};
    CKey first_key, second_key, sponsored_key, cooldown_key, corrupt_key;
    auto first = MakeAnnouncement(first_key, uint256S("a1"), FundingModel::USER_PAID, 0, now);
    auto second = MakeAnnouncement(second_key, uint256S("a2"), FundingModel::USER_PAID, 0, now);
    auto sponsored = MakeAnnouncement(sponsored_key, uint256S("a3"), FundingModel::SPONSORED, 0, now);
    auto cooldown = MakeAnnouncement(cooldown_key, uint256S("a4"), FundingModel::USER_PAID, 0, now);
    auto corrupt = MakeAnnouncement(corrupt_key, uint256S("a5"), FundingModel::USER_PAID, 0, now);
    auto expired = first;
    expired.expires_at = now;
    auto invalid_key = first;
    invalid_key.identity_key = XOnlyPubKey{};
    auto endpoint = first;
    endpoint.endpoint = LookupNumeric("8.8.8.8", 0);
    auto restricted = first;
    restricted.offers.front().scope = SponsorshipScope::RESTRICTED;
    auto charged_sponsorship = sponsored;
    charged_sponsorship.offers.front().fee_rate_bps = 100;
    std::vector<Announcement> announcements{
        expired, invalid_key, endpoint, restricted, charged_sponsorship, cooldown, corrupt, sponsored, second, first};
    std::string error;
    PaymasterReliabilityRecord cooling;
    cooling.provider_id = GetPaymasterId(cooldown.identity_key);
    BOOST_REQUIRE(ApplyReliabilityOutcome(cooling, ReliabilityOutcome::PROVIDER_FAILURE, now - 1, std::nullopt, error));
    PaymasterReliabilityRecord unreadable;
    unreadable.provider_id = GetPaymasterId(corrupt.identity_key);
    ++unreadable.version;
    const std::map<PaymasterId, PaymasterReliabilityRecord> reputation{
        {cooling.provider_id, cooling}, {unreadable.provider_id, unreadable}};
    for (const uint8_t models : {FUNDING_MODEL_USER_PAID, FUNDING_MODEL_SPONSORED, FUNDING_MODEL_ALL}) {
        const auto normal = BuildOfferCandidates(announcements, DDCents{500}, models, DDCents{100}, reputation, now, error);
        BOOST_REQUIRE(error.empty());
        const auto gross = BuildGrossOfferCandidates(announcements, DDCents{500}, models, DDCents{100}, reputation, now, error);
        BOOST_REQUIRE(error.empty());
        const size_t expected = models == FUNDING_MODEL_ALL ? 3 : models == FUNDING_MODEL_USER_PAID ? 2 : 1;
        BOOST_REQUIRE_EQUAL(normal.size(), expected);
        BOOST_REQUIRE_EQUAL(gross.size(), expected);
        std::set<PaymasterId> providers;
        for (size_t index{0}; index < normal.size(); ++index) {
            providers.insert(normal[index].provider_id);
            BOOST_CHECK(normal[index].provider_id == gross[index].provider_id);
            BOOST_CHECK(normal[index].terms.offer_id == gross[index].terms.offer_id);
            BOOST_CHECK_EQUAL(normal[index].service_fee.value, 0);
            BOOST_CHECK_EQUAL(gross[index].payment.value, 500);
        }
        BOOST_CHECK_EQUAL(providers.count(cooling.provider_id), 0U);
        BOOST_CHECK_EQUAL(providers.count(unreadable.provider_id), 0U);
        if (models & FUNDING_MODEL_USER_PAID) {
            BOOST_CHECK_EQUAL(providers.count(GetPaymasterId(first.identity_key)), 1U);
            BOOST_CHECK_EQUAL(providers.count(GetPaymasterId(second.identity_key)), 1U);
        }
        if (models & FUNDING_MODEL_SPONSORED) BOOST_CHECK_EQUAL(providers.count(GetPaymasterId(sponsored.identity_key)), 1U);
    }
    const auto normal = BuildOfferCandidates(announcements, DDCents{500}, FUNDING_MODEL_USER_PAID,
        DDCents{100}, reputation, now, error);
    std::reverse(announcements.begin(), announcements.end());
    const auto recovery = BuildRecoveryOfferCandidates(announcements, DDCents{500}, DDCents{100}, reputation, now, error);
    BOOST_REQUIRE_EQUAL(recovery.size(), normal.size());
    for (size_t index{0}; index < normal.size(); ++index) {
        BOOST_CHECK(normal[index].provider_id == recovery[index].provider_id);
        BOOST_CHECK(normal[index].terms.offer_id == recovery[index].terms.offer_id);
    }
}

BOOST_AUTO_TEST_CASE(recommendation_order_is_strict_with_missing_measurements)
{
    std::vector<OfferCandidate> candidates;
    for (bool sufficient : {false, true}) {
        for (int64_t latency : {int64_t{0}, int64_t{100}, int64_t{300}}) {
            OfferCandidate candidate;
            candidate.provider_id = uint256S("01");
            candidate.terms.offer_id = uint256S("01");
            candidate.payment = DDCents{1000};
            candidate.service_fee = DDCents{10};
            candidate.user_total = DDCents{1010};
            candidate.reliability.sufficient_data = sufficient;
            candidate.reliability.success_rate_basis_points = sufficient ? 8000 : 9000;
            candidate.latency_ewma_ms = latency;
            candidates.push_back(candidate);
            candidate.provider_id = uint256S("02");
            candidate.reliability.success_rate_basis_points = 6000;
            candidates.push_back(candidate);
        }
    }
    candidates.push_back(candidates.front()); // equivalence must also be transitive
    auto deprioritized = candidates.back();
    deprioritized.reliability.provider_failures = 1;
    deprioritized.user_total = DDCents{1000};
    candidates.push_back(deprioritized);
    for (bool gross : {false, true}) {
        const auto less = [gross](const auto& a, const auto& b) { return OfferCandidateLess(a, b, gross); };
        const auto equivalent = [&](const auto& a, const auto& b) { return !less(a, b) && !less(b, a); };
        for (const auto& a : candidates) {
            BOOST_CHECK(!less(a, a));
            for (const auto& b : candidates) {
                BOOST_CHECK(!(less(a, b) && less(b, a)));
                for (const auto& c : candidates) {
                    BOOST_CHECK(!(less(a, b) && less(b, c)) || less(a, c));
                    BOOST_CHECK(!(equivalent(a, b) && equivalent(b, c)) || equivalent(a, c));
                }
            }
        }
        // Former cycle: B < A by latency, A < C and C < B by identity.
        auto a = candidates.front();
        auto b = a;
        auto c = a;
        a.provider_id = uint256S("01"); a.latency_ewma_ms = 300;
        b.provider_id = uint256S("03"); b.latency_ewma_ms = 100;
        c.provider_id = uint256S("02"); c.latency_ewma_ms = 0;
        const std::array<OfferCandidate, 3> cycle{a, b, c};
        std::array<size_t, 3> order{0, 1, 2};
        do {
            std::vector<OfferCandidate> sorted{cycle[order[0]], cycle[order[1]], cycle[order[2]]};
            std::sort(sorted.begin(), sorted.end(), less);
            BOOST_CHECK(sorted[0].provider_id == b.provider_id);
            BOOST_CHECK(sorted[1].provider_id == a.provider_id);
            BOOST_CHECK(sorted[2].provider_id == c.provider_id);
        } while (std::next_permutation(order.begin(), order.end()));
    }
}

BOOST_AUTO_TEST_CASE(privacy_profile_routes_fail_closed)
{
    const CService clearnet{LookupNumeric("8.8.8.8", 12024)};
    CNetAddr onion_address;
    BOOST_REQUIRE(onion_address.SetSpecial(
        "pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion"));
    const CService onion{onion_address, 12024};
    const CService invalid;
    const CService local{LookupNumeric("127.0.0.1", 12024)};
    const CService private_network{LookupNumeric("192.168.1.1", 12024)};
    CNetAddr i2p_address;
    BOOST_REQUIRE(i2p_address.SetSpecial("udhDrtrcetjm5sxzskjyr5ztpeszydbh4dpl3pl4utgqqw2v4jna.b32.i2p"));
    const CService i2p{i2p_address, 12024};

    BOOST_CHECK(IsEndpointAllowedForPrivacyProfile(
        clearnet, PrivacyProfile::STANDARD));
    BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(
        clearnet, PrivacyProfile::HIGH));
    BOOST_CHECK(IsEndpointAllowedForPrivacyProfile(
        onion, PrivacyProfile::STANDARD));
    BOOST_CHECK(IsEndpointAllowedForPrivacyProfile(
        onion, PrivacyProfile::HIGH));
    BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(
        invalid, PrivacyProfile::STANDARD));
    BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(
        invalid, PrivacyProfile::HIGH));
    BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(
        clearnet, static_cast<PrivacyProfile>(255)));
    BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(
        local, PrivacyProfile::STANDARD));
    BOOST_CHECK(IsEndpointAllowedForPrivacyProfile(
        local, PrivacyProfile::STANDARD, /*allow_local_endpoint=*/true));
    BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(
        local, PrivacyProfile::HIGH, /*allow_local_endpoint=*/true));
    BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(
        private_network, PrivacyProfile::STANDARD,
        /*allow_local_endpoint=*/true));
    for (const auto& endpoint : {i2p, CService{onion_address, 0}, LookupNumeric("8.8.8.8", 0)}) {
        for (const auto privacy : {PrivacyProfile::STANDARD, PrivacyProfile::HIGH}) {
            BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(endpoint, privacy));
            BOOST_CHECK(!IsEndpointAllowedForPrivacyProfile(endpoint, privacy, true));
        }
    }
}

BOOST_AUTO_TEST_CASE(candidate_builders_exclude_unsupported_endpoints)
{
    constexpr int64_t now{200000};
    CKey key;
    auto announcement = MakeAnnouncement(key, uint256::ONE, FundingModel::USER_PAID, 10, now);
    CNetAddr i2p;
    BOOST_REQUIRE(i2p.SetSpecial("udhDrtrcetjm5sxzskjyr5ztpeszydbh4dpl3pl4utgqqw2v4jna.b32.i2p"));
    const auto candidates = [&](const Announcement& advertised, bool allow_local) {
        std::string error;
        const auto ordinary = BuildOfferCandidates({advertised}, DDCents{1000}, FUNDING_MODEL_USER_PAID,
            DDCents{10}, {}, now, error, allow_local);
        BOOST_CHECK_MESSAGE(error.empty(), error);
        const auto gross = BuildGrossOfferCandidates({advertised}, DDCents{1001}, FUNDING_MODEL_USER_PAID,
            DDCents{10}, {}, now, error, allow_local);
        BOOST_CHECK_MESSAGE(error.empty(), error);
        const auto recovery = BuildRecoveryOfferCandidates({advertised}, DDCents{1000}, DDCents{10}, {}, now, error, allow_local);
        BOOST_CHECK_MESSAGE(error.empty(), error);
        BOOST_CHECK_EQUAL(ordinary.size(), gross.size());
        BOOST_CHECK_EQUAL(ordinary.size(), recovery.size());
        return ordinary.size();
    };
    BOOST_CHECK_EQUAL(candidates(announcement, false), 1U);
    for (const auto& endpoint : {CService{i2p, 12025}, LookupNumeric("8.8.8.8", 0), CService{}}) {
        announcement.endpoint = endpoint;
        BOOST_CHECK_EQUAL(candidates(announcement, false), 0U);
        BOOST_CHECK_EQUAL(candidates(announcement, true), 0U);
    }
    announcement.endpoint = LookupNumeric("127.0.0.1", 12025);
    BOOST_CHECK_EQUAL(candidates(announcement, false), 0U);
    BOOST_CHECK_EQUAL(candidates(announcement, true), 1U);
}

BOOST_AUTO_TEST_CASE(offers_are_sorted_by_exact_rounded_total_cost)
{
    constexpr int64_t now = 200000;
    CKey paid_high_key, sponsored_key, paid_low_key;
    std::vector<Announcement> announcements{
        MakeAnnouncement(paid_high_key, uint256S("11"), FundingModel::USER_PAID, 50, now),
        MakeAnnouncement(sponsored_key, uint256S("12"), FundingModel::SPONSORED, 0, now),
        MakeAnnouncement(paid_low_key, uint256S("13"), FundingModel::USER_PAID, 40, now),
    };
    std::string error;
    const auto candidates = BuildOfferCandidates(announcements, DDCents{1001},
                                                  FUNDING_MODEL_ALL, DDCents{100},
                                                  {}, now, error);
    BOOST_REQUIRE_MESSAGE(error.empty(), error);
    BOOST_REQUIRE_EQUAL(candidates.size(), 3U);
    BOOST_CHECK(candidates[0].terms.funding_model == FundingModel::SPONSORED);
    BOOST_CHECK(candidates[0].identity_key == announcements[1].identity_key);
    BOOST_CHECK_EQUAL(candidates[0].service_fee.value, 0);
    BOOST_CHECK_EQUAL(candidates[1].service_fee.value, 5);
    BOOST_CHECK_EQUAL(candidates[2].service_fee.value, 6);
}

BOOST_AUTO_TEST_CASE(user_paid_offer_cap_controls_displayed_fee_and_gross_split)
{
    constexpr int64_t now = 225000;
    CKey key;
    Announcement announcement = MakeAnnouncement(
        key, uint256S("1a"), FundingModel::USER_PAID, 50, now);
    announcement.offers.front().maximum_user_paid_service_fee = DDCents{100};
    std::string error;

    const auto additive = BuildOfferCandidates(
        {announcement}, DDCents{50000}, FUNDING_MODEL_USER_PAID,
        DDCents{1000}, {}, now, error);
    BOOST_REQUIRE_MESSAGE(error.empty(), error);
    BOOST_REQUIRE_EQUAL(additive.size(), 1U);
    BOOST_CHECK_EQUAL(additive.front().service_fee.value, 100);
    BOOST_CHECK_EQUAL(additive.front().user_total.value, 50100);

    const auto gross = BuildGrossOfferCandidates(
        {announcement}, DDCents{50100}, FUNDING_MODEL_USER_PAID,
        DDCents{1000}, {}, now, error);
    BOOST_REQUIRE_MESSAGE(error.empty(), error);
    BOOST_REQUIRE_EQUAL(gross.size(), 1U);
    BOOST_CHECK_EQUAL(gross.front().payment.value, 50000);
    BOOST_CHECK_EQUAL(gross.front().service_fee.value, 100);
    BOOST_CHECK_EQUAL(gross.front().user_total.value, 50100);
}

BOOST_AUTO_TEST_CASE(gross_offers_maximize_recipient_and_require_exact_split)
{
    constexpr int64_t now = 250000;
    CKey paid_high_key, sponsored_key, paid_low_key;
    std::vector<Announcement> announcements{
        MakeAnnouncement(paid_high_key, uint256S("14"),
                         FundingModel::USER_PAID, 100, now),
        MakeAnnouncement(sponsored_key, uint256S("15"),
                         FundingModel::SPONSORED, 0, now),
        MakeAnnouncement(paid_low_key, uint256S("16"),
                         FundingModel::USER_PAID, 50, now),
    };
    std::string error;
    const auto candidates = BuildGrossOfferCandidates(
        announcements, DDCents{5000}, FUNDING_MODEL_ALL, DDCents{100},
        {}, now, error);
    BOOST_REQUIRE_MESSAGE(error.empty(), error);
    BOOST_REQUIRE_EQUAL(candidates.size(), 3U);
    BOOST_CHECK(candidates.front().terms.funding_model ==
                FundingModel::SPONSORED);
    BOOST_CHECK_EQUAL(candidates.front().payment.value, 5000);
    BOOST_CHECK_EQUAL(candidates[1].payment.value, 4975);
    BOOST_CHECK_EQUAL(candidates[1].service_fee.value, 25);
    BOOST_CHECK_EQUAL(candidates[1].user_total.value, 5000);
    BOOST_CHECK_EQUAL(candidates[2].payment.value, 4950);
    BOOST_CHECK_EQUAL(candidates[2].service_fee.value, 50);

    FastRandomContext rng{true};
    const auto lowest = SelectOfferCandidate(
        candidates, SelectionMode::LOWEST_TOTAL_COST, DDCents{100}, rng,
        error, /*fixed_user_total=*/true);
    BOOST_REQUIRE(lowest);
    BOOST_CHECK_EQUAL(lowest->service_fee.value, 0);

    const auto gap = BuildGrossOfferCandidates(
        {announcements[2]}, DDCents{202}, FUNDING_MODEL_USER_PAID,
        DDCents{100}, {}, now, error);
    BOOST_CHECK(error.empty());
    BOOST_CHECK(gap.empty());
}

BOOST_AUTO_TEST_CASE(one_dd_without_dgb_requires_sponsorship)
{
    constexpr int64_t now = 275000;
    CKey paid_key, sponsored_key;
    const Announcement paid = MakeAnnouncement(
        paid_key, uint256S("17"), FundingModel::USER_PAID, 50, now);
    const Announcement sponsored = MakeAnnouncement(
        sponsored_key, uint256S("18"), FundingModel::SPONSORED, 0, now);
    std::string error;

    // An additive user-paid transfer preserves the 1.00 DD recipient amount,
    // but cent rounding makes even this 50-bps offer cost one additional cent.
    const auto additive = BuildOfferCandidates(
        {paid}, DDCents{100}, FUNDING_MODEL_USER_PAID, DDCents{100}, {}, now,
        error);
    BOOST_REQUIRE_MESSAGE(error.empty(), error);
    BOOST_REQUIRE_EQUAL(additive.size(), 1U);
    BOOST_CHECK_EQUAL(additive.front().payment.value, 100);
    BOOST_CHECK_EQUAL(additive.front().service_fee.value, 1);
    BOOST_CHECK_EQUAL(additive.front().user_total.value, 101);

    // Deducting that fee from a 1.00 DD gross amount would leave a recipient
    // output below the Paymaster's mandatory 1.00 DD payment floor. No
    // user-paid candidate may therefore be exposed to the wallet.
    const auto paid_gross = BuildGrossOfferCandidates(
        {paid}, DDCents{100}, FUNDING_MODEL_USER_PAID, DDCents{100}, {}, now,
        error);
    BOOST_REQUIRE_MESSAGE(error.empty(), error);
    BOOST_CHECK(paid_gross.empty());

    // A sponsored offer charges no DD service fee, so it remains the sole
    // exact solution and transfers the complete 1.00 DD amount.
    const auto sponsored_gross = BuildGrossOfferCandidates(
        {paid, sponsored}, DDCents{100}, FUNDING_MODEL_ALL, DDCents{100}, {},
        now, error);
    BOOST_REQUIRE_MESSAGE(error.empty(), error);
    BOOST_REQUIRE_EQUAL(sponsored_gross.size(), 1U);
    BOOST_CHECK(sponsored_gross.front().terms.funding_model ==
                FundingModel::SPONSORED);
    BOOST_CHECK_EQUAL(sponsored_gross.front().payment.value, 100);
    BOOST_CHECK_EQUAL(sponsored_gross.front().service_fee.value, 0);
    BOOST_CHECK_EQUAL(sponsored_gross.front().user_total.value, 100);
}

BOOST_AUTO_TEST_CASE(cooldown_filters_and_reputation_only_breaks_cost_ties)
{
    constexpr int64_t now = 300000;
    CKey reliable_key, failing_key;
    Announcement reliable = MakeAnnouncement(reliable_key, uint256S("21"), FundingModel::USER_PAID, 100, now);
    Announcement failing = MakeAnnouncement(failing_key, uint256S("22"), FundingModel::USER_PAID, 100, now);
    PaymasterReliabilityRecord reliable_record;
    reliable_record.provider_id = GetPaymasterId(reliable.identity_key);
    PaymasterReliabilityRecord failing_record;
    failing_record.provider_id = GetPaymasterId(failing.identity_key);
    std::string error;
    for (int i = 0; i < 5; ++i) {
        BOOST_REQUIRE(ApplyReliabilityOutcome(reliable_record, ReliabilityOutcome::SUCCESS,
                                              now - 10 + i, 100, error));
        BOOST_REQUIRE(ApplyReliabilityOutcome(failing_record, ReliabilityOutcome::PROVIDER_FAILURE,
                                              now - 10 + i, std::nullopt, error));
    }
    failing_record.cooldown_until = 0;
    std::map<PaymasterId, PaymasterReliabilityRecord> reputation{
        {reliable_record.provider_id, reliable_record},
        {failing_record.provider_id, failing_record},
    };
    auto candidates = BuildOfferCandidates({failing, reliable}, DDCents{1000},
                                            FUNDING_MODEL_USER_PAID, DDCents{100},
                                            reputation, now, error);
    BOOST_REQUIRE_EQUAL(candidates.size(), 2U);
    BOOST_CHECK(candidates.front().provider_id == reliable_record.provider_id);

    reliable_record.cooldown_until = now + 1;
    reputation[reliable_record.provider_id] = reliable_record;
    candidates = BuildOfferCandidates({failing, reliable}, DDCents{1000},
                                       FUNDING_MODEL_USER_PAID, DDCents{100},
                                       reputation, now, error);
    BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
    BOOST_CHECK(candidates.front().provider_id == failing_record.provider_id);
}


BOOST_AUTO_TEST_CASE(first_unavailable_attempt_demotes_without_five_samples)
{
    constexpr int64_t now = 450000;
    CKey cheap_key, other_key;
    const auto cheap = MakeAnnouncement(cheap_key, uint256S("51"), FundingModel::USER_PAID, 50, now);
    const auto other = MakeAnnouncement(other_key, uint256S("52"), FundingModel::USER_PAID, 100, now);
    for (auto outcome : {ReliabilityOutcome::PROVIDER_FAILURE, ReliabilityOutcome::AVAILABILITY_TIMEOUT}) {
        PaymasterReliabilityRecord record;
        record.provider_id = GetPaymasterId(cheap.identity_key);
        std::string error;
        BOOST_REQUIRE(ApplyReliabilityOutcome(record, outcome, now - 90, std::nullopt, error));
        BOOST_CHECK(!SummarizeReliability(record, now).sufficient_data);
        std::map<PaymasterId, PaymasterReliabilityRecord> history{{record.provider_id, record}};
        auto offers = BuildOfferCandidates({cheap, other}, DDCents{1000}, FUNDING_MODEL_USER_PAID,
                                           DDCents{100}, history, now, error);
        BOOST_REQUIRE_EQUAL(offers.size(), 2U);
        BOOST_CHECK(offers.front().provider_id == GetPaymasterId(other.identity_key));
        BOOST_CHECK(offers.back().IsRecommendationDeprioritized());
        FastRandomContext rng{true};
        for (int i = 0; i < 20; ++i) {
            auto selected = SelectOfferCandidate(offers, SelectionMode::PRIVACY_WEIGHTED, DDCents{100}, rng, error);
            BOOST_REQUIRE(selected);
            BOOST_CHECK(selected->provider_id == GetPaymasterId(other.identity_key));
        }
        const auto gross = BuildGrossOfferCandidates({cheap, other}, DDCents{1010}, FUNDING_MODEL_USER_PAID,
                                                     DDCents{100}, history, now, error);
        BOOST_REQUIRE_EQUAL(gross.size(), 2U);
        BOOST_CHECK(gross.front().provider_id == GetPaymasterId(other.identity_key));
        // Deprioritization is advisory; a lone provider remains usable.
        const auto lone = BuildOfferCandidates({cheap}, DDCents{1000}, FUNDING_MODEL_USER_PAID,
                                                DDCents{100}, history, now, error);
        BOOST_REQUIRE_EQUAL(lone.size(), 1U);
        BOOST_REQUIRE(SelectOfferCandidate(lone, SelectionMode::LOWEST_TOTAL_COST, DDCents{0}, rng, error));
        // A later successful payment restores ordinary price ordering.
        BOOST_REQUIRE(ApplyReliabilityOutcome(record, ReliabilityOutcome::SUCCESS, now, 10, error));
        history[record.provider_id] = record;
        offers = BuildOfferCandidates({cheap, other}, DDCents{1000}, FUNDING_MODEL_USER_PAID,
                                       DDCents{100}, history, now, error);
        BOOST_CHECK(offers.front().provider_id == record.provider_id);
        BOOST_CHECK(!offers.front().IsRecommendationDeprioritized());
    }
}

BOOST_AUTO_TEST_CASE(privacy_weighted_never_exceeds_the_authorized_tolerance)
{
    constexpr int64_t now = 400000;
    CKey first_key, second_key, expensive_key;
    const auto first = MakeAnnouncement(first_key, uint256S("31"), FundingModel::SPONSORED, 0, now);
    const auto second = MakeAnnouncement(second_key, uint256S("32"), FundingModel::USER_PAID, 10, now);
    const auto expensive = MakeAnnouncement(expensive_key, uint256S("33"), FundingModel::USER_PAID, 100, now);
    std::string error;
    const auto candidates = BuildOfferCandidates({first, second, expensive}, DDCents{1000},
                                                  FUNDING_MODEL_ALL, DDCents{100}, {}, now, error);
    BOOST_REQUIRE_EQUAL(candidates.size(), 3U);
    FastRandomContext rng{true};
    for (int i = 0; i < 20; ++i) {
        const auto selected = SelectOfferCandidate(candidates, SelectionMode::PRIVACY_WEIGHTED,
                                                   DDCents{1}, rng, error);
        BOOST_REQUIRE(selected);
        BOOST_CHECK_LE(selected->user_total.value, candidates.front().user_total.value + 1);
    }
    const auto exact = SelectOfferCandidate(candidates, SelectionMode::PRIVACY_WEIGHTED,
                                            DDCents{0}, rng, error);
    BOOST_REQUIRE(exact);
    BOOST_CHECK(exact->provider_id == candidates.front().provider_id);
}

BOOST_AUTO_TEST_CASE(payment_relay_requires_a_supported_publication_path)
{
    std::string error;
    for (const auto order : {CollaborativeSigningOrder::USER_FIRST, CollaborativeSigningOrder::PROVIDER_FIRST}) {
        BOOST_CHECK(CheckPaymentRelayProfile(PrivacyProfile::STANDARD, order, error));
        BOOST_CHECK(error.empty());
        BOOST_CHECK(!CheckPaymentRelayProfile(static_cast<PrivacyProfile>(255), order, error));
    }
    BOOST_CHECK(!CheckPaymentRelayProfile(PrivacyProfile::HIGH, CollaborativeSigningOrder::PROVIDER_FIRST, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_HIGH_PRIVACY_RELAY_UNAVAILABLE");
    BOOST_CHECK(CheckPaymentRelayProfile(PrivacyProfile::HIGH, CollaborativeSigningOrder::USER_FIRST, error));
    BOOST_CHECK(error.empty());
    BOOST_CHECK(!CheckPaymentRelayProfile(PrivacyProfile::STANDARD, static_cast<CollaborativeSigningOrder>(255), error));
}

BOOST_AUTO_TEST_CASE(quote_request_is_bound_to_persistent_session_and_user_inputs)
{
    constexpr int64_t now = 500000;
    CKey provider_key, user_key, recipient_key, change_key;
    provider_key.MakeNewKey(true);
    user_key.MakeNewKey(true);
    recipient_key.MakeNewKey(true);
    change_key.MakeNewKey(true);
    const XOnlyPubKey provider_xonly{provider_key.GetPubKey()};
    OfferCandidate offer;
    offer.provider_id = GetPaymasterId(provider_xonly);
    offer.announcement_expires_at = now + 60;
    offer.terms = OfferTerms{uint256S("41"), uint256S("42"), FundingModel::USER_PAID,
                             SponsorshipScope::PUBLIC, 100, DDCents{100}, DDCents{100000}};
    offer.payment = DDCents{1000};
    offer.service_fee = DDCents{10};
    offer.user_total = DDCents{1010};

    PaymentIntentParameters parameters;
    parameters.genesis_hash = uint256S("43");
    parameters.request_id = "550e8400-e29b-41d4-a716-446655440000";
    parameters.session_id = uint256S("44");
    parameters.client_nonce = uint256S("45");
    parameters.canonical_request_hash = uint256S("4501");
    parameters.requested_fee_mode = FeeMode::AUTO;
    parameters.privacy_profile = PrivacyProfile::HIGH;
    parameters.selection_mode = SelectionMode::PRIVACY_WEIGHTED;
    parameters.user_dd_inputs = {COutPoint{uint256S("46"), 1}};
    parameters.recipient_script = TaprootScript(recipient_key);
    parameters.user_dd_change_script = TaprootScript(change_key);
    parameters.expires_at = now + 30;
    std::string error;
    auto intent = BuildUnsignedPaymentIntent(offer, parameters, now, error);
    BOOST_REQUIRE_MESSAGE(intent, error);

    std::vector<unsigned char> signature(64);
    BOOST_REQUIRE(user_key.SignSchnorr(GetUserInputControlHash(*intent, parameters.user_dd_inputs[0]),
                                      signature, nullptr, uint256{}));
    auto request = FinalizeQuoteRequest(*intent, {XOnlyPubKey{user_key.GetPubKey()}},
                                        {signature}, std::nullopt, std::nullopt, now, error);
    BOOST_REQUIRE_MESSAGE(request, error);
    BOOST_CHECK_EQUAL(request->intent.request_id, parameters.request_id);
    BOOST_CHECK(request->intent.session_id == parameters.session_id);
    BOOST_CHECK(request->intent.provider_id == offer.provider_id);
    BOOST_CHECK(request->intent.canonical_request_hash ==
                parameters.canonical_request_hash);
    BOOST_CHECK(request->intent.requested_fee_mode == FeeMode::AUTO);
    BOOST_CHECK(request->intent.privacy_profile == PrivacyProfile::HIGH);
    BOOST_CHECK(request->intent.selection_mode ==
                SelectionMode::PRIVACY_WEIGHTED);

    const auto provider_first{CollaborativeSigningOrder::PROVIDER_FIRST};
    // Historic high-privacy provider-first requests still have an exact wire
    // representation. Reject new signatures without invalidating saved data.
    BOOST_CHECK(!CheckPaymentRelayProfile(parameters.privacy_profile, provider_first, error));
    auto proposed = BuildUnsignedPaymentIntent(offer, parameters, now, provider_first, error);
    BOOST_REQUIRE_MESSAGE(proposed, error);
    BOOST_CHECK_EQUAL(proposed->version, PaymentIntent::PROVIDER_FIRST_VERSION);
    const XOnlyPubKey user_output_key{user_key.GetPubKey()};
    BOOST_CHECK(!FinalizeQuoteRequest(*proposed, {user_output_key}, {signature},
        std::nullopt, std::nullopt, now, provider_first, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_USER_INPUT_SIGNATURE");
    std::vector<unsigned char> approval(64);
    BOOST_REQUIRE(user_key.SignSchnorr(GetUserInputControlHash(*proposed, parameters.user_dd_inputs[0]),
                                      approval, nullptr, uint256{}));
    BOOST_CHECK(!FinalizeQuoteRequest(*proposed, {user_output_key}, {approval},
        std::nullopt, std::nullopt, now, error));
    auto provider_first_request = FinalizeQuoteRequest(*proposed, {user_output_key}, {approval},
        std::nullopt, std::nullopt, now, provider_first, error);
    BOOST_REQUIRE_MESSAGE(provider_first_request, error);
    BOOST_CHECK_EQUAL(provider_first_request->version, PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION);
    BOOST_CHECK(!ValidateQuoteRequestEnvelope(*provider_first_request, parameters.genesis_hash, now, error));
    BOOST_CHECK(ValidateQuoteRequestEnvelope(*provider_first_request, parameters.genesis_hash, now, provider_first, error));
    auto downgraded = *provider_first_request;
    downgraded.version = DigiDollar::Paymaster::PROTOCOL_VERSION;
    BOOST_CHECK(!ValidateQuoteRequestEnvelope(downgraded, parameters.genesis_hash, now, provider_first, error));
    BOOST_CHECK(!ValidateQuoteRequestEnvelope(downgraded, parameters.genesis_hash, now, error));

    ClientPaymentOrder order;
    order.version = ClientPaymentOrder::PROVIDER_FIRST_VERSION;
    order.genesis_hash = parameters.genesis_hash;
    order.request_id = parameters.request_id;
    order.session_id = parameters.session_id;
    order.recipient_script = parameters.recipient_script;
    order.requested_amount = offer.payment;
    order.maximum_service_fee = offer.service_fee;
    order.user_inputs = parameters.user_dd_inputs;
    order.fee_mode = parameters.requested_fee_mode;
    order.privacy = parameters.privacy_profile;
    order.selection = parameters.selection_mode;
    order.maximum_attempts = 1;
    const uint256 legacy_hash{CanonicalClientRequestHash(order.request_id, order.recipient_script,
        order.requested_amount, order.maximum_service_fee, order.user_inputs, order.fee_mode, order.privacy,
        order.selection, order.maximum_attempts, false, false, std::nullopt, std::nullopt, std::nullopt)};
    order.canonical_request_hash = ProviderFirstClientRequestHash(legacy_hash);
    BOOST_CHECK(order.canonical_request_hash != legacy_hash);
    PaymentSession saved;
    saved.request_id = order.request_id;
    saved.session_id = order.session_id;
    saved.requested_amount = order.requested_amount;
    saved.canonical_request_hash = order.canonical_request_hash;
    saved.fee_mode_requested = order.fee_mode;
    saved.user_inputs = order.user_inputs;
    auto bound_intent{provider_first_request->intent};
    bound_intent.canonical_request_hash = saved.canonical_request_hash;
    BOOST_CHECK(ValidateClientPaymentOrder(order, saved, &bound_intent, order.genesis_hash, error));
    bound_intent.version = PaymentIntent::CURRENT_VERSION;
    BOOST_CHECK(!ValidateClientPaymentOrder(order, saved, &bound_intent, order.genesis_hash, error));
    order.version = ClientPaymentOrder::CURRENT_VERSION;
    BOOST_CHECK(!ValidateClientPaymentOrder(order, saved, &bound_intent, order.genesis_hash, error));

    order.version = ClientPaymentOrder::MERCHANT_VOUCHER_VERSION;
    order.preferred_provider = bound_intent.provider_id;
    order.preferred_offer = bound_intent.offer_id;
    order.merchant_voucher_commitment = uint256S("1405");
    order.fee_mode = saved.fee_mode_requested = bound_intent.requested_fee_mode = FeeMode::PAYMASTER;
    const uint256 merchant_base_hash{CanonicalClientRequestHash(order.request_id, order.recipient_script,
        order.requested_amount, order.maximum_service_fee, order.user_inputs, order.fee_mode, order.privacy,
        order.selection, order.maximum_attempts, false, false, std::nullopt, std::nullopt, std::nullopt)};
    order.canonical_request_hash = MerchantVoucherClientRequestHash(merchant_base_hash, order.merchant_voucher_commitment);
    saved.canonical_request_hash = order.canonical_request_hash;
    bound_intent.canonical_request_hash = saved.canonical_request_hash;
    bound_intent.version = PaymentIntent::MERCHANT_VOUCHER_VERSION;
    bound_intent.funding_model = FundingModel::SPONSORED;
    bound_intent.sponsorship_scope = SponsorshipScope::RESTRICTED;
    bound_intent.sponsorship_authorization_hash = order.merchant_voucher_commitment;
    BOOST_CHECK(ValidateClientPaymentOrder(order, saved, &bound_intent, order.genesis_hash, error));
    bound_intent.sponsorship_authorization_hash = uint256S("1406");
    BOOST_CHECK(!ValidateClientPaymentOrder(order, saved, &bound_intent, order.genesis_hash, error));
    bound_intent.sponsorship_authorization_hash = order.merchant_voucher_commitment;
    ++bound_intent.recipient_amount.value;
    BOOST_CHECK(!ValidateClientPaymentOrder(order, saved, &bound_intent, order.genesis_hash, error));
    order.version = ClientPaymentOrder::PROVIDER_FIRST_VERSION;
    BOOST_CHECK(!ValidateClientPaymentOrder(order, saved, nullptr, order.genesis_hash, error));

    signature[0] ^= 1;
    BOOST_CHECK(!FinalizeQuoteRequest(*intent, {XOnlyPubKey{user_key.GetPubKey()}},
                                      {signature}, std::nullopt, std::nullopt, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_USER_INPUT_SIGNATURE");
}

BOOST_AUTO_TEST_CASE(unsigned_intent_rejects_replay_unsafe_and_expired_parameters)
{
    constexpr int64_t now = 600000;
    CKey provider_key, recipient_key;
    provider_key.MakeNewKey(true);
    recipient_key.MakeNewKey(true);
    OfferCandidate offer;
    offer.provider_id = GetPaymasterId(XOnlyPubKey{provider_key.GetPubKey()});
    offer.announcement_expires_at = now + 60;
    offer.terms = OfferTerms{uint256S("51"), uint256S("52"), FundingModel::SPONSORED,
                             SponsorshipScope::PUBLIC, 0, DDCents{100}, DDCents{100000}};
    offer.payment = DDCents{1000};

    PaymentIntentParameters parameters;
    parameters.genesis_hash = uint256S("53");
    parameters.request_id = "550e8400-e29b-41d4-a716-446655440001";
    parameters.session_id = uint256S("54");
    parameters.client_nonce = uint256S("55");
    parameters.canonical_request_hash = uint256S("5501");
    const COutPoint input{uint256S("56"), 0};
    parameters.user_dd_inputs = {input, input};
    parameters.recipient_script = TaprootScript(recipient_key);
    parameters.expires_at = now + 30;
    std::string error;
    BOOST_CHECK(!BuildUnsignedPaymentIntent(offer, parameters, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_INTENT_INPUTS");

    parameters.user_dd_inputs = {input};
    parameters.expires_at = now + 61;
    BOOST_CHECK(!BuildUnsignedPaymentIntent(offer, parameters, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_INTENT_PARAMETERS");
}

BOOST_AUTO_TEST_CASE(new_preparation_requires_a_full_announcement_window)
{
    constexpr int64_t now{500000};
    CKey key;
    auto announcement = MakeAnnouncement(key, uint256S("71"), FundingModel::USER_PAID, 50, now);
    announcement.expires_at = now + 4;
    std::string error;
    auto offers = BuildGrossOfferCandidates({announcement}, DDCents{1643},
        FUNDING_MODEL_USER_PAID, DDCents{100}, {}, now, error);
    BOOST_REQUIRE_EQUAL(offers.size(), 1U);
    BOOST_CHECK_EQUAL(offers[0].payment.value, 1634);
    BOOST_CHECK_EQUAL(offers[0].service_fee.value, 9);
    BOOST_CHECK(!offers[0].HasPreparationWindow(now));
    // The announcement is authentic and unexpired, but four seconds must not
    // become the entire authentication, Capacity and quote exchange window.
    announcement.sequence++;
    announcement.expires_at = now + ANNOUNCEMENT_TTL_SECONDS;
    offers = BuildGrossOfferCandidates({announcement}, DDCents{1643},
        FUNDING_MODEL_USER_PAID, DDCents{100}, {}, now, error);
    BOOST_REQUIRE_EQUAL(offers.size(), 1U);
    BOOST_CHECK(offers[0].HasPreparationWindow(now));
    BOOST_CHECK(offers[0].HasPreparationWindow(announcement.expires_at - DEFAULT_QUOTE_TTL_SECONDS));
    BOOST_CHECK(!offers[0].HasPreparationWindow(announcement.expires_at - DEFAULT_QUOTE_TTL_SECONDS + 1));
    BOOST_CHECK(!offers[0].HasPreparationWindow(announcement.expires_at));
}

BOOST_AUTO_TEST_SUITE_END()
