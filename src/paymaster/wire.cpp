// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Cheap, bounded validation of Paymaster messages at the network boundary.
 * Envelope checks intentionally precede chainstate and signature work so a
 * remote peer cannot force expensive processing with oversized, stale, or
 * structurally impossible messages.
 */

#include <paymaster/wire.h>

#include <crypto/common.h>
#include <hash.h>
#include <paymaster/directory.h>
#include <streams.h>
#include <version.h>

#include <algorithm>
#include <set>
#include <utility>

namespace DigiDollar::Paymaster {
namespace {

bool IsP2TR(const CScript& script)
{
    int version{-1};
    std::vector<unsigned char> program;
    return script.IsWitnessProgram(version, program) && version == 1 && program.size() == 32 &&
           XOnlyPubKey{program}.IsFullyValid();
}

bool ValidWindow(int64_t created_at, int64_t expires_at, int64_t now)
{
    return IsValidPaymasterPeerTimestamp(created_at, now) && expires_at > now &&
           expires_at > created_at &&
           !TimeDeltaExceeds(expires_at, created_at, MAX_DIRECT_MESSAGE_TTL_SECONDS);
}

bool ValidIntentShape(const PaymentIntent& intent, const uint256& expected_genesis, int64_t now,
                      CollaborativeSigningOrder order)
{
    if (!PaymentIntentMatchesSigningOrder(intent, order) || intent.genesis_hash != expected_genesis ||
        intent.provider_id.IsNull() || !IsCanonicalRequestId(intent.request_id) ||
        intent.session_id.IsNull() || intent.client_nonce.IsNull() || intent.offer_id.IsNull() ||
        intent.policy_hash.IsNull() || intent.canonical_request_hash.IsNull() ||
        intent.user_dd_inputs.empty() ||
        intent.user_dd_inputs.size() > MAX_PAYMENT_INTENT_INPUTS ||
        intent.user_input_proofs.size() != intent.user_dd_inputs.size() ||
        (intent.funding_model != FundingModel::USER_PAID && intent.funding_model != FundingModel::SPONSORED) ||
        (intent.sponsorship_scope != SponsorshipScope::PUBLIC &&
         intent.sponsorship_scope != SponsorshipScope::RESTRICTED) ||
        (intent.requested_fee_mode != FeeMode::PAYMASTER &&
         intent.requested_fee_mode != FeeMode::AUTO) ||
        (intent.privacy_profile != PrivacyProfile::STANDARD &&
         intent.privacy_profile != PrivacyProfile::HIGH) ||
        (intent.selection_mode != SelectionMode::LOWEST_TOTAL_COST &&
         intent.selection_mode != SelectionMode::PRIVACY_WEIGHTED) ||
        (!intent.user_dd_change_script.empty() && !IsP2TR(intent.user_dd_change_script)) ||
        intent.expires_at <= now ||
        TimeDeltaExceeds(intent.expires_at, now, MAX_DIRECT_MESSAGE_TTL_SECONDS)) {
        return false;
    }
    std::string binding_error;
    if (!ValidateIntentRecipients(intent, binding_error)) return false;
    if (!ValidateSponsorshipBinding(intent.funding_model, intent.sponsorship_scope,
                                    0, DDCents{0}, intent.sponsorship_authorization_hash,
                                    binding_error, intent.UsesMerchantVoucher())) return false;
    std::set<COutPoint> inputs;
    for (size_t i = 0; i < intent.user_dd_inputs.size(); ++i) {
        if (intent.user_dd_inputs[i].IsNull() || !inputs.insert(intent.user_dd_inputs[i]).second ||
            intent.user_input_proofs[i].outpoint != intent.user_dd_inputs[i] ||
            intent.user_input_proofs[i].signature.size() != 64) return false;
    }
    return true;
}

bool ValidQuoteShape(const PaymasterQuote& quote, const uint256& expected_genesis, int64_t now)
{
    return quote.version == PaymasterQuote::CURRENT_VERSION && quote.genesis_hash == expected_genesis &&
           !quote.provider_id.IsNull() && !quote.quote_id.IsNull() && !quote.intent_hash.IsNull() &&
           !quote.offer_id.IsNull() && !quote.policy_hash.IsNull() && quote.fee_rate_bps <= MAX_RATE_BPS &&
           quote.fee_rate_bps % 10 == 0 && quote.service_fee.value >= 0 &&
           quote.service_fee.value <= MAX_DD_OUTPUT_CENTS && quote.network_fee.value > 0 &&
           IsValidPaymasterPeerTimestamp(quote.created_at, now) && quote.expires_at > now &&
           quote.expires_at > quote.created_at &&
           !TimeDeltaExceeds(quote.expires_at, quote.created_at,
                             MAX_DIRECT_MESSAGE_TTL_SECONDS) &&
           quote.retry_until >= quote.expires_at &&
           !TimeDeltaExceeds(quote.retry_until, quote.created_at, DEFAULT_RETRY_SECONDS) &&
           !quote.reserved_dgb_inputs.empty() &&
           quote.reserved_dgb_inputs.size() <= MAX_CAPACITY_DGB_INPUTS &&
           !quote.unsigned_txid.IsNull() && !quote.template_commitment.IsNull() &&
           quote.identity_signature.size() == 64;
}

bool ValidQuoteRequestShape(const PaymasterQuoteRequest& request, const uint256& expected_genesis,
                            int64_t now, CollaborativeSigningOrder order)
{
    if (!ValidIntentShape(request.intent, expected_genesis, now, order) ||
        !QuoteVersionMatchesSigningOrder(request.version, request.intent, order)) return false;
    if (IsMerchantVoucherDirectProtocolVersion(request.version)) {
        return order == CollaborativeSigningOrder::PROVIDER_FIRST && !request.invoice_commitment.IsNull() &&
               !request.restricted_descriptor && !request.restricted_capability;
    }
    return request.invoice_commitment.IsNull() && !request.merchant_voucher;
}

} // namespace

uint256 GetCapacityControlHash(const PaymasterCapacityProof& proof,
                               const COutPoint& outpoint,
                               int64_t expires_at)
{
    const auto tag{proof.version == PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION
        ? "DigiByte Paymaster Capacity Control v2"
        : "DigiByte Paymaster Capacity Control v1"};
    HashWriter hasher = TaggedHash(tag);
    hasher << proof.genesis_hash << proof.provider_id << proof.request_id
           << proof.session_id << proof.client_nonce << proof.snapshot_id
           << static_cast<uint8_t>(proof.funding_model)
           << static_cast<uint8_t>(proof.requires_carrier ? 1U : 0U)
           << outpoint << expires_at;
    return hasher.GetSHA256();
}

bool IsSponsoredBatchQuoteRequest(Span<const unsigned char> request)
{
    if (request.size() < sizeof(uint16_t)) return false;
    const uint16_t version = ReadLE16(request.data());
    return version == SPONSORED_BATCH_DIRECT_PROTOCOL_VERSION || version == MERCHANT_BATCH_DIRECT_PROTOCOL_VERSION ||
           version == USER_FIRST_BATCH_DIRECT_VERSION || version == PROVIDER_FIRST_BATCH_DIRECT_VERSION ||
           version == MERCHANT_INVOICE_BATCH_DIRECT_VERSION;
}

uint256 GetChannelAuthHash(const ChannelChallenge& challenge)
{
    const auto tag{challenge.version == ChannelChallenge::PROVIDER_FIRST_VERSION
        ? "DigiByte Paymaster BIP324 Channel v2"
        : "DigiByte Paymaster BIP324 Channel v1"};
    HashWriter hasher = TaggedHash(tag);
    hasher << challenge;
    return hasher.GetSHA256();
}

bool ValidateChannelChallenge(const ChannelChallenge& challenge,
                              const uint256& genesis_hash,
                              const uint256& transport_session_id)
{
    return (challenge.version == ChannelChallenge::USER_FIRST_VERSION ||
            challenge.version == ChannelChallenge::PROVIDER_FIRST_VERSION) && !genesis_hash.IsNull() &&
           challenge.genesis_hash == genesis_hash &&
           !challenge.provider_id.IsNull() && !transport_session_id.IsNull() &&
           challenge.transport_session_id == transport_session_id &&
           !challenge.nonce.IsNull();
}

bool ValidateChannelProof(const ChannelProof& proof,
                          const ChannelChallenge& expected)
{
    return ValidateChannelChallenge(expected, expected.genesis_hash,
                                    expected.transport_session_id) &&
           GetChannelAuthHash(proof.challenge) == GetChannelAuthHash(expected) &&
           GetPaymasterId(proof.identity_key) == expected.provider_id &&
           proof.identity_key.VerifySchnorr(GetChannelAuthHash(expected),
                                            proof.signature);
}

uint256 GetProviderFirstInputApprovalHash(const ProviderFirstSignatureRequest& request,
                                         const COutPoint& outpoint)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Provider-first Approval v1");
    hasher << request.version << request.genesis_hash << request.provider_id << request.request_id
           << request.session_id << request.quote_id << request.commit_key << request.quote_hash
           << request.client_manifest_id << static_cast<uint8_t>(request.action) << outpoint;
    return hasher.GetSHA256();
}

