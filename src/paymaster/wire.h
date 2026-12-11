// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Canonical wire envelopes, message bounds, and transport validation. */

#ifndef DIGIBYTE_PAYMASTER_WIRE_H
#define DIGIBYTE_PAYMASTER_WIRE_H

#include <paymaster/protocol.h>
#include <paymaster/sponsorship.h>
#include <pubkey.h>
#include <serialize.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace DigiDollar::Paymaster {

static constexpr size_t MAX_DIRECT_MESSAGE_BYTES{1024 * 1024};
static constexpr size_t MAX_DIRECT_PSBT_BYTES{900 * 1024};
static constexpr size_t MAX_CAPACITY_DGB_INPUTS{64};
static constexpr int64_t MAX_DIRECT_MESSAGE_TTL_SECONDS{60};

constexpr bool DirectVersionMatchesSigningOrder(uint16_t version, CollaborativeSigningOrder order)
{
    switch (order) {
    case CollaborativeSigningOrder::USER_FIRST: return IsSupportedDirectProtocolVersion(version);
    case CollaborativeSigningOrder::PROVIDER_FIRST: return version == PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION;
    }
    return false;
}

/** Callers using a persisted request check the corresponding intent and
 * signed response against this mode before they reuse that request. */
constexpr CollaborativeSigningOrder SigningOrderForDirectVersion(uint16_t version)
{
    return version == PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION || version == PROVIDER_FIRST_BATCH_DIRECT_VERSION ||
           IsMerchantVoucherDirectProtocolVersion(version) || version == SPONSORED_BATCH_DIRECT_PROTOCOL_VERSION
        ? CollaborativeSigningOrder::PROVIDER_FIRST : CollaborativeSigningOrder::USER_FIRST;
}

constexpr uint16_t ProviderFirstQuoteVersion(const PaymentIntent& intent)
{
    if (intent.BaseVersion() == PaymentIntent::USER_FIRST_BATCH_VERSION) return USER_FIRST_BATCH_DIRECT_VERSION;
    if (intent.BaseVersion() == PaymentIntent::PROVIDER_FIRST_BATCH_VERSION) return PROVIDER_FIRST_BATCH_DIRECT_VERSION;
    if (intent.BaseVersion() == PaymentIntent::MERCHANT_INVOICE_BATCH_VERSION) return MERCHANT_INVOICE_BATCH_DIRECT_VERSION;
    if (intent.BaseVersion() == PaymentIntent::MERCHANT_BATCH_VERSION) return MERCHANT_BATCH_DIRECT_PROTOCOL_VERSION;
    if (intent.BaseVersion() == PaymentIntent::SPONSORED_BATCH_VERSION) return SPONSORED_BATCH_DIRECT_PROTOCOL_VERSION;
    return intent.BaseVersion() == PaymentIntent::MERCHANT_VOUCHER_VERSION
        ? MERCHANT_VOUCHER_DIRECT_PROTOCOL_VERSION : PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION;
}

bool IsSponsoredBatchQuoteRequest(Span<const unsigned char> request);

constexpr bool QuoteVersionMatchesSigningOrder(uint16_t version, const PaymentIntent& intent,
                                               CollaborativeSigningOrder order)
{
    if (intent.IsCanonicalBatch()) return PaymentIntentMatchesSigningOrder(intent, order) && version == ProviderFirstQuoteVersion(intent);
    return order == CollaborativeSigningOrder::PROVIDER_FIRST ? version == ProviderFirstQuoteVersion(intent)
                                                              : DirectVersionMatchesSigningOrder(version, order);
}

/** No payment identifiers, recipient, amount or inputs are disclosed during
 * channel authentication. The session id comes from the local BIP324 cipher,
 * never from a peer's asserted view of the transport. */
struct ChannelChallenge {
    static constexpr uint16_t USER_FIRST_VERSION{1};
    static constexpr uint16_t PROVIDER_FIRST_VERSION{2};
    uint16_t version{USER_FIRST_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    uint256 transport_session_id;
    uint256 nonce;

    SERIALIZE_METHODS(ChannelChallenge, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id,
                  obj.transport_session_id, obj.nonce);
    }
};

struct ChannelProof {
    ChannelChallenge challenge;
    XOnlyPubKey identity_key;
    std::array<unsigned char, 64> signature{};

    SERIALIZE_METHODS(ChannelProof, obj)
    {
        READWRITE(obj.challenge, obj.identity_key, obj.signature);
    }
};

