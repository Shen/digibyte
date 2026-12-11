// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Restricted-sponsorship descriptor and capability validation.
 * Capabilities bind one provider, client, recipient, amount, and expiry; they
 * supplement normal Paymaster validation and never replace it.
 */

#include <paymaster/sponsorship.h>

#include <consensus/amount.h>
#include <hash.h>
#include <streams.h>
#include <version.h>

#include <algorithm>
#include <set>

namespace DigiDollar::Paymaster {
namespace {

void HashAdmissionProof(HashWriter& hasher, const AdmissionSlotProof& slot)
{
    hasher << slot.dgb_outpoint << slot.dgb_creating_tx.GetHash() << slot.dgb_value
           << slot.dgb_control_signature << slot.carrier_outpoint
           << slot.carrier_creating_tx.GetHash() << slot.carrier_value
           << slot.carrier_control_signature << slot.reference_block << slot.expires_at;
}

} // namespace

uint256 GetRestrictedDescriptorSignatureHash(const RestrictedServiceDescriptor& descriptor)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Restricted Descriptor v1");
    hasher << descriptor.version << descriptor.genesis_hash << descriptor.provider_id
           << WithParams(CNetAddr::V2, descriptor.p2p_endpoint)
           << descriptor.offer_id << descriptor.policy_hash
           << descriptor.sponsor_authorization_key << descriptor.sponsor_display_name
           << descriptor.authorization_scheme << descriptor.expires_at
           << descriptor.admission_sequence << descriptor.min_confirmations
           << static_cast<uint64_t>(descriptor.minimum_liquidity_proof.size());
    for (const AdmissionSlotProof& slot : descriptor.minimum_liquidity_proof) {
        HashAdmissionProof(hasher, slot);
    }
    return hasher.GetSHA256();
}

uint256 GetSponsorshipCapabilitySignatureHash(const SponsorshipCapability& capability)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Sponsorship Capability v1");
    hasher << capability.version << capability.genesis_hash << capability.provider_id
           << capability.offer_id << capability.policy_hash << capability.recipient_script
           << capability.amount << capability.payment_request_nonce << capability.expires_at;
    return hasher.GetSHA256();
}

uint256 GetSponsorshipCapabilityHash(const SponsorshipCapability& capability)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Sponsorship Capability Id v1");
    hasher << GetSponsorshipCapabilitySignatureHash(capability) << capability.sponsor_signature;
    return hasher.GetSHA256();
}

uint256 GetMerchantVoucherSignatureHash(const MerchantVoucher& voucher)
{
    HashWriter hasher = TaggedHash(voucher.version == MerchantVoucher::DISCOUNTED_TARIFF_VERSION
        ? "DigiByte Paymaster Merchant Invoice Voucher v2" : "DigiByte Paymaster Merchant Invoice Voucher v1");
    hasher << voucher.version << static_cast<uint8_t>(voucher.purpose) << voucher.genesis_hash
           << voucher.provider_id << voucher.nonce << voucher.invoice_commitment << voucher.recipient_script
           << voucher.amount << static_cast<uint8_t>(voucher.funding_model) << voucher.maximum_network_fee
           << voucher.maximum_service_fee << voucher.tariff_id << voucher.issued_at << voucher.expires_at;
    return hasher.GetSHA256();
}

uint256 GetMerchantVoucherRedemptionKey(const MerchantVoucher& voucher)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Merchant Voucher Redemption v1");
    hasher << voucher.genesis_hash << voucher.provider_id << voucher.nonce;
    return hasher.GetSHA256();
}

uint256 GetMerchantTariffId(const uint256& policy_hash, const uint256& offer_id, uint32_t discounted_rate_bps)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Merchant Customer Tariff v1");
    hasher << policy_hash << offer_id << discounted_rate_bps;
    return hasher.GetSHA256();
}