uint256 GetProviderFirstAuthorizationId(const ProviderFirstSignatureRequest& request)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Provider-first Authorization v1");
    hasher << request;
    return hasher.GetSHA256();
}

uint256 GetProviderFirstResponseSignatureHash(const ProviderFirstSignatureResponse& response)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Provider-first Reply v1");
    hasher << response.version << response.genesis_hash << response.provider_id << response.request_id
           << response.session_id << response.authorization_id << response.signed_at << response.provider_psbt;
    return hasher.GetSHA256();
}

bool ValidateProviderFirstSignatureRequestEnvelope(const ProviderFirstSignatureRequest& request,
                                                   const uint256& expected_genesis)
{
    return SigningOrderForDirectVersion(request.version) == CollaborativeSigningOrder::PROVIDER_FIRST &&
           (request.action == ProviderFirstAction::APPROVE || request.action == ProviderFirstAction::CANCEL) &&
           !expected_genesis.IsNull() && request.genesis_hash == expected_genesis &&
           !request.provider_id.IsNull() && IsCanonicalRequestId(request.request_id) &&
           !request.session_id.IsNull() && !request.quote_id.IsNull() &&
           !request.commit_key.IsNull() && !request.quote_hash.IsNull() &&
           !request.client_manifest_id.IsNull() && !request.input_approvals.empty() &&
           request.input_approvals.size() <= MAX_PAYMENT_INTENT_INPUTS &&
           std::all_of(request.input_approvals.begin(), request.input_approvals.end(),
               [](const UserInputControlProof& proof) { return !proof.outpoint.IsNull() && proof.signature.size() == 64; });
}

bool ValidateProviderFirstSignatureResponseEnvelope(const ProviderFirstSignatureResponse& response,
                                                    const uint256& expected_genesis,
                                                    int64_t now)
{
    return SigningOrderForDirectVersion(response.version) == CollaborativeSigningOrder::PROVIDER_FIRST &&
           !expected_genesis.IsNull() && response.genesis_hash == expected_genesis &&
           !response.provider_id.IsNull() && IsCanonicalRequestId(response.request_id) &&
           !response.session_id.IsNull() && !response.authorization_id.IsNull() &&
           IsValidPaymasterPeerTimestamp(response.signed_at, now) &&
           !response.provider_psbt.empty() && response.provider_psbt.size() <= MAX_DIRECT_PSBT_BYTES;
}