uint256 GetChannelAuthHash(const ChannelChallenge& challenge);
bool ValidateChannelChallenge(const ChannelChallenge& challenge,
                              const uint256& genesis_hash,
                              const uint256& transport_session_id);
bool ValidateChannelProof(const ChannelProof& proof,
                          const ChannelChallenge& expected);

struct CapacityControlProof {
    uint256 reference_block;
    int64_t expires_at{0};
    std::vector<unsigned char> signature;

    SERIALIZE_METHODS(CapacityControlProof, obj)
    {
        READWRITE(obj.reference_block, obj.expires_at, Using<BoundedVectorFormatter<64>>(obj.signature));
    }
};

struct CapacityDGBInput {
    VerifiedDGBInput input;
    CapacityControlProof control_proof;

    SERIALIZE_METHODS(CapacityDGBInput, obj) { READWRITE(obj.input, obj.control_proof); }
};

struct CapacityDDCarrier {
    VerifiedDDCarrier carrier;
    CapacityControlProof control_proof;

    SERIALIZE_METHODS(CapacityDDCarrier, obj) { READWRITE(obj.carrier, obj.control_proof); }
};

struct PaymasterLiquiditySlot {
    std::optional<CapacityDDCarrier> carrier;
    std::vector<CapacityDGBInput> dgb_inputs;

    SERIALIZE_METHODS(PaymasterLiquiditySlot, obj)
    {
        READWRITE(Using<OptionalFieldFormatter<CapacityDDCarrier>>(obj.carrier),
                  Using<BoundedVectorFormatter<MAX_CAPACITY_DGB_INPUTS>>(obj.dgb_inputs));
    }
};

struct PaymasterCapacityRequest {
    uint16_t version{PROTOCOL_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    std::string request_id;
    uint256 session_id;
    uint256 client_nonce;
    /** Null provider/session/request bindings make the default request
     * non-executable. Keep the pre-capacity persistent shape serializable;
     * unknown bytes received from disk or the wire are still rejected by the
     * enum formatter. */
    FundingModel funding_model{FundingModel::USER_PAID};
    bool requires_carrier{false};
    uint16_t requested_slots{1};
    int64_t created_at{0};
    int64_t expires_at{0};

    SERIALIZE_METHODS(PaymasterCapacityRequest, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH),
                  obj.session_id, obj.client_nonce,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FundingModel::SPONSORED)>>(obj.funding_model),
                  obj.requires_carrier, obj.requested_slots,
                  obj.created_at, obj.expires_at);
    }
};

struct PaymasterCapacityProof {
    uint16_t version{PROTOCOL_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    std::string request_id;
    uint256 session_id;
    uint256 client_nonce;
    FundingModel funding_model{static_cast<FundingModel>(0xff)};
    bool requires_carrier{false};
    uint256 snapshot_id;
    int64_t created_at{0};
    int64_t expires_at{0};
    std::vector<PaymasterLiquiditySlot> liquidity_slots;
    std::vector<unsigned char> identity_signature;

    SERIALIZE_METHODS(PaymasterCapacityProof, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH),
                  obj.session_id, obj.client_nonce,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FundingModel::SPONSORED)>>(obj.funding_model),
                  obj.requires_carrier, obj.snapshot_id,
                  obj.created_at, obj.expires_at, Using<BoundedVectorFormatter<1>>(obj.liquidity_slots),
                  Using<BoundedVectorFormatter<64>>(obj.identity_signature));
    }
};

/** Chain-dependent validation hooks for a capacity snapshot. The caller must
 * evaluate all callbacks against one coherent active-chain view.
 *
 * validate_reference_block must reject a block that is unknown, outside the
 * active chain, or older than the caller's freshness policy.
 *
 * validate_dgb_input must reject a chain- or mempool-spent or coinbase
 * outpoint, a creating transaction/output/value mismatch, an input below the
 * local confirmation policy, or a non-P2TR output. It returns the x-only key
 * from the actual chainstate output.
 *
 * validate_dd_carrier applies the same rules and must additionally derive the
 * DigiDollar amount from the creating transaction rather than trusting the
 * advertised value. It likewise returns the actual P2TR output key.
 */
struct CapacityChainstateCallbacks {
    std::function<bool(const uint256& reference_block, std::string& error)> validate_reference_block;
    std::function<bool(const VerifiedDGBInput& input, XOnlyPubKey& output_key,
                       std::string& error)>
        validate_dgb_input;
    std::function<bool(const VerifiedDDCarrier& carrier, XOnlyPubKey& output_key,
                       std::string& error)>
        validate_dd_carrier;
};