std::optional<MerchantTariffPrice> PriceMerchantTariff(DDCents amount, uint32_t reference_rate_bps, DDCents policy_fee_cap)
{
    const uint32_t discounted_rate{DiscountedMerchantRate(reference_rate_bps)};
    if (discounted_rate == 0) return std::nullopt;
    const auto normal = ComputePaymasterFee(amount, reference_rate_bps, policy_fee_cap);
    const auto fee = ComputePaymasterFee(amount, discounted_rate, policy_fee_cap);
    if (!normal || !fee || normal->value <= fee->value) return std::nullopt;
    return MerchantTariffPrice{*fee, DDCents{normal->value - fee->value}, DDCents{amount.value + fee->value}};
}

bool DecodeMerchantVoucher(Span<const unsigned char> bytes, MerchantVoucher& voucher, std::string& error)
{
    voucher = {};
    if (bytes.empty() || bytes.size() > MerchantVoucher::MAX_SERIALIZED_SIZE) {
        error = "PAYMASTER_MERCHANT_VOUCHER_ENCODING";
        return false;
    }
    try {
        MerchantVoucher decoded;
        SpanReader stream{::PROTOCOL_VERSION, bytes};
        stream >> decoded;
        CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
        canonical << decoded;
        const auto input{MakeByteSpan(bytes)};
        if (stream.empty() && std::equal(canonical.begin(), canonical.end(), input.begin(), input.end())) {
            voucher = std::move(decoded);
            error.clear();
            return true;
        }
    } catch (const std::ios_base::failure&) {
    }
    error = "PAYMASTER_MERCHANT_VOUCHER_ENCODING";
    return false;
}