static bool MatchesProviderFirstQuote(const ProviderFirstSignatureRequest& request,
                                      const PaymentIntent& intent, const PaymasterQuote& quote)
{
    return ValidateProviderFirstSignatureRequestEnvelope(request, intent.genesis_hash) &&
           PaymentIntentMatchesSigningOrder(intent, CollaborativeSigningOrder::PROVIDER_FIRST) &&
           request.version == ProviderFirstQuoteVersion(intent) &&
           quote.version == PaymasterQuote::CURRENT_VERSION &&
           quote.sponsorship_scope == intent.sponsorship_scope &&
           quote.sponsorship_authorization_hash == intent.sponsorship_authorization_hash &&
           (intent.sponsorship_authorization_hash.IsNull() == (!IsMerchantVoucherDirectProtocolVersion(request.version))) &&
           request.genesis_hash == quote.genesis_hash &&
           request.provider_id == intent.provider_id && request.provider_id == quote.provider_id &&
           request.request_id == intent.request_id && request.session_id == intent.session_id &&
           request.quote_id == quote.quote_id &&
           !quote.template_commitment.IsNull() && quote.intent_hash == GetPaymentIntentHash(intent) &&
           quote.offer_id == intent.offer_id && quote.policy_hash == intent.policy_hash &&
           quote.funding_model == intent.funding_model &&
           request.quote_hash == GetPaymasterQuoteSignatureHash(quote) &&
           request.commit_key == GetPaymasterCommitKey(quote.provider_id, intent.client_nonce,
               quote.intent_hash, quote.quote_id, quote.template_commitment);
}

bool ValidateProviderFirstSignatureRequest(const ProviderFirstSignatureRequest& request,
                                           const PaymentIntent& intent,
                                           const PaymasterQuote& quote,
                                           const std::vector<XOnlyPubKey>& user_output_keys,
                                           int64_t now, std::string& error)
{
    if (!MatchesProviderFirstQuote(request, intent, quote)) {
        error = "PAYMASTER_PROVIDER_FIRST_QUOTE_MISMATCH";
        return false;
    }
    if (now < quote.created_at || !IsPaymasterAuthorizationCurrent(quote.expires_at, now) ||
        !IsPaymasterAuthorizationCurrent(intent.expires_at, now)) {
        error = "PAYMASTER_PROVIDER_FIRST_APPROVAL_EXPIRED";
        return false;
    }
    if (intent.user_dd_inputs.empty() || intent.user_dd_inputs.size() > MAX_PAYMENT_INTENT_INPUTS ||
        request.input_approvals.size() != intent.user_dd_inputs.size() ||
        user_output_keys.size() != intent.user_dd_inputs.size()) {
        error = "PAYMASTER_PROVIDER_FIRST_APPROVAL_INPUT_COUNT";
        return false;
    }
    std::set<COutPoint> inputs;
    for (size_t i{0}; i < intent.user_dd_inputs.size(); ++i) {
        const auto& input = intent.user_dd_inputs[i];
        const auto& approval = request.input_approvals[i];
        if (input.IsNull() || !inputs.insert(input).second ||
            approval.outpoint != input ||
            !user_output_keys[i].VerifySchnorr(GetProviderFirstInputApprovalHash(request, input),
                                            approval.signature)) {
            error = "PAYMASTER_PROVIDER_FIRST_INVALID_INPUT_APPROVAL";
            return false;
        }
    }
    error.clear();
    return true;
}

bool ValidateProviderFirstSignatureResponse(const ProviderFirstSignatureResponse& response,
                                            const ProviderFirstSignatureRequest& request,
                                            const PaymentIntent& intent,
                                            const PaymasterQuote& quote,
                                            const XOnlyPubKey& provider_identity_key,
                                            const CollaborativePSBTTemplate& trusted_template,
                                            int64_t now, std::string& error)
{
    if (request.action != ProviderFirstAction::APPROVE ||
        !MatchesProviderFirstQuote(request, intent, quote) || response.version != request.version ||
        response.genesis_hash != request.genesis_hash || response.provider_id != request.provider_id ||
        response.request_id != request.request_id || response.session_id != request.session_id ||
        response.authorization_id != GetProviderFirstAuthorizationId(request)) {
        error = "PAYMASTER_PROVIDER_FIRST_RESPONSE_MISMATCH";
        return false;
    }
    return ValidateProviderFirstSignatureArtifact(response, intent, quote, provider_identity_key, trusted_template, now, error);
}

static bool DecodeCanonicalProviderPSBT(Span<const unsigned char> bytes,
                                       PartiallySignedTransaction& psbt, std::string& error)
{
    if (!DecodeRawPSBT(psbt, AsBytes(bytes), error)) return false;
    CDataStream canonical{SER_NETWORK, ::PROTOCOL_VERSION};
    canonical << psbt;
    const auto encoded = MakeByteSpan(canonical);
    const auto received = AsBytes(bytes);
    if (!std::equal(encoded.begin(), encoded.end(), received.begin(), received.end())) {
        error = "PAYMASTER_PROVIDER_FIRST_NONCANONICAL_PSBT";
        return false;
    }
    return true;
}

bool ValidateProviderFirstSignatureArtifact(const ProviderFirstSignatureResponse& response,
                                            const PaymentIntent& intent,
                                            const PaymasterQuote& quote,
                                            const XOnlyPubKey& provider_identity_key,
                                            const CollaborativePSBTTemplate& trusted_template,
                                            int64_t now, std::string& error)
{
    if (!PaymentIntentMatchesSigningOrder(intent, CollaborativeSigningOrder::PROVIDER_FIRST) ||
        response.version != ProviderFirstQuoteVersion(intent) ||
        quote.sponsorship_scope != intent.sponsorship_scope ||
        quote.sponsorship_authorization_hash != intent.sponsorship_authorization_hash ||
        response.provider_id != intent.provider_id || response.provider_id != quote.provider_id ||
        response.provider_id != GetPaymasterId(provider_identity_key) ||
        response.request_id != intent.request_id || response.session_id != intent.session_id ||
        quote.genesis_hash != intent.genesis_hash || quote.intent_hash != GetPaymentIntentHash(intent) ||
        quote.template_commitment != GetCollaborativeTemplateCommitment(intent, quote, trusted_template)) {
        error = "PAYMASTER_PROVIDER_FIRST_RESPONSE_MISMATCH";
        return false;
    }
    if (!ValidateProviderFirstSignatureResponseEnvelope(response, intent.genesis_hash, now) ||
        response.signed_at < quote.created_at || response.signed_at >= quote.expires_at ||
        response.signed_at >= intent.expires_at ||
        !provider_identity_key.VerifySchnorr(GetProviderFirstResponseSignatureHash(response),
                                             response.identity_signature)) {
        error = "PAYMASTER_PROVIDER_FIRST_INVALID_RESPONSE";
        return false;
    }
    PartiallySignedTransaction psbt;
    if (!DecodeCanonicalProviderPSBT(response.provider_psbt, psbt, error)) return false;
    return ValidateCollaborativePSBT(psbt, trusted_template, CollaborativeSignatureStage::PROVIDER_SIGNED, error);
}