struct PaymasterQuoteRequest {
    uint16_t version{PROTOCOL_VERSION};
    PaymentIntent intent;
    std::optional<RestrictedServiceDescriptor> restricted_descriptor;
    std::optional<SponsorshipCapability> restricted_capability;
    uint256 invoice_commitment;
    std::optional<MerchantVoucher> merchant_voucher;

    void RedactSponsorshipAuthority()
    {
        restricted_descriptor.reset();
        restricted_capability.reset();
        merchant_voucher.reset();
    }

    SERIALIZE_METHODS(PaymasterQuoteRequest, obj)
    {
        READWRITE(obj.version, obj.intent,
                  Using<OptionalFieldFormatter<RestrictedServiceDescriptor>>(obj.restricted_descriptor),
                  Using<OptionalFieldFormatter<SponsorshipCapability>>(obj.restricted_capability));
        if (IsMerchantVoucherDirectProtocolVersion(obj.version)) {
            READWRITE(obj.invoice_commitment, Using<OptionalFieldFormatter<MerchantVoucher>>(obj.merchant_voucher));
        } else {
            SER_READ(obj, obj.invoice_commitment.SetNull());
            SER_READ(obj, obj.merchant_voucher.reset());
        }
    }
};

struct PaymasterQuoteResponse {
    uint16_t version{PROTOCOL_VERSION};
    std::string request_id;
    uint256 session_id;
    PaymasterQuote quote;

    SERIALIZE_METHODS(PaymasterQuoteResponse, obj)
    {
        READWRITE(obj.version, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id, obj.quote);
    }
};

struct PaymasterSubmit {
    uint16_t version{PROTOCOL_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    std::string request_id;
    uint256 session_id;
    uint256 quote_id;
    uint256 commit_key;
    uint256 template_commitment;
    std::vector<unsigned char> user_psbt;

    SERIALIZE_METHODS(PaymasterSubmit, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH),
                  obj.session_id, obj.quote_id, obj.commit_key,
                  obj.template_commitment, Using<BoundedVectorFormatter<MAX_DIRECT_PSBT_BYTES>>(obj.user_psbt));
    }
};

struct PaymasterResultMessage {
    uint16_t version{PROTOCOL_VERSION};
    std::string request_id;
    uint256 session_id;
    PaymasterResult result;

    SERIALIZE_METHODS(PaymasterResultMessage, obj)
    {
        READWRITE(obj.version, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id, obj.result);
    }
};

enum class ProviderFirstAction : uint8_t { APPROVE, CANCEL };

/** Approval or cancellation for one provider-first quote. Proofs use BIP86 output keys
 * and a protocol digest. They contain no transaction witness. */
struct ProviderFirstSignatureRequest {
    uint16_t version{PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    std::string request_id;
    uint256 session_id;
    uint256 quote_id;
    uint256 commit_key;
    uint256 quote_hash;
    uint256 client_manifest_id;
    ProviderFirstAction action{ProviderFirstAction::APPROVE};
    std::vector<UserInputControlProof> input_approvals;

    SERIALIZE_METHODS(ProviderFirstSignatureRequest, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id,
                  LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH),
                  obj.session_id, obj.quote_id, obj.commit_key,
                  obj.quote_hash, obj.client_manifest_id,
                  Using<EnumByteFormatter<static_cast<uint8_t>(ProviderFirstAction::CANCEL)>>(obj.action),
                  Using<BoundedVectorFormatter<MAX_PAYMENT_INTENT_INPUTS>>(obj.input_approvals));
    }
};

/** Provider-only witness artifact. The sender must durably record these exact
 * bytes and retain authority over its inputs before the response can leave
 * the wallet. */
struct ProviderFirstSignatureResponse {
    uint16_t version{PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    std::string request_id;
    uint256 session_id;
    uint256 authorization_id;
    int64_t signed_at{0};
    std::vector<unsigned char> provider_psbt;
    std::array<unsigned char, 64> identity_signature{};

    SERIALIZE_METHODS(ProviderFirstSignatureResponse, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id,
                  LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH),
                  obj.session_id, obj.authorization_id, obj.signed_at,
                  Using<BoundedVectorFormatter<MAX_DIRECT_PSBT_BYTES>>(obj.provider_psbt),
                  obj.identity_signature);
    }
};

/** Provider witnesses for the replacement authorized by the client. A wallet
 * must retain the exact approved variant and reserve the highest live fee
 * before any such response can leave the provider. */
struct PaymasterFeeReplacementResponse {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    uint256 genesis_hash;
    PaymasterId provider_id;
    uint256 session_id;
    uint256 approval_id;
    int64_t signed_at{0};
    std::vector<unsigned char> provider_psbt;
    std::array<unsigned char, 64> identity_signature{};

