// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Payment-specific sponsorship and single-use authorization. */

#ifndef DIGIBYTE_PAYMASTER_SPONSORSHIP_H
#define DIGIBYTE_PAYMASTER_SPONSORSHIP_H

#include <digidollar/paymentquery.h>
#include <netaddress.h>
#include <paymaster/directory.h>
#include <paymaster/types.h>
#include <pubkey.h>
#include <script/script.h>
#include <serialize.h>
#include <span.h>
#include <uint256.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace DigiDollar::Paymaster {

static constexpr uint16_t SPONSOR_AUTHORIZATION_SCHEME_SCHNORR_V1{1};

/** A provider-approved, non-gossiped endpoint and restricted offer. */
struct RestrictedServiceDescriptor {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    CService p2p_endpoint;
    uint256 offer_id;
    uint256 policy_hash;
    XOnlyPubKey sponsor_authorization_key;
    std::string sponsor_display_name;
    uint16_t authorization_scheme{SPONSOR_AUTHORIZATION_SCHEME_SCHNORR_V1};
    int64_t expires_at{0};
    uint64_t admission_sequence{0};
    uint16_t min_confirmations{1};
    std::vector<AdmissionSlotProof> minimum_liquidity_proof;
    std::vector<unsigned char> provider_identity_signature;

    SERIALIZE_METHODS(RestrictedServiceDescriptor, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id,
                  WithParams(CNetAddr::V2, obj.p2p_endpoint), obj.offer_id,
                  obj.policy_hash, obj.sponsor_authorization_key,
                  LIMITED_STRING(obj.sponsor_display_name, MAX_PAYMASTER_DISPLAY_NAME_BYTES), obj.authorization_scheme,
                  obj.expires_at, obj.admission_sequence,
                  obj.min_confirmations,
                  // Same wire bytes; counts are rejected before element
                  // allocation like the public announcement proofs.
                  Using<BoundedVectorFormatter<REQUIRED_ADMISSION_SLOTS>>(obj.minimum_liquidity_proof),
                  Using<BoundedVectorFormatter<64>>(obj.provider_identity_signature));
    }
};

/** The payment-specific secret supplied only over the authenticated direct session. */
struct SponsorshipCapability {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    uint256 offer_id;
    uint256 policy_hash;
    CScript recipient_script;
    DDCents amount;
    uint256 payment_request_nonce;
    int64_t expires_at{0};
    std::vector<unsigned char> sponsor_signature;

    SERIALIZE_METHODS(SponsorshipCapability, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id, obj.offer_id,
                  obj.policy_hash, obj.recipient_script, obj.amount,
                  obj.payment_request_nonce, obj.expires_at,
                  Using<BoundedVectorFormatter<64>>(obj.sponsor_signature));
    }
};

enum class MerchantVoucherPurpose : uint8_t {
    INVOICE = 1,
};

/** A provider-issued single-use authorization for one merchant invoice.
 * The voucher is a secret sent only to the client and the named provider. */
struct MerchantVoucher {
    static constexpr uint16_t CURRENT_VERSION{1};
    static constexpr uint16_t DISCOUNTED_TARIFF_VERSION{2};
    static constexpr uint16_t SPONSORED_BATCH_VERSION{3};
    static constexpr uint16_t CANONICAL_BATCH_VERSION{4};
    static constexpr size_t MAX_SERIALIZED_SIZE{512};

    uint16_t version{CURRENT_VERSION};
    MerchantVoucherPurpose purpose{MerchantVoucherPurpose::INVOICE};
    uint256 genesis_hash;
    PaymasterId provider_id;
    uint256 nonce;
    uint256 invoice_commitment;
    CScript recipient_script;
    DDCents amount;
    FundingModel funding_model{FundingModel::SPONSORED};
    DGBSatoshis maximum_network_fee;
    DDCents maximum_service_fee;
    /** Discount tariff in v2/v4, ordered batch commitment in v3. */
    uint256 terms_commitment;
    uint256 batch_commitment;