uint256 GetPaymasterFeeReplacementResponseHash(const PaymasterFeeReplacementResponse& response)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Fee Replacement Response v1");
    hasher << response.version << response.genesis_hash << response.provider_id << response.session_id
           << response.approval_id << response.signed_at << response.provider_psbt;
    return hasher.GetSHA256();
}

bool ValidatePaymasterFeeReplacementResponse(const PaymasterFeeReplacementResponse& response,
    const PaymasterFeeReplacementApproval& approval, const PaymentIntent& intent, const PaymasterQuote& quote,
    const CollaborativePSBTTemplate& original, const XOnlyPubKey& provider_identity,
    int64_t now, PartiallySignedTransaction& signed_psbt, std::string& error,
    CollaborativePSBTTemplate* replacement)
{
    signed_psbt = {};
    if (replacement) *replacement = {};
    if (response.version != PaymasterFeeReplacementResponse::CURRENT_VERSION ||
        response.genesis_hash != approval.genesis_hash || response.provider_id != approval.provider_id ||
        response.session_id != approval.session_id || response.approval_id != GetPaymasterFeeReplacementApprovalId(approval) ||
        !provider_identity.IsFullyValid() || response.provider_id != GetPaymasterId(provider_identity) ||
        response.signed_at <= 0 || response.signed_at < quote.created_at || response.signed_at > now ||
        response.provider_psbt.empty() || response.provider_psbt.size() > MAX_DIRECT_PSBT_BYTES ||
        !provider_identity.VerifySchnorr(GetPaymasterFeeReplacementResponseHash(response), response.identity_signature)) {
        error = "PAYMASTER_REPLACEMENT_RESPONSE_BINDING";
        return false;
    }

    CollaborativePSBTTemplate trusted;
    PartiallySignedTransaction candidate;
    if (!ValidatePaymasterFeeReplacementApproval(approval, intent, quote, original, response.signed_at, trusted, error) ||
        !DecodeCanonicalProviderPSBT(response.provider_psbt, candidate, error) ||
        !ValidateCollaborativePSBT(candidate, trusted, CollaborativeSignatureStage::PROVIDER_SIGNED, error)) return false;
    signed_psbt = std::move(candidate);
    if (replacement) *replacement = std::move(trusted);
    return true;
}

bool ValidatePaymasterFeeReplacementHistory(const PaymasterFeeReplacementHistory& history,
    const PaymentIntent& intent, const PaymasterQuote& quote, const CollaborativePSBTTemplate& original,
    const XOnlyPubKey& provider_identity, int64_t now, std::vector<uint256>& txids, std::string& error)
{
    txids.clear();
    if (history.version != PaymasterFeeReplacementHistory::CURRENT_VERSION ||
        history.commit_key.IsNull() || history.commit_key != GetPaymasterCommitKey(quote.provider_id, intent.client_nonce,
            quote.intent_hash, quote.quote_id, quote.template_commitment) ||
        history.variants.empty() || history.variants.size() > PaymasterFeeReplacementHistory::MAX_VARIANTS) {
        error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
        return false;
    }
    uint256 predecessor_txid{quote.unsigned_txid};
    DGBSatoshis predecessor_fee{quote.network_fee};
    std::vector<uint256> validated;
    validated.reserve(history.variants.size());
    for (const auto& variant : history.variants) {
        const auto& approval = variant.approval;
        if (approval.expires_at <= 0 || approval.terms.predecessor_txid != predecessor_txid || approval.terms.predecessor_fee != predecessor_fee ||
            (!variant.response && (&variant != &history.variants.back() || !variant.final_transaction.empty()))) {
            error = "PAYMASTER_REPLACEMENT_HISTORY_BINDING";
            return false;
        }
        // A retained approval remains evidence after expiry. Only the live
        // signing path checks the current authorization deadline.
        CollaborativePSBTTemplate trusted;
        PartiallySignedTransaction provider_psbt;
        if (variant.response) {
            if (!ValidatePaymasterFeeReplacementResponse(*variant.response, approval, intent, quote, original,
                    provider_identity, now, provider_psbt, error, &trusted)) return false;
        } else if (!ValidatePaymasterFeeReplacementApproval(approval, intent, quote, original,
                std::min(now, approval.expires_at - 1), trusted, error)) {
            return false;
        }
        predecessor_txid = CTransaction{*trusted.psbt.tx}.GetHash();
        predecessor_fee = approval.terms.network_fee;
        validated.push_back(predecessor_txid);
        if (variant.final_transaction.empty()) continue;

        CMutableTransaction final;
        try {
            SpanReader stream{::PROTOCOL_VERSION, variant.final_transaction};
            stream >> final;
            if (!stream.empty()) throw std::ios_base::failure("trailing replacement transaction bytes");
        } catch (const std::ios_base::failure&) {
            error = "PAYMASTER_REPLACEMENT_FINAL_ENCODING";
            return false;
        }
        const CTransaction transaction{final};
        if (!ValidateFinalCollaborativeTransaction(final, predecessor_txid, transaction.GetWitnessHash(), trusted, error) ||
            !ValidateProviderFirstFinalWitnesses(final, trusted, provider_psbt, error)) return false;
    }
    txids = std::move(validated);
    error.clear();
    return true;
}