    SERIALIZE_METHODS(PaymasterFeeReplacementResponse, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, obj.provider_id, obj.session_id,
                  obj.approval_id, obj.signed_at,
                  Using<BoundedVectorFormatter<MAX_DIRECT_PSBT_BYTES>>(obj.provider_psbt), obj.identity_signature);
    }
};

uint256 GetPaymasterFeeReplacementResponseHash(const PaymasterFeeReplacementResponse& response);
bool ValidatePaymasterFeeReplacementResponse(const PaymasterFeeReplacementResponse& response,
    const PaymasterFeeReplacementApproval& approval, const PaymentIntent& intent, const PaymasterQuote& quote,
    const CollaborativePSBTTemplate& original, const XOnlyPubKey& provider_identity,
    int64_t now, PartiallySignedTransaction& signed_psbt, std::string& error,
    CollaborativePSBTTemplate* replacement = nullptr);

/** Durable original-order variant. A client can retain the approval before
 * receiving the provider witnesses, then retain a final before publication. */
struct PaymasterFeeReplacementVariant {
    PaymasterFeeReplacementApproval approval;
    std::optional<PaymasterFeeReplacementResponse> response;
    std::vector<unsigned char> final_transaction;

    SERIALIZE_METHODS(PaymasterFeeReplacementVariant, obj)
    {
        READWRITE(obj.approval, Using<OptionalFieldFormatter<PaymasterFeeReplacementResponse>>(obj.response),
                  Using<BoundedVectorFormatter<MAX_DIRECT_MESSAGE_BYTES>>(obj.final_transaction));
    }
};

struct PaymasterFeeReplacementHistory {
    static constexpr uint16_t CURRENT_VERSION{1};
    static constexpr size_t MAX_VARIANTS{16};

    uint16_t version{CURRENT_VERSION};
    uint256 commit_key;
    std::vector<PaymasterFeeReplacementVariant> variants;

    SERIALIZE_METHODS(PaymasterFeeReplacementHistory, obj)
    {
        READWRITE(obj.version, obj.commit_key, Using<BoundedVectorFormatter<MAX_VARIANTS>>(obj.variants));
    }
};

/** Rebuild the ordered variants from the original authenticated quote and
 * compare all retained evidence, including any exact final transaction. */
bool ValidatePaymasterFeeReplacementHistory(const PaymasterFeeReplacementHistory& history,
    const PaymentIntent& intent, const PaymasterQuote& quote, const CollaborativePSBTTemplate& original,
    const XOnlyPubKey& provider_identity, int64_t now, std::vector<uint256>& txids, std::string& error);

uint256 GetProviderFirstInputApprovalHash(const ProviderFirstSignatureRequest& request,
                                         const COutPoint& outpoint);
uint256 GetProviderFirstAuthorizationId(const ProviderFirstSignatureRequest& request);
uint256 GetProviderFirstResponseSignatureHash(const ProviderFirstSignatureResponse& response);

bool ValidateProviderFirstSignatureRequestEnvelope(const ProviderFirstSignatureRequest& request,
                                                   const uint256& expected_genesis);
bool ValidateProviderFirstSignatureResponseEnvelope(const ProviderFirstSignatureResponse& response,
                                                    const uint256& expected_genesis,
                                                    int64_t now);

/** Validate fresh approval against an already authenticated quote and the
 * trusted prevout keys in intent order. Use the store's exact replay path
 * for a response that has already been authorized and durably recorded. */
bool ValidateProviderFirstSignatureRequest(const ProviderFirstSignatureRequest& request,
                                           const PaymentIntent& intent,
                                           const PaymasterQuote& quote,
                                           const std::vector<XOnlyPubKey>& user_output_keys,
                                           int64_t now, std::string& error);

/** Validate identity, request binding and the provider-only PSBT stage.
 * The caller supplies the previously validated quote, request and template. */
bool ValidateProviderFirstSignatureResponse(const ProviderFirstSignatureResponse& response,
                                            const ProviderFirstSignatureRequest& request,
                                            const PaymentIntent& intent,
                                            const PaymasterQuote& quote,
                                            const XOnlyPubKey& provider_identity_key,
                                            const CollaborativePSBTTemplate& trusted_template,
                                            int64_t now, std::string& error);

/** Recheck a retained response against its authenticated quote. Settlement
 * uses the signed transaction template even when the approval is unavailable. */