    bool IsBatch() const { return version == SPONSORED_BATCH_VERSION || version == CANONICAL_BATCH_VERSION; }
    bool IsDiscounted() const
    {
        return version == DISCOUNTED_TARIFF_VERSION || (version == CANONICAL_BATCH_VERSION && funding_model == FundingModel::USER_PAID);
    }
    int64_t issued_at{0};
    int64_t expires_at{0};
    std::vector<unsigned char> issuer_signature;

    SERIALIZE_METHODS(MerchantVoucher, obj)
    {
        READWRITE(obj.version,
                  Using<EnumByteFormatter<static_cast<uint8_t>(MerchantVoucherPurpose::INVOICE)>>(obj.purpose),
                  obj.genesis_hash, obj.provider_id, obj.nonce, obj.invoice_commitment,
                  Using<BoundedVectorFormatter<34>>(obj.recipient_script), obj.amount,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FundingModel::SPONSORED)>>(obj.funding_model),
                  obj.maximum_network_fee, obj.maximum_service_fee, obj.terms_commitment);
        if (obj.version == CANONICAL_BATCH_VERSION) {
            READWRITE(obj.batch_commitment);
        } else {
            SER_READ(obj, obj.batch_commitment.SetNull());
        }
        READWRITE(obj.issued_at, obj.expires_at, Using<BoundedVectorFormatter<64>>(obj.issuer_signature));
    }
};

enum class SponsorshipAuthorizationState : uint8_t {
    RESERVED,
    CONSUMED,
};

/** Durable replay protection. The secret capability is deliberately absent. */
struct SponsorshipAuthorizationRecord {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    SponsorshipAuthorizationState state{SponsorshipAuthorizationState::RESERVED};
    uint256 capability_hash;
    uint256 payment_binding_hash;
    uint256 reservation_id;
    int64_t reserved_at{0};
    int64_t expires_at{0};
    int64_t consumed_at{0};

    SERIALIZE_METHODS(SponsorshipAuthorizationRecord, obj)
    {
        READWRITE(obj.version,
                  Using<EnumByteFormatter<static_cast<uint8_t>(SponsorshipAuthorizationState::CONSUMED)>>(obj.state),
                  obj.capability_hash, obj.payment_binding_hash,
                  obj.reservation_id, obj.reserved_at, obj.expires_at,
                  obj.consumed_at);
    }
};

uint256 GetRestrictedDescriptorSignatureHash(const RestrictedServiceDescriptor& descriptor);
uint256 GetSponsorshipCapabilitySignatureHash(const SponsorshipCapability& capability);
uint256 GetSponsorshipCapabilityHash(const SponsorshipCapability& capability);
uint256 GetMerchantVoucherSignatureHash(const MerchantVoucher& voucher);
uint256 GetMerchantBatchCommitment(const std::vector<PaymentBatchRecipient>& recipients);
/** Reissuing other terms with the same provider-scoped nonce cannot create a
 * second redemption. Never use a signature or mutable offer as its identity. */
uint256 GetMerchantVoucherRedemptionKey(const MerchantVoucher& voucher);
/** Version 2 halves the reference rate, rounded down to whole tenths of a percentage point. */
constexpr uint32_t DiscountedMerchantRate(uint32_t reference_rate_bps) { return reference_rate_bps / 20 * 10; }
struct MerchantTariffPrice {
    DDCents service_fee;
    DDCents discount;
    DDCents total;
};
std::optional<MerchantTariffPrice> PriceMerchantTariff(DDCents amount, uint32_t reference_rate_bps, DDCents policy_fee_cap);
uint256 GetMerchantTariffId(const uint256& policy_hash, const uint256& offer_id, uint32_t discounted_rate_bps);

/** Local request metadata. A public URI carries a voucher commitment. The
 * signed redeemable bytes travel separately from the payment request. */
