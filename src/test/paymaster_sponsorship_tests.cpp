// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Restricted-capability binding and single-use authorization tests. */

#include <boost/test/unit_test.hpp>

#include <key.h>
#include <netbase.h>
#include <paymaster/sponsorship.h>
#include <script/script.h>
#include <streams.h>
#include <version.h>
#include <test/util/setup_common.h>

using namespace DigiDollar::Paymaster;

namespace {

RestrictedServiceDescriptor SignedDescriptor(const CKey& provider_key,
                                              const CKey& sponsor_key,
                                              const uint256& genesis,
                                              int64_t now)
{
    RestrictedServiceDescriptor descriptor;
    descriptor.genesis_hash = genesis;
    descriptor.provider_id = GetPaymasterId(XOnlyPubKey{provider_key.GetPubKey()});
    descriptor.p2p_endpoint = LookupNumeric("8.8.8.8", 12024);
    descriptor.offer_id = uint256::ONE;
    descriptor.policy_hash = uint256S("02");
    descriptor.sponsor_authorization_key = XOnlyPubKey{sponsor_key.GetPubKey()};
    descriptor.sponsor_display_name = "Test Sponsor";
    descriptor.expires_at = now + 300;
    descriptor.admission_sequence = 1;
    descriptor.min_confirmations = 1;
    for (uint32_t i = 0; i < REQUIRED_ADMISSION_SLOTS; ++i) {
        AdmissionSlotProof slot;
        slot.dgb_outpoint = COutPoint{uint256::ONE, i};
        slot.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        slot.reference_block = uint256::ONE;
        slot.expires_at = descriptor.expires_at;
        slot.dgb_control_signature.resize(64);
        descriptor.minimum_liquidity_proof.push_back(std::move(slot));
    }
    descriptor.provider_identity_signature.resize(64);
    BOOST_REQUIRE(provider_key.SignSchnorr(GetRestrictedDescriptorSignatureHash(descriptor),
                                           descriptor.provider_identity_signature,
                                           nullptr, uint256{}));
    return descriptor;
}

SponsorshipCapability SignedCapability(const CKey& sponsor_key,
                                       const RestrictedServiceDescriptor& descriptor,
                                       const CScript& recipient,
                                       DDCents amount,
                                       const uint256& nonce,
                                       int64_t now)
{
    SponsorshipCapability capability;
    capability.genesis_hash = descriptor.genesis_hash;
    capability.provider_id = descriptor.provider_id;
    capability.offer_id = descriptor.offer_id;
    capability.policy_hash = descriptor.policy_hash;
    capability.recipient_script = recipient;
    capability.amount = amount;
    capability.payment_request_nonce = nonce;
    capability.expires_at = now + 120;
    capability.sponsor_signature.resize(64);
    BOOST_REQUIRE(sponsor_key.SignSchnorr(GetSponsorshipCapabilitySignatureHash(capability),
                                          capability.sponsor_signature, nullptr, uint256{}));
    return capability;
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(paymaster_sponsorship_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(merchant_batch_voucher_binds_ordered_recipients_and_miner_fee_limit)
{
    CKey issuer, first, second;
    issuer.MakeNewKey(true);
    first.MakeNewKey(true);
    second.MakeNewKey(true);
    std::vector<PaymentBatchRecipient> recipients{
        {CScript{} << OP_1 << ToByteVector(XOnlyPubKey{first.GetPubKey()}), DDCents{100}},
        {CScript{} << OP_1 << ToByteVector(XOnlyPubKey{second.GetPubKey()}), DDCents{401}},
    };
    const XOnlyPubKey issuer_key{issuer.GetPubKey()};
    constexpr int64_t now{1000};
    MerchantVoucher voucher;
    voucher.version = MerchantVoucher::SPONSORED_BATCH_VERSION;
    voucher.genesis_hash = uint256S("01");
    voucher.provider_id = GetPaymasterId(issuer_key);
    voucher.nonce = uint256S("02");
    voucher.invoice_commitment = uint256S("03");
    voucher.amount = DDCents{501};
    voucher.maximum_network_fee = DGBSatoshis{10'000'000};
    voucher.terms_commitment = GetMerchantBatchCommitment(recipients);
    voucher.issued_at = now - 1;
    voucher.expires_at = now + 30;
    voucher.issuer_signature.resize(64);
    BOOST_REQUIRE(issuer.SignSchnorr(GetMerchantVoucherSignatureHash(voucher),
        voucher.issuer_signature, nullptr, uint256{}));

    DataStream encoded;
    encoded << voucher;
    MerchantVoucher decoded;
    std::string error;
    BOOST_REQUIRE_MESSAGE(DecodeMerchantVoucher(MakeUCharSpan(encoded), decoded, error), error);
    BOOST_CHECK(GetMerchantVoucherRedemptionKey(decoded) == GetMerchantVoucherRedemptionKey(voucher));
    const auto validate = [&](const uint256& commitment, DGBSatoshis fee, int64_t time) {
        return ValidateMerchantBatchVoucher(decoded, issuer_key, voucher.genesis_hash,
            voucher.invoice_commitment, commitment, voucher.amount, fee, time, error);
    };
    BOOST_REQUIRE_MESSAGE(validate(voucher.terms_commitment, voucher.maximum_network_fee, now), error);
    std::swap(recipients[0], recipients[1]);
    BOOST_CHECK(!validate(GetMerchantBatchCommitment(recipients), voucher.maximum_network_fee, now));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MERCHANT_VOUCHER_INVOICE");
    BOOST_CHECK(!validate(voucher.terms_commitment, DGBSatoshis{10'000'001}, now));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MERCHANT_VOUCHER_FEE");
    BOOST_CHECK(!validate(voucher.terms_commitment, voucher.maximum_network_fee, voucher.expires_at));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MERCHANT_VOUCHER_EXPIRED");
    BOOST_CHECK(!ValidateMerchantVoucherTerms(decoded, voucher.genesis_hash, voucher.provider_id,
        voucher.invoice_commitment, recipients.front().script_pub_key, voucher.amount, FundingModel::SPONSORED, now, error));
}

BOOST_AUTO_TEST_CASE(canonical_invoice_binds_the_batch_and_tariff_separately)
{
    CKey issuer;
    issuer.MakeNewKey(true);
    const XOnlyPubKey identity{issuer.GetPubKey()};
    MerchantVoucher voucher;
    voucher.version = MerchantVoucher::CANONICAL_BATCH_VERSION;
    voucher.genesis_hash = uint256S("01");
    voucher.provider_id = GetPaymasterId(identity);
    voucher.nonce = uint256S("02");
    voucher.invoice_commitment = uint256S("03");
    voucher.batch_commitment = uint256S("04");
    voucher.amount = DDCents{501};
    voucher.maximum_network_fee = DGBSatoshis{1000};
    voucher.issued_at = 100;
    voucher.expires_at = 200;
    voucher.issuer_signature.resize(64);
    for (const auto fee : {0, 6}) {
        if (fee) {
            voucher.funding_model = FundingModel::USER_PAID;
            voucher.maximum_service_fee = DDCents{fee};
            voucher.terms_commitment = uint256S("05");
        }
        BOOST_REQUIRE(issuer.SignSchnorr(GetMerchantVoucherSignatureHash(voucher),
            voucher.issuer_signature, nullptr, uint256{}));
        DataStream encoded;
        encoded << voucher;
        MerchantVoucher decoded;
        std::string error;
        BOOST_REQUIRE_MESSAGE(DecodeMerchantVoucher(MakeUCharSpan(encoded), decoded, error), error);
        const auto valid = [&](int64_t charged) {
            return ValidateMerchantBatchVoucher(decoded, identity, voucher.genesis_hash, voucher.invoice_commitment,
                voucher.batch_commitment, voucher.amount, voucher.maximum_network_fee, 150, error, DDCents{charged});
        };
        BOOST_REQUIRE_MESSAGE(valid(fee), error);
        BOOST_CHECK(!valid(fee + 1));
        decoded.terms_commitment = uint256S("06");
        BOOST_CHECK(!valid(fee));
        decoded = voucher;
        decoded.batch_commitment = uint256S("07");
        BOOST_CHECK(!valid(fee));
        DigiDollarInvoiceURI invoice;
        invoice.sponsor = voucher.provider_id;
        invoice.amount = voucher.amount;
        invoice.batch_commitment = voucher.batch_commitment;
        invoice.invoice_commitment = voucher.invoice_commitment;
        invoice.voucher_commitment = GetMerchantVoucherSignatureHash(voucher);
        invoice.requires_sponsorship = fee == 0;
        const auto reject_address = [](const std::string&) { return false; };
        const auto link = FormatDigiDollarInvoiceURI(invoice, reject_address, error);
        BOOST_REQUIRE_MESSAGE(link, error);
        BOOST_CHECK(!ParseDigiDollarInvoiceURI(*link, reject_address, error));
        const auto parsed = ParseDigiDollarInvoiceURI(*link, reject_address, error, /*allow_batch=*/true);
        BOOST_REQUIRE_MESSAGE(parsed, error);
        BOOST_CHECK(ValidateMerchantVoucherReference(voucher, *parsed, {}, error));
        BOOST_CHECK(!ValidateMerchantVoucherReference(decoded, *parsed, {}, error));
    }
}

BOOST_AUTO_TEST_CASE(descriptor_binds_provider_endpoint_policy_and_sponsor_key)
{
    CKey provider_key;
    CKey sponsor_key;
    provider_key.MakeNewKey(true);
    sponsor_key.MakeNewKey(true);
    const int64_t now{100000};
    const uint256 genesis = uint256S("03");
    auto descriptor = SignedDescriptor(provider_key, sponsor_key, genesis, now);
    std::string error;
    BOOST_REQUIRE_MESSAGE(ValidateRestrictedServiceDescriptor(
        descriptor, XOnlyPubKey{provider_key.GetPubKey()}, genesis, now, error), error);

    descriptor.offer_id = uint256S("04");
    BOOST_CHECK(!ValidateRestrictedServiceDescriptor(
        descriptor, XOnlyPubKey{provider_key.GetPubKey()}, genesis, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_DESCRIPTOR_SIGNATURE");
}

BOOST_AUTO_TEST_CASE(restricted_descriptor_cannot_restore_an_unsupported_route)
{
    CKey provider_key, sponsor_key;
    provider_key.MakeNewKey(true);
    sponsor_key.MakeNewKey(true);
    constexpr int64_t now{100000};
    auto descriptor = SignedDescriptor(provider_key, sponsor_key, uint256::ONE, now);
    CNetAddr i2p;
    BOOST_REQUIRE(i2p.SetSpecial("udhDrtrcetjm5sxzskjyr5ztpeszydbh4dpl3pl4utgqqw2v4jna.b32.i2p"));
    for (const auto& endpoint : {CService{i2p, 12025}, LookupNumeric("8.8.8.8", 0)}) {
        descriptor.p2p_endpoint = endpoint;
        BOOST_REQUIRE(provider_key.SignSchnorr(GetRestrictedDescriptorSignatureHash(descriptor),
                                               descriptor.provider_identity_signature, nullptr, uint256{}));
        std::string error;
        BOOST_CHECK(!ValidateRestrictedServiceDescriptor(descriptor, XOnlyPubKey{provider_key.GetPubKey()},
                                                         uint256::ONE, now, error, true));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_UNROUTABLE_ENDPOINT");
    }
}

BOOST_AUTO_TEST_CASE(capability_is_bound_to_one_payment_and_descriptor)
{
    CKey provider_key;
    CKey sponsor_key;
    provider_key.MakeNewKey(true);
    sponsor_key.MakeNewKey(true);
    const int64_t now{100000};
    const uint256 genesis = uint256S("03");
    const uint256 nonce = uint256S("05");
    const CScript recipient = CScript{} << OP_TRUE;
    const DDCents amount{2500};
    const auto descriptor = SignedDescriptor(provider_key, sponsor_key, genesis, now);
    auto capability = SignedCapability(sponsor_key, descriptor, recipient, amount, nonce, now);
    std::string error;
    BOOST_REQUIRE_MESSAGE(ValidateSponsorshipCapability(
        capability, descriptor, recipient, amount, nonce, genesis, now, error), error);
    BOOST_CHECK(!GetSponsorshipCapabilityHash(capability).IsNull());

    BOOST_CHECK(!ValidateSponsorshipCapability(
        capability, descriptor, recipient, DDCents{2501}, nonce, genesis, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPABILITY_BINDING_MISMATCH");
    BOOST_CHECK(!ValidateSponsorshipCapability(
        capability, descriptor, recipient, amount, uint256S("06"), genesis, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPABILITY_BINDING_MISMATCH");

    capability.amount = DDCents{2501};
    BOOST_CHECK(!ValidateSponsorshipCapability(
        capability, descriptor, recipient, capability.amount, nonce, genesis, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CAPABILITY_SIGNATURE");
}

BOOST_AUTO_TEST_CASE(scope_fee_and_authorization_rules_fail_closed)
{
    std::string error;
    BOOST_CHECK(ValidateSponsorshipBinding(FundingModel::SPONSORED,
                                           SponsorshipScope::PUBLIC, 0, DDCents{0},
                                           uint256{}, error));
    BOOST_CHECK(ValidateSponsorshipBinding(FundingModel::SPONSORED,
                                           SponsorshipScope::RESTRICTED, 0, DDCents{0},
                                           uint256::ONE, error));
    BOOST_CHECK(!ValidateSponsorshipBinding(FundingModel::SPONSORED,
                                            SponsorshipScope::RESTRICTED, 0, DDCents{0},
                                            uint256{}, error));
    BOOST_CHECK(!ValidateSponsorshipBinding(FundingModel::SPONSORED,
                                            SponsorshipScope::PUBLIC, 10, DDCents{1},
                                            uint256{}, error));
    BOOST_CHECK(ValidateSponsorshipBinding(FundingModel::USER_PAID,
                                           SponsorshipScope::PUBLIC, 50, DDCents{1},
                                           uint256{}, error));
    BOOST_CHECK(!ValidateSponsorshipBinding(FundingModel::USER_PAID,
                                            SponsorshipScope::RESTRICTED, 50, DDCents{1},
                                            uint256::ONE, error));
}

BOOST_AUTO_TEST_CASE(durable_record_contains_only_hashes_and_enforces_transition_times)
{
    SponsorshipAuthorizationRecord record;
    record.capability_hash = uint256::ONE;
    record.payment_binding_hash = uint256S("02");
    record.reservation_id = uint256S("03");
    record.reserved_at = 100;
    record.expires_at = 200;
    std::string error;
    BOOST_CHECK(ValidateSponsorshipAuthorizationRecord(record, error));

    record.state = SponsorshipAuthorizationState::CONSUMED;
    record.consumed_at = 150;
    BOOST_CHECK(ValidateSponsorshipAuthorizationRecord(record, error));
    record.consumed_at = 201;
    BOOST_CHECK(!ValidateSponsorshipAuthorizationRecord(record, error));
}

BOOST_AUTO_TEST_CASE(oversized_sponsorship_vectors_fail_while_decoding)
{
    CKey provider_key;
    provider_key.MakeNewKey(true);
    CKey sponsor_key;
    sponsor_key.MakeNewKey(true);
    const uint256 genesis = uint256::ONE;
    const int64_t now{100000};
    const auto descriptor = SignedDescriptor(provider_key, sponsor_key, genesis, now);

    // Valid shapes keep their exact wire bytes.
    CDataStream valid{SER_NETWORK, ::PROTOCOL_VERSION};
    valid << descriptor;
    RestrictedServiceDescriptor decoded;
    valid >> decoded;
    BOOST_CHECK_EQUAL(decoded.minimum_liquidity_proof.size(), REQUIRED_ADMISSION_SLOTS);

    // Counts above the protocol bounds are rejected before element allocation.
    auto oversized = descriptor;
    oversized.minimum_liquidity_proof.push_back(oversized.minimum_liquidity_proof.front());
    CDataStream too_many_proofs{SER_NETWORK, ::PROTOCOL_VERSION};
    too_many_proofs << oversized;
    BOOST_CHECK_THROW(too_many_proofs >> decoded, std::ios_base::failure);
    oversized = descriptor;
    oversized.provider_identity_signature.resize(65);
    CDataStream long_provider_signature{SER_NETWORK, ::PROTOCOL_VERSION};
    long_provider_signature << oversized;
    BOOST_CHECK_THROW(long_provider_signature >> decoded, std::ios_base::failure);

    auto capability = SignedCapability(sponsor_key, descriptor, CScript{} << OP_TRUE,
                                       DDCents{100}, uint256::ONE, now);
    capability.sponsor_signature.resize(65);
    CDataStream long_sponsor_signature{SER_NETWORK, ::PROTOCOL_VERSION};
    long_sponsor_signature << capability;
    SponsorshipCapability decoded_capability;
    BOOST_CHECK_THROW(long_sponsor_signature >> decoded_capability, std::ios_base::failure);
}

BOOST_AUTO_TEST_SUITE_END()