bool ValidateProviderFirstSignatureArtifact(const ProviderFirstSignatureResponse& response,
                                            const PaymentIntent& intent,
                                            const PaymasterQuote& quote,
                                            const XOnlyPubKey& provider_identity_key,
                                            const CollaborativePSBTTemplate& trusted_template,
                                            int64_t now, std::string& error);

bool ValidateCapacityRequestEnvelope(const PaymasterCapacityRequest& request,
                                     const uint256& expected_genesis,
                                     int64_t now,
                                     std::string& error);
bool ValidateCapacityRequestEnvelope(const PaymasterCapacityRequest& request,
                                     const uint256& expected_genesis,
                                     int64_t now,
                                     CollaborativeSigningOrder order,
                                     std::string& error);
bool ValidateCapacityProofEnvelope(const PaymasterCapacityProof& proof,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   std::string& error);
bool ValidateCapacityProofEnvelope(const PaymasterCapacityProof& proof,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   CollaborativeSigningOrder order,
                                   std::string& error);
bool ValidateCapacityProofEnvelope(const PaymasterCapacityProof& proof,
                                   const PaymasterCapacityRequest& request,
                                   int64_t now,
                                   std::string& error);
bool ValidateCapacityProofEnvelope(const PaymasterCapacityProof& proof,
                                   const PaymasterCapacityRequest& request,
                                   int64_t now,
                                   CollaborativeSigningOrder order,
                                   std::string& error);
/** Perform complete client-side capacity validation after the cheap network
 * envelope check. This verifies request/chain/nonce/TTL binding, the provider
 * identity signature, every BIP86 control proof, and chain-dependent input
 * facts through callbacks supplied by the node integration layer. */
bool ValidateCapacityProof(const PaymasterCapacityProof& proof,
                           const PaymasterCapacityRequest& request,
                           const uint256& expected_genesis,
                           const XOnlyPubKey& provider_identity_key,
                           const CapacityChainstateCallbacks& chainstate,
                           int64_t now,
                           std::string& error);
bool ValidateQuoteRequestEnvelope(const PaymasterQuoteRequest& request,
                                  const uint256& expected_genesis,
                                  int64_t now,
                                  std::string& error);
bool ValidateQuoteRequestEnvelope(const PaymasterQuoteRequest& request,
                                  const uint256& expected_genesis,
                                  int64_t now,
                                  CollaborativeSigningOrder order,
                                  std::string& error);
/** Validate the canonical secret-free form retained in a wallet. Restricted
 * descriptor and capability fields must have been removed; their binding is
 * retained by intent.sponsorship_authorization_hash. */
bool ValidateRedactedQuoteRequestEnvelope(const PaymasterQuoteRequest& request,
                                          const uint256& expected_genesis,
                                          int64_t now,
                                          std::string& error);
bool ValidateRedactedQuoteRequestEnvelope(const PaymasterQuoteRequest& request,
                                          const uint256& expected_genesis,
                                          int64_t now,
                                          CollaborativeSigningOrder order,
                                          std::string& error);
bool ValidateQuoteResponseEnvelope(const PaymasterQuoteResponse& response,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   std::string& error);
bool ValidateQuoteResponseEnvelope(const PaymasterQuoteResponse& response,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   CollaborativeSigningOrder order,
                                   std::string& error);

/** Check the voucher authority behind an exact quote. The quote signature and
 * transaction template are verified by the ordinary quote validation. */
bool ValidateMerchantVoucherForQuote(const PaymasterQuoteRequest& request,
                                    const PaymasterQuote& quote,
                                    const XOnlyPubKey& provider_identity_key,
                                    int64_t now, std::string& error);
bool ValidateMerchantVoucherAuthorization(const PaymasterQuoteRequest& request,
                                          const XOnlyPubKey& provider_identity_key, DGBSatoshis network_fee,
                                          DDCents service_fee, int64_t now, std::string& error);
bool ValidateSubmitEnvelope(const PaymasterSubmit& submit,
                            const uint256& expected_genesis,
                            std::string& error);
bool ValidateResultMessageEnvelope(const PaymasterResultMessage& message,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   std::string& error);

uint256 GetCapacityControlHash(const PaymasterCapacityProof& proof,
                               const COutPoint& outpoint,
                               int64_t expires_at);
uint256 GetCapacityProofSignatureHash(const PaymasterCapacityProof& proof);
/** Bind the actual provider/outpoint/value resources while deliberately
 * excluding snapshot_id and timestamps. This detects one provider promising
 * the same live slot to conflicting local sessions under different proof ids. */
uint256 GetCapacityResourceCommitment(const PaymasterCapacityProof& proof);

} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_WIRE_H