uint256 GetCapacityProofSignatureHash(const PaymasterCapacityProof& proof)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Capacity v1");
    hasher << proof.version << proof.genesis_hash << proof.provider_id
           << proof.request_id << proof.session_id << proof.client_nonce
           << static_cast<uint8_t>(proof.funding_model)
           << static_cast<uint8_t>(proof.requires_carrier ? 1U : 0U)
           << proof.snapshot_id << proof.created_at << proof.expires_at
           << static_cast<uint64_t>(proof.liquidity_slots.size());
    for (const PaymasterLiquiditySlot& slot : proof.liquidity_slots) {
        hasher << static_cast<uint8_t>(slot.carrier.has_value() ? 1U : 0U);
        if (slot.carrier) {
            hasher << slot.carrier->carrier.outpoint
                   << CTransaction{slot.carrier->carrier.creating_tx}.GetHash()
                   << slot.carrier->carrier.value
                   << slot.carrier->control_proof.reference_block
                   << slot.carrier->control_proof.expires_at
                   << slot.carrier->control_proof.signature;
        }
        hasher << static_cast<uint64_t>(slot.dgb_inputs.size());
        for (const CapacityDGBInput& dgb : slot.dgb_inputs) {
            hasher << dgb.input.outpoint << CTransaction{dgb.input.creating_tx}.GetHash()
                   << dgb.input.value << dgb.control_proof.reference_block
                   << dgb.control_proof.expires_at << dgb.control_proof.signature;
        }
    }
    return hasher.GetSHA256();
}

uint256 GetCapacityResourceCommitment(const PaymasterCapacityProof& proof)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Capacity Resources v1");
    hasher << proof.genesis_hash << proof.provider_id
           << static_cast<uint8_t>(proof.funding_model)
           << static_cast<uint8_t>(proof.requires_carrier ? 1U : 0U)
           << static_cast<uint64_t>(proof.liquidity_slots.size());
    for (const PaymasterLiquiditySlot& slot : proof.liquidity_slots) {
        hasher << static_cast<uint8_t>(slot.carrier.has_value() ? 1U : 0U);
        if (slot.carrier) {
            hasher << slot.carrier->carrier.outpoint
                   << CTransaction{slot.carrier->carrier.creating_tx}.GetHash()
                   << slot.carrier->carrier.value;
        }
        hasher << static_cast<uint64_t>(slot.dgb_inputs.size());
        for (const CapacityDGBInput& dgb : slot.dgb_inputs) {
            hasher << dgb.input.outpoint
                   << CTransaction{dgb.input.creating_tx}.GetHash()
                   << dgb.input.value;
        }
    }
    return hasher.GetSHA256();
}

bool ValidateCapacityRequestEnvelope(const PaymasterCapacityRequest& request,
                                     const uint256& expected_genesis,
                                     int64_t now,
                                     std::string& error)
{
    return ValidateCapacityRequestEnvelope(request, expected_genesis, now,
        CollaborativeSigningOrder::USER_FIRST, error);
}