struct DigiDollarInvoiceURI {
    static constexpr size_t MAX_BYTES{MAX_PAYMENT_LINK_BYTES};

    std::string address;
    std::optional<DDCents> amount;
    std::string label;
    std::string message;
    PaymasterId sponsor;
    uint256 invoice_commitment;
    uint256 voucher_commitment;
    uint256 batch_commitment;
    bool requires_sponsorship{false};
};
/** Use the application's existing DigiDollar address decoder for network checks. */
using InvoiceAddressValidator = std::function<bool(const std::string&)>;
std::optional<DigiDollarInvoiceURI> ParseDigiDollarInvoiceURI(
    std::string_view uri, const InvoiceAddressValidator& valid_address, std::string& error, bool allow_batch = false);
std::optional<std::string> FormatDigiDollarInvoiceURI(
    const DigiDollarInvoiceURI& invoice, const InvoiceAddressValidator& valid_address, std::string& error);
bool ValidateMerchantVoucherReference(const MerchantVoucher& voucher, const DigiDollarInvoiceURI& invoice,
                                      const CScript& recipient_script, std::string& error);
bool MerchantVoucherMatchesInvoiceURI(const MerchantVoucher& voucher, const DigiDollarInvoiceURI& invoice,
                                      const CScript& recipient_script, const XOnlyPubKey& provider_identity_key,
                                      const uint256& expected_genesis, int64_t now, std::string& error);
bool DecodeMerchantVoucher(Span<const unsigned char> bytes, MerchantVoucher& voucher, std::string& error);
bool ValidateMerchantVoucherTerms(const MerchantVoucher& voucher, const uint256& expected_genesis,
                                  const PaymasterId& provider_id, const uint256& invoice_commitment,
                                  const CScript& recipient_script, DDCents amount, FundingModel funding_model,
                                  int64_t now, std::string& error);
bool ValidateMerchantVoucher(const MerchantVoucher& voucher, const XOnlyPubKey& provider_identity_key,
                             const uint256& expected_genesis, const uint256& invoice_commitment,
                             const CScript& recipient_script, DDCents amount, FundingModel funding_model,
                             DGBSatoshis network_fee, DDCents service_fee, int64_t now, std::string& error);
bool ValidateMerchantBatchVoucherTerms(const MerchantVoucher& voucher, const uint256& expected_genesis,
                                       const PaymasterId& provider_id, const uint256& invoice_commitment,
                                       const uint256& batch_commitment, DDCents amount, int64_t now, std::string& error);
bool ValidateMerchantBatchVoucher(const MerchantVoucher& voucher, const XOnlyPubKey& provider_identity_key,
                                  const uint256& expected_genesis, const uint256& invoice_commitment,
                                  const uint256& batch_commitment, DDCents amount,
                                  DGBSatoshis network_fee, int64_t now, std::string& error, DDCents service_fee = DDCents{0});

bool ValidateRestrictedServiceDescriptor(const RestrictedServiceDescriptor& descriptor,
                                         const XOnlyPubKey& provider_identity_key,
                                         const uint256& expected_genesis,
                                         int64_t now,
                                         std::string& error,
                                         bool allow_local_endpoint = false);
bool ValidateSponsorshipCapability(const SponsorshipCapability& capability,
                                   const RestrictedServiceDescriptor& descriptor,
                                   const CScript& expected_recipient_script,
                                   DDCents expected_amount,
                                   const uint256& expected_payment_request_nonce,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   std::string& error);
bool ValidateSponsorshipAuthorizationRecord(const SponsorshipAuthorizationRecord& record,
                                            std::string& error);

/** Validate the scope and authorization-hash rules shared by intents and quotes. */
bool ValidateSponsorshipBinding(FundingModel funding_model,
                                SponsorshipScope scope,
                                uint32_t fee_rate_bps,
                                DDCents service_fee,
                                const uint256& authorization_hash,
                                std::string& error, bool merchant_voucher = false);

} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_SPONSORSHIP_H