bool ValidateMerchantVoucherTerms(const MerchantVoucher& voucher, const uint256& expected_genesis,
                                  const PaymasterId& provider_id, const uint256& invoice_commitment,
                                  const CScript& recipient_script, DDCents amount, FundingModel funding_model,
                                  int64_t now, std::string& error)
{
    const bool discounted{voucher.version == MerchantVoucher::DISCOUNTED_TARIFF_VERSION};
    if ((!discounted && voucher.version != MerchantVoucher::CURRENT_VERSION) || voucher.purpose != MerchantVoucherPurpose::INVOICE ||
        expected_genesis.IsNull() || voucher.genesis_hash != expected_genesis) {
        error = "PAYMASTER_MERCHANT_VOUCHER_VERSION_OR_CHAIN";
        return false;
    }
    if (voucher.nonce.IsNull() || provider_id.IsNull() || voucher.provider_id != provider_id) {
        error = "PAYMASTER_MERCHANT_VOUCHER_ISSUER";
        return false;
    }
    int witness_version{-1};
    std::vector<unsigned char> witness_program;
    if (voucher.invoice_commitment.IsNull() || voucher.invoice_commitment != invoice_commitment ||
        voucher.recipient_script != recipient_script || voucher.amount != amount ||
        amount.value < 100 || amount.value > MAX_DD_OUTPUT_CENTS ||
        !recipient_script.IsWitnessProgram(witness_version, witness_program) ||
        witness_version != 1 || witness_program.size() != 32 || !XOnlyPubKey{witness_program}.IsFullyValid()) {
        error = "PAYMASTER_MERCHANT_VOUCHER_INVOICE";
        return false;
    }
    if (funding_model != (discounted ? FundingModel::USER_PAID : FundingModel::SPONSORED) || voucher.funding_model != funding_model ||
        (discounted ? (voucher.tariff_id.IsNull() || voucher.maximum_service_fee.value <= 0 ||
                       voucher.maximum_service_fee.value > MAX_DD_OUTPUT_CENTS)
                    : (!voucher.tariff_id.IsNull() || voucher.maximum_service_fee.value != 0)) ||
        voucher.maximum_network_fee.value <= 0 || !MoneyRange(voucher.maximum_network_fee.value)) {
        error = "PAYMASTER_MERCHANT_VOUCHER_FEE";
        return false;
    }
    if (voucher.issued_at <= 0 || voucher.issued_at > now ||
        !IsPaymasterAuthorizationCurrent(voucher.expires_at, now)) {
        error = "PAYMASTER_MERCHANT_VOUCHER_EXPIRED";
        return false;
    }
    if (voucher.issuer_signature.size() != 64) {
        error = "PAYMASTER_MERCHANT_VOUCHER_SIGNATURE";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateMerchantVoucher(const MerchantVoucher& voucher, const XOnlyPubKey& provider_identity_key,
                             const uint256& expected_genesis, const uint256& invoice_commitment,
                             const CScript& recipient_script, DDCents amount, FundingModel funding_model,
                             DGBSatoshis network_fee, DDCents service_fee, int64_t now, std::string& error)
{
    if (!provider_identity_key.IsFullyValid()) {
        error = "PAYMASTER_MERCHANT_VOUCHER_ISSUER";
        return false;
    }
    if (!ValidateMerchantVoucherTerms(voucher, expected_genesis, GetPaymasterId(provider_identity_key),
                                       invoice_commitment, recipient_script, amount, funding_model, now, error)) {
        return false;
    }
    if (service_fee.value < 0 || service_fee.value > voucher.maximum_service_fee.value ||
        (funding_model == FundingModel::USER_PAID && service_fee.value == 0) ||
        network_fee.value <= 0 || network_fee.value > voucher.maximum_network_fee.value) {
        error = "PAYMASTER_MERCHANT_VOUCHER_FEE";
        return false;
    }
    if (!provider_identity_key.VerifySchnorr(GetMerchantVoucherSignatureHash(voucher), voucher.issuer_signature)) {
        error = "PAYMASTER_MERCHANT_VOUCHER_SIGNATURE";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateRestrictedServiceDescriptor(const RestrictedServiceDescriptor& descriptor,
                                         const XOnlyPubKey& provider_identity_key,
                                         const uint256& expected_genesis,
                                         int64_t now,
                                         std::string& error,
                                         bool allow_local_endpoint)
{
    if (descriptor.version != RestrictedServiceDescriptor::CURRENT_VERSION ||
        descriptor.genesis_hash != expected_genesis) {
        error = "PAYMASTER_WRONG_PROTOCOL_OR_CHAIN";
        return false;
    }
    if (!provider_identity_key.IsFullyValid() ||
        descriptor.provider_id != GetPaymasterId(provider_identity_key)) {
        error = "PAYMASTER_INVALID_IDENTITY";
        return false;
    }
    if (!IsSupportedPaymasterEndpoint(descriptor.p2p_endpoint, allow_local_endpoint)) {
        error = "PAYMASTER_UNROUTABLE_ENDPOINT";
        return false;
    }
    if (descriptor.offer_id.IsNull() || descriptor.policy_hash.IsNull() ||
        !descriptor.sponsor_authorization_key.IsFullyValid() ||
        !IsValidPaymasterDisplayName(descriptor.sponsor_display_name) ||
        descriptor.authorization_scheme != SPONSOR_AUTHORIZATION_SCHEME_SCHNORR_V1) {
        error = "PAYMASTER_INVALID_RESTRICTED_DESCRIPTOR";
        return false;
    }
    if (descriptor.expires_at <= now ||
        TimeDeltaExceeds(descriptor.expires_at, now, ANNOUNCEMENT_TTL_SECONDS)) {
        error = "PAYMASTER_INVALID_DESCRIPTOR_TIME";
        return false;
    }
    if (descriptor.admission_sequence == 0 || descriptor.min_confirmations == 0 ||
        descriptor.minimum_liquidity_proof.size() != REQUIRED_ADMISSION_SLOTS) {
        error = "PAYMASTER_INVALID_ADMISSION_SLOT";
        return false;
    }
    std::set<COutPoint> outpoints;
    for (const AdmissionSlotProof& slot : descriptor.minimum_liquidity_proof) {
        if (slot.dgb_outpoint.IsNull() || slot.dgb_value.value < MIN_ADMISSION_DGB_SATOSHIS ||
            slot.reference_block.IsNull() || slot.expires_at < descriptor.expires_at ||
            slot.dgb_control_signature.size() != 64 ||
            !outpoints.insert(slot.dgb_outpoint).second) {
            error = "PAYMASTER_INVALID_ADMISSION_SLOT";
            return false;
        }
    }
    if (descriptor.provider_identity_signature.size() != 64 ||
        !provider_identity_key.VerifySchnorr(GetRestrictedDescriptorSignatureHash(descriptor),
                                             descriptor.provider_identity_signature)) {
        error = "PAYMASTER_INVALID_DESCRIPTOR_SIGNATURE";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateSponsorshipCapability(const SponsorshipCapability& capability,
                                   const RestrictedServiceDescriptor& descriptor,
                                   const CScript& expected_recipient_script,
                                   DDCents expected_amount,
                                   const uint256& expected_payment_request_nonce,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   std::string& error)
{
    if (capability.version != SponsorshipCapability::CURRENT_VERSION ||
        capability.genesis_hash != expected_genesis ||
        capability.genesis_hash != descriptor.genesis_hash) {
        error = "PAYMASTER_WRONG_PROTOCOL_OR_CHAIN";
        return false;
    }
    if (capability.provider_id != descriptor.provider_id ||
        capability.offer_id != descriptor.offer_id ||
        capability.policy_hash != descriptor.policy_hash ||
        capability.recipient_script != expected_recipient_script ||
        !(capability.amount == expected_amount) ||
        capability.payment_request_nonce.IsNull() ||
        capability.payment_request_nonce != expected_payment_request_nonce) {
        error = "PAYMASTER_CAPABILITY_BINDING_MISMATCH";
        return false;
    }
    if (capability.amount.value < 100 || capability.amount.value > MAX_DD_OUTPUT_CENTS ||
        capability.expires_at <= now || capability.expires_at > descriptor.expires_at) {
        error = "PAYMASTER_INVALID_CAPABILITY_TIME_OR_AMOUNT";
        return false;
    }
    if (capability.sponsor_signature.size() != 64 ||
        !descriptor.sponsor_authorization_key.VerifySchnorr(
            GetSponsorshipCapabilitySignatureHash(capability), capability.sponsor_signature)) {
        error = "PAYMASTER_INVALID_CAPABILITY_SIGNATURE";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateSponsorshipAuthorizationRecord(const SponsorshipAuthorizationRecord& record,
                                            std::string& error)
{
    if (record.version != SponsorshipAuthorizationRecord::CURRENT_VERSION ||
        record.capability_hash.IsNull() || record.payment_binding_hash.IsNull() ||
        record.reservation_id.IsNull() || record.reserved_at <= 0 ||
        record.expires_at <= record.reserved_at) {
        error = "PAYMASTER_INVALID_SPONSORSHIP_RECORD";
        return false;
    }
    if ((record.state != SponsorshipAuthorizationState::RESERVED &&
         record.state != SponsorshipAuthorizationState::CONSUMED) ||
        (record.state == SponsorshipAuthorizationState::RESERVED && record.consumed_at != 0) ||
        (record.state == SponsorshipAuthorizationState::CONSUMED &&
         (record.consumed_at < record.reserved_at || record.consumed_at > record.expires_at))) {
        error = "PAYMASTER_INVALID_SPONSORSHIP_STATE";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateSponsorshipBinding(FundingModel funding_model,
                                SponsorshipScope scope,
                                uint32_t fee_rate_bps,
                                DDCents service_fee,
                                const uint256& authorization_hash,
                                std::string& error, bool merchant_voucher)
{
    if ((funding_model != FundingModel::USER_PAID && funding_model != FundingModel::SPONSORED) ||
        (scope != SponsorshipScope::PUBLIC && scope != SponsorshipScope::RESTRICTED)) {
        error = "PAYMASTER_INVALID_FUNDING_MODEL_OR_SCOPE";
        return false;
    }
    if (funding_model == FundingModel::USER_PAID) {
        if (scope != SponsorshipScope::PUBLIC || authorization_hash.IsNull() == merchant_voucher) {
            error = "PAYMASTER_INVALID_USER_PAID_SCOPE";
            return false;
        }
    } else {
        if (fee_rate_bps != 0 || service_fee.value != 0) {
            error = "PAYMASTER_SPONSORED_FEE";
            return false;
        }
        if ((scope == SponsorshipScope::PUBLIC && (merchant_voucher || !authorization_hash.IsNull())) ||
            (scope == SponsorshipScope::RESTRICTED && authorization_hash.IsNull())) {
            error = "PAYMASTER_INVALID_SPONSORSHIP_AUTHORIZATION";
            return false;
        }
    }
    error.clear();
    return true;
}

} // namespace DigiDollar::Paymaster