bool ValidateCapacityRequestEnvelope(const PaymasterCapacityRequest& request,
                                     const uint256& expected_genesis,
                                     int64_t now,
                                     CollaborativeSigningOrder order,
                                     std::string& error)
{
    if (!DirectVersionMatchesSigningOrder(request.version, order) || request.genesis_hash != expected_genesis) {
        error = "PAYMASTER_WRONG_PROTOCOL_OR_CHAIN";
        return false;
    }
    if (request.provider_id.IsNull() || !IsCanonicalRequestId(request.request_id) ||
        request.session_id.IsNull() || request.client_nonce.IsNull() ||
        (request.funding_model != FundingModel::USER_PAID &&
         request.funding_model != FundingModel::SPONSORED) ||
        (request.requires_carrier &&
         request.funding_model != FundingModel::USER_PAID) ||
        request.requested_slots != 1) {
        error = "PAYMASTER_INVALID_CAPACITY_REQUEST";
        return false;
    }
    if (!ValidWindow(request.created_at, request.expires_at, now)) {
        error = "PAYMASTER_INVALID_CAPACITY_TIME";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateCapacityProofEnvelope(const PaymasterCapacityProof& proof,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   std::string& error)
{
    return ValidateCapacityProofEnvelope(proof, expected_genesis, now,
        CollaborativeSigningOrder::USER_FIRST, error);
}

bool ValidateCapacityProofEnvelope(const PaymasterCapacityProof& proof,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   CollaborativeSigningOrder order,
                                   std::string& error)
{
    if (!DirectVersionMatchesSigningOrder(proof.version, order) || proof.genesis_hash != expected_genesis ||
        proof.provider_id.IsNull() || !IsCanonicalRequestId(proof.request_id) ||
        proof.session_id.IsNull() || proof.client_nonce.IsNull() ||
        (proof.funding_model != FundingModel::USER_PAID &&
         proof.funding_model != FundingModel::SPONSORED) ||
        (proof.requires_carrier &&
         proof.funding_model != FundingModel::USER_PAID) ||
        proof.snapshot_id.IsNull()) {
        error = "PAYMASTER_WRONG_PROTOCOL_OR_CHAIN";
        return false;
    }
    if (!ValidWindow(proof.created_at, proof.expires_at, now) ||
        proof.liquidity_slots.size() != 1) {
        error = "PAYMASTER_INVALID_CAPACITY_LIMITS";
        return false;
    }
    const PaymasterLiquiditySlot& slot = proof.liquidity_slots.front();
    if (slot.dgb_inputs.empty() || slot.dgb_inputs.size() > MAX_CAPACITY_DGB_INPUTS ||
        slot.carrier.has_value() != proof.requires_carrier ||
        proof.identity_signature.size() != 64) {
        error = "PAYMASTER_INVALID_CAPACITY_SLOT";
        return false;
    }
    std::set<COutPoint> outpoints;
    for (const CapacityDGBInput& dgb : slot.dgb_inputs) {
        if (dgb.input.outpoint.IsNull() || dgb.input.value.value <= 0 ||
            !outpoints.insert(dgb.input.outpoint).second || dgb.control_proof.reference_block.IsNull() ||
            dgb.control_proof.expires_at != proof.expires_at ||
            dgb.control_proof.signature.size() != 64) {
            error = "PAYMASTER_INVALID_CAPACITY_DGB_INPUT";
            return false;
        }
    }
    if (slot.carrier && (slot.carrier->carrier.outpoint.IsNull() ||
                         slot.carrier->carrier.value.value < 100 ||
                         slot.carrier->carrier.value.value > MAX_DD_OUTPUT_CENTS ||
                         !outpoints.insert(slot.carrier->carrier.outpoint).second ||
                         slot.carrier->control_proof.reference_block.IsNull() ||
                         slot.carrier->control_proof.expires_at != proof.expires_at ||
                         slot.carrier->control_proof.signature.size() != 64)) {
        error = "PAYMASTER_INVALID_CAPACITY_CARRIER";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateCapacityProofEnvelope(const PaymasterCapacityProof& proof,
                                   const PaymasterCapacityRequest& request,
                                   int64_t now,
                                   std::string& error)
{
    return ValidateCapacityProofEnvelope(proof, request, now, CollaborativeSigningOrder::USER_FIRST, error);
}

bool ValidateCapacityProofEnvelope(const PaymasterCapacityProof& proof,
                                   const PaymasterCapacityRequest& request,
                                   int64_t now,
                                   CollaborativeSigningOrder order,
                                   std::string& error)
{
    if ((order == CollaborativeSigningOrder::PROVIDER_FIRST && proof.version != request.version) ||
        proof.provider_id != request.provider_id || proof.request_id != request.request_id ||
        proof.session_id != request.session_id ||
        proof.client_nonce != request.client_nonce ||
        proof.funding_model != request.funding_model ||
        proof.requires_carrier != request.requires_carrier ||
        proof.created_at < request.created_at || proof.expires_at > request.expires_at) {
        error = "PAYMASTER_CAPACITY_BINDING_MISMATCH";
        return false;
    }
    return ValidateCapacityProofEnvelope(proof, request.genesis_hash, now, order, error);
}

bool ValidateCapacityProof(const PaymasterCapacityProof& proof,
                           const PaymasterCapacityRequest& request,
                           const uint256& expected_genesis,
                           const XOnlyPubKey& provider_identity_key,
                           const CapacityChainstateCallbacks& chainstate,
                           int64_t now,
                           std::string& error)
{
    const auto order{SigningOrderForDirectVersion(request.version)};
    if (!ValidateCapacityRequestEnvelope(request, expected_genesis, now, order, error) ||
        !ValidateCapacityProofEnvelope(proof, request, now, order, error)) {
        return false;
    }
    if (!provider_identity_key.IsFullyValid() ||
        GetPaymasterId(provider_identity_key) != proof.provider_id) {
        error = "PAYMASTER_INVALID_CAPACITY_IDENTITY";
        return false;
    }
    if (!provider_identity_key.VerifySchnorr(GetCapacityProofSignatureHash(proof),
                                             proof.identity_signature)) {
        error = "PAYMASTER_INVALID_CAPACITY_IDENTITY_SIGNATURE";
        return false;
    }
    if (!chainstate.validate_reference_block || !chainstate.validate_dgb_input) {
        error = "PAYMASTER_CAPACITY_CHAINSTATE_VALIDATOR_MISSING";
        return false;
    }

    std::set<uint256> validated_reference_blocks;
    const auto validate_reference_block = [&](const uint256& reference_block) {
        if (!validated_reference_blocks.insert(reference_block).second) return true;
        std::string callback_error;
        if (!chainstate.validate_reference_block(reference_block, callback_error)) {
            error = callback_error.empty() ? "PAYMASTER_INVALID_CAPACITY_REFERENCE_BLOCK" : std::move(callback_error);
            return false;
        }
        return true;
    };

    const PaymasterLiquiditySlot& slot = proof.liquidity_slots.front();
    for (const CapacityDGBInput& dgb : slot.dgb_inputs) {
        if (!validate_reference_block(dgb.control_proof.reference_block)) return false;
        XOnlyPubKey output_key;
        std::string callback_error;
        if (!chainstate.validate_dgb_input(dgb.input, output_key, callback_error) ||
            !output_key.IsFullyValid()) {
            error = callback_error.empty() ? "PAYMASTER_INVALID_CAPACITY_DGB_CHAINSTATE" : std::move(callback_error);
            return false;
        }
        if (!output_key.VerifySchnorr(
                GetCapacityControlHash(proof, dgb.input.outpoint,
                                       dgb.control_proof.expires_at),
                dgb.control_proof.signature)) {
            error = "PAYMASTER_INVALID_CAPACITY_DGB_CONTROL_SIGNATURE";
            return false;
        }
    }

    if (slot.carrier) {
        if (!chainstate.validate_dd_carrier) {
            error = "PAYMASTER_CAPACITY_CHAINSTATE_VALIDATOR_MISSING";
            return false;
        }
        if (!validate_reference_block(slot.carrier->control_proof.reference_block)) return false;
        XOnlyPubKey output_key;
        std::string callback_error;
        if (!chainstate.validate_dd_carrier(slot.carrier->carrier, output_key,
                                            callback_error) ||
            !output_key.IsFullyValid()) {
            error = callback_error.empty() ? "PAYMASTER_INVALID_CAPACITY_CARRIER_CHAINSTATE" : std::move(callback_error);
            return false;
        }
        if (!output_key.VerifySchnorr(
                GetCapacityControlHash(proof, slot.carrier->carrier.outpoint,
                                       slot.carrier->control_proof.expires_at),
                slot.carrier->control_proof.signature)) {
            error = "PAYMASTER_INVALID_CAPACITY_CARRIER_CONTROL_SIGNATURE";
            return false;
        }
    }

    error.clear();
    return true;
}

bool ValidateQuoteRequestEnvelope(const PaymasterQuoteRequest& request,
                                  const uint256& expected_genesis,
                                  int64_t now,
                                  std::string& error)
{
    return ValidateQuoteRequestEnvelope(request, expected_genesis, now, CollaborativeSigningOrder::USER_FIRST, error);
}

bool ValidateQuoteRequestEnvelope(const PaymasterQuoteRequest& request,
                                  const uint256& expected_genesis,
                                  int64_t now,
                                  CollaborativeSigningOrder order,
                                  std::string& error)
{
    if (!ValidQuoteRequestShape(request, expected_genesis, now, order)) {
        error = "PAYMASTER_INVALID_QUOTE_REQUEST";
        return false;
    }
    if (IsMerchantVoucherDirectProtocolVersion(request.version)) {
        const auto& intent{request.intent};
        if (!request.merchant_voucher || request.merchant_voucher->expires_at < intent.expires_at ||
            request.merchant_voucher->funding_model != intent.funding_model ||
            (request.merchant_voucher->version == MerchantVoucher::CANONICAL_BATCH_VERSION) != intent.IsCanonicalBatch() ||
            GetMerchantVoucherSignatureHash(*request.merchant_voucher) != intent.sponsorship_authorization_hash) {
            error = "PAYMASTER_MERCHANT_VOUCHER_BINDING";
            return false;
        }
        if (intent.IsSponsoredBatch()) {
            return ValidateMerchantBatchVoucherTerms(*request.merchant_voucher, expected_genesis, intent.provider_id,
                request.invoice_commitment, GetMerchantBatchCommitment(intent.batch_recipients),
                intent.recipient_amount, now, error);
        }
        return ValidateMerchantVoucherTerms(*request.merchant_voucher, expected_genesis, intent.provider_id,
                                             request.invoice_commitment, intent.recipient_script,
                                             intent.recipient_amount, intent.funding_model, now, error);
    }
    const bool restricted = request.intent.sponsorship_scope == SponsorshipScope::RESTRICTED;
    if (restricted != request.restricted_descriptor.has_value() ||
        restricted != request.restricted_capability.has_value()) {
        error = "PAYMASTER_CAPABILITY_PRESENCE_MISMATCH";
        return false;
    }
    if (request.restricted_capability) {
        const RestrictedServiceDescriptor& descriptor = *request.restricted_descriptor;
        const SponsorshipCapability& capability = *request.restricted_capability;
        if (descriptor.version != RestrictedServiceDescriptor::CURRENT_VERSION ||
            descriptor.genesis_hash != expected_genesis ||
            descriptor.provider_id != request.intent.provider_id ||
            descriptor.offer_id != request.intent.offer_id ||
            descriptor.policy_hash != request.intent.policy_hash) {
            error = "PAYMASTER_DESCRIPTOR_BINDING_MISMATCH";
            return false;
        }
        if (descriptor.expires_at < request.intent.expires_at ||
            descriptor.provider_identity_signature.size() != 64) {
            error = "PAYMASTER_INVALID_DESCRIPTOR_ENVELOPE";
            return false;
        }
        if (capability.version != SponsorshipCapability::CURRENT_VERSION ||
            capability.genesis_hash != expected_genesis ||
            capability.provider_id != request.intent.provider_id ||
            capability.offer_id != request.intent.offer_id ||
            capability.policy_hash != request.intent.policy_hash ||
            capability.recipient_script != request.intent.recipient_script ||
            !(capability.amount == request.intent.recipient_amount)) {
            error = "PAYMASTER_CAPABILITY_BINDING_MISMATCH";
            return false;
        }
        if (capability.payment_request_nonce.IsNull() || capability.expires_at <= now ||
            capability.expires_at < request.intent.expires_at ||
            capability.sponsor_signature.size() != 64) {
            error = "PAYMASTER_INVALID_CAPABILITY_ENVELOPE";
            return false;
        }
        if (GetSponsorshipCapabilityHash(capability) !=
            request.intent.sponsorship_authorization_hash) {
            error = "PAYMASTER_CAPABILITY_HASH_MISMATCH";
            return false;
        }
    }
    error.clear();
    return true;
}

bool ValidateRedactedQuoteRequestEnvelope(const PaymasterQuoteRequest& request,
                                          const uint256& expected_genesis,
                                          int64_t now,
                                          std::string& error)
{
    return ValidateRedactedQuoteRequestEnvelope(request, expected_genesis, now,
        CollaborativeSigningOrder::USER_FIRST, error);
}

bool ValidateRedactedQuoteRequestEnvelope(const PaymasterQuoteRequest& request,
                                          const uint256& expected_genesis,
                                          int64_t now,
                                          CollaborativeSigningOrder order,
                                          std::string& error)
{
    if (!ValidQuoteRequestShape(request, expected_genesis, now, order)) {
        error = "PAYMASTER_INVALID_QUOTE_REQUEST";
        return false;
    }
    if (request.restricted_descriptor || request.restricted_capability || request.merchant_voucher) {
        error = "PAYMASTER_UNREDACTED_CAPABILITY";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateQuoteResponseEnvelope(const PaymasterQuoteResponse& response,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   std::string& error)
{
    return ValidateQuoteResponseEnvelope(response, expected_genesis, now, CollaborativeSigningOrder::USER_FIRST, error);
}

bool ValidateQuoteResponseEnvelope(const PaymasterQuoteResponse& response,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   CollaborativeSigningOrder order,
                                   std::string& error)
{
    if (IsMerchantVoucherDirectProtocolVersion(response.version)) {
        if (order != CollaborativeSigningOrder::PROVIDER_FIRST ||
            (response.version == MERCHANT_BATCH_DIRECT_PROTOCOL_VERSION &&
             (response.quote.funding_model != FundingModel::SPONSORED || response.quote.sponsorship_scope != SponsorshipScope::RESTRICTED)) ||
            !ValidateSponsorshipBinding(response.quote.funding_model, response.quote.sponsorship_scope,
                                        response.quote.fee_rate_bps, response.quote.service_fee,
                                        response.quote.sponsorship_authorization_hash, error, /*merchant_voucher=*/true)) {
            error = "PAYMASTER_INVALID_QUOTE_RESPONSE";
            return false;
        }
    } else if (response.version == USER_FIRST_BATCH_DIRECT_VERSION || response.version == PROVIDER_FIRST_BATCH_DIRECT_VERSION) {
        if (order != SigningOrderForDirectVersion(response.version) || response.quote.sponsorship_scope != SponsorshipScope::PUBLIC ||
            !ValidateSponsorshipBinding(response.quote.funding_model, response.quote.sponsorship_scope,
                                        response.quote.fee_rate_bps, response.quote.service_fee,
                                        response.quote.sponsorship_authorization_hash, error)) {
            error = "PAYMASTER_INVALID_BATCH_QUOTE_RESPONSE";
            return false;
        }
    } else if (response.version == SPONSORED_BATCH_DIRECT_PROTOCOL_VERSION) {
        if (order != CollaborativeSigningOrder::PROVIDER_FIRST ||
            response.quote.funding_model != FundingModel::SPONSORED ||
            response.quote.sponsorship_scope != SponsorshipScope::PUBLIC ||
            !ValidateSponsorshipBinding(response.quote.funding_model, response.quote.sponsorship_scope,
                                        response.quote.fee_rate_bps, response.quote.service_fee,
                                        response.quote.sponsorship_authorization_hash, error)) {
            error = "PAYMASTER_INVALID_QUOTE_RESPONSE";
            return false;
        }
    } else if (!DirectVersionMatchesSigningOrder(response.version, order) ||
               (order == CollaborativeSigningOrder::PROVIDER_FIRST && response.quote.sponsorship_scope != SponsorshipScope::PUBLIC)) {
        error = "PAYMASTER_INVALID_QUOTE_RESPONSE";
        return false;
    }
    if (!IsCanonicalRequestId(response.request_id) ||
        response.session_id.IsNull() || !ValidQuoteShape(response.quote, expected_genesis, now)) {
        error = "PAYMASTER_INVALID_QUOTE_RESPONSE";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateMerchantVoucherAuthorization(const PaymasterQuoteRequest& request,
                                          const XOnlyPubKey& provider_identity_key, DGBSatoshis network_fee,
                                          DDCents service_fee, int64_t now, std::string& error)
{
    const auto& intent = request.intent;
    if (!request.merchant_voucher) {
        error = "PAYMASTER_MERCHANT_VOUCHER_BINDING";
        return false;
    }
    if (intent.IsSponsoredBatch()) {
        return ValidateMerchantBatchVoucher(*request.merchant_voucher, provider_identity_key, intent.genesis_hash,
            request.invoice_commitment, GetMerchantBatchCommitment(intent.batch_recipients),
            intent.recipient_amount, network_fee, now, error, service_fee);
    }
    return ValidateMerchantVoucher(*request.merchant_voucher, provider_identity_key, intent.genesis_hash,
        request.invoice_commitment, intent.recipient_script, intent.recipient_amount,
        intent.funding_model, network_fee, service_fee, now, error);
}

bool ValidateMerchantVoucherForQuote(const PaymasterQuoteRequest& request,
                                    const PaymasterQuote& quote,
                                    const XOnlyPubKey& provider_identity_key,
                                    int64_t now, std::string& error)
{
    const auto& intent{request.intent};
    const auto& voucher{request.merchant_voucher};
    if (!IsMerchantVoucherDirectProtocolVersion(request.version) || !voucher) {
        error = "PAYMASTER_MERCHANT_VOUCHER_BINDING";
        return false;
    }
    if (!ValidateQuoteRequestEnvelope(request, intent.genesis_hash, now, CollaborativeSigningOrder::PROVIDER_FIRST, error)) return false;
    if (quote.genesis_hash != intent.genesis_hash || quote.provider_id != intent.provider_id ||
        quote.intent_hash != GetPaymentIntentHash(intent) || quote.funding_model != intent.funding_model ||
        quote.sponsorship_scope != intent.sponsorship_scope ||
        quote.sponsorship_authorization_hash != intent.sponsorship_authorization_hash ||
        quote.expires_at > intent.expires_at) {
        error = "PAYMASTER_MERCHANT_VOUCHER_BINDING";
        return false;
    }
    if (voucher->IsDiscounted()
            ? quote.fee_rate_bps == 0 || voucher->terms_commitment != GetMerchantTariffId(quote.policy_hash, quote.offer_id, quote.fee_rate_bps)
            : quote.fee_rate_bps != 0) {
        error = "PAYMASTER_MERCHANT_VOUCHER_TARIFF";
        return false;
    }
    return ValidateMerchantVoucherAuthorization(request, provider_identity_key, quote.network_fee, quote.service_fee, now, error);
}

bool ValidateSubmitEnvelope(const PaymasterSubmit& submit,
                            const uint256& expected_genesis,
                            std::string& error)
{
    if (!IsSupportedDirectProtocolVersion(submit.version) || submit.genesis_hash != expected_genesis ||
        submit.provider_id.IsNull() || !IsCanonicalRequestId(submit.request_id) ||
        submit.session_id.IsNull() || submit.quote_id.IsNull() || submit.commit_key.IsNull() ||
        submit.template_commitment.IsNull() || submit.user_psbt.empty() ||
        submit.user_psbt.size() > MAX_DIRECT_PSBT_BYTES) {
        error = "PAYMASTER_INVALID_SUBMIT";
        return false;
    }
    error.clear();
    return true;
}

bool ValidateResultMessageEnvelope(const PaymasterResultMessage& message,
                                   const uint256& expected_genesis,
                                   int64_t now,
                                   std::string& error)
{
    if (!IsSupportedDirectProtocolVersion(message.version) || !IsCanonicalRequestId(message.request_id) ||
        message.session_id.IsNull() || message.result.genesis_hash != expected_genesis ||
        !IsValidPaymasterPeerTimestamp(message.result.updated_at, now) ||
        !ValidatePaymasterResultShape(message.result, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_RESULT_MESSAGE";
        return false;
    }
    error.clear();
    return true;
}

} // namespace DigiDollar::Paymaster
