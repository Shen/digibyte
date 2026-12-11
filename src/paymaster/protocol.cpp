// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Cryptographic bindings for payment intents, quotes, commits, and results.
 * Validation here is deliberately independent of peer identity: every object
 * must authenticate its complete economic meaning and exact transaction
 * template before wallet code may persist or sign it.
 */

#include <paymaster/protocol.h>

#include <consensus/digidollar.h>
#include <digidollar/validation.h>
#include <hash.h>
#include <kernel/chainparams.h>
#include <paymaster/directory.h>
#include <paymaster/psbt.h>
#include <paymaster/sponsorship.h>
#include <paymaster/txbuilder.h>
#include <paymaster/wire.h>
#include <util/rbf.h>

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

bool ValidDGBInput(const VerifiedDGBInput& input)
{
    const CTransaction tx{input.creating_tx};
    return !input.outpoint.IsNull() && tx.GetHash() == input.outpoint.hash &&
           input.outpoint.n < tx.vout.size() && input.value.value > 0 &&
           tx.vout[input.outpoint.n].nValue == input.value.value &&
           IsP2TR(tx.vout[input.outpoint.n].scriptPubKey);
}

bool ValidCarrier(const VerifiedDDCarrier& carrier)
{
    const CTransaction tx{carrier.creating_tx};
    CAmount amount{0};
    return !carrier.outpoint.IsNull() && tx.GetHash() == carrier.outpoint.hash &&
           carrier.outpoint.n < tx.vout.size() && carrier.value.value >= 100 &&
           carrier.value.value <= MAX_DD_OUTPUT_CENTS &&
           ExtractDDAmountFromTransaction(tx, carrier.outpoint, amount) &&
           amount == carrier.value.value && IsP2TR(tx.vout[carrier.outpoint.n].scriptPubKey);
}

// Both quote trust boundaries run these same ordered phases. Their policy or
// offer checks remain between the phases, before any signature is accepted.
bool ValidateQuoteBinding(const PaymasterQuote& quote,
                          const PaymentIntent& intent,
                          const XOnlyPubKey& provider_identity_key,
                          std::string& error)
{
    if (quote.version != PaymasterQuote::CURRENT_VERSION || quote.genesis_hash != intent.genesis_hash ||
        quote.provider_id != intent.provider_id || quote.provider_id != GetPaymasterId(provider_identity_key)) {
        error = "PAYMASTER_QUOTE_CHAIN_OR_PROVIDER_MISMATCH";
        return false;
    }
    if (quote.quote_id.IsNull() || quote.intent_hash != GetPaymentIntentHash(intent) ||
        quote.offer_id != intent.offer_id || quote.policy_hash != intent.policy_hash ||
        quote.funding_model != intent.funding_model || quote.sponsorship_scope != intent.sponsorship_scope ||
        quote.sponsorship_authorization_hash != intent.sponsorship_authorization_hash) {
        error = "PAYMASTER_QUOTE_BINDING_MISMATCH";
        return false;
    }
    if (intent.AllowsFeeReplacement()) {
        auto transaction = quote.unsigned_transaction;
        if (!ApplyQuoteFeeReplacement(intent, quote, transaction, error) ||
            CTransaction{transaction} != CTransaction{quote.unsigned_transaction}) {
            if (error.empty()) error = "PAYMASTER_REPLACEMENT_ORIGINAL_TEMPLATE";
            return false;
        }
    }
    return !intent.IsSponsoredBatch() || ValidateSponsoredBatchQuoteOutputs(intent, quote, error);
}

bool ValidateQuoteResources(const PaymasterQuote& quote, int64_t quote_ttl,
                            int64_t now, std::string& error)
{
    if ((quote.funding_model != FundingModel::USER_PAID && quote.funding_model != FundingModel::SPONSORED) ||
        (quote.sponsorship_scope != SponsorshipScope::PUBLIC && quote.sponsorship_scope != SponsorshipScope::RESTRICTED)) {
        error = "PAYMASTER_INVALID_FUNDING_MODEL_OR_SCOPE";
        return false;
    }
    if (!IsValidPaymasterPeerTimestamp(quote.created_at, now) || !IsPaymasterAuthorizationCurrent(quote.expires_at, now) ||
        quote.expires_at <= quote.created_at || TimeDeltaExceeds(quote.expires_at, quote.created_at, quote_ttl) ||
        quote.retry_until < quote.expires_at ||
        TimeDeltaExceeds(quote.retry_until, quote.created_at, DEFAULT_RETRY_SECONDS) ||
        quote.network_fee.value <= 0 || quote.reserved_dgb_inputs.empty() ||
        quote.reserved_dgb_inputs.size() > MAX_PAYMENT_INTENT_INPUTS) {
        error = "PAYMASTER_INVALID_QUOTE_LIMITS";
        return false;
    }
    std::set<COutPoint> provider_inputs;
    for (const VerifiedDGBInput& input : quote.reserved_dgb_inputs) {
        if (!ValidDGBInput(input) || !provider_inputs.insert(input.outpoint).second) {
            error = "PAYMASTER_INVALID_QUOTE_DGB_INPUT";
            return false;
        }
    }
    if (quote.reserved_carrier && (!ValidCarrier(*quote.reserved_carrier) ||
                                   !provider_inputs.insert(quote.reserved_carrier->outpoint).second)) {
        error = "PAYMASTER_INVALID_QUOTE_CARRIER";
        return false;
    }
    return true;
}

bool HasExpectedFeeSlots(const PaymasterQuote& quote)
{
    const bool carrier_fee = quote.service_fee.value > 0 && quote.service_fee.value < 100;
    return quote.service_fee.value >= 0 &&
           quote.reserved_carrier.has_value() == carrier_fee &&
           quote.carrier_return_script.has_value() == carrier_fee &&
           quote.provider_fee_script.has_value() == (quote.service_fee.value >= 100);
}

bool GetQuoteServiceFeeOutput(const PaymasterQuote& quote, std::optional<CollaborativeDDOutput>& output,
                              std::string& error)
{
    output.reset();
    if (quote.service_fee.value > 0 && quote.service_fee.value < 100) {
        if (!quote.reserved_carrier || !quote.carrier_return_script) {
            error = "PAYMASTER_CARRIER_OUTPUT_MISMATCH";
            return false;
        }
        const auto successor = ComputeCarrierSuccessor(
            quote.reserved_carrier->value, quote.service_fee, error);
        if (!successor) return false;
        output = CollaborativeDDOutput{*quote.carrier_return_script, successor->value, DDOutputRole::CARRIER_SUCCESSOR};
    } else if (quote.service_fee.value >= 100) {
        if (!quote.provider_fee_script) {
            error = "PAYMASTER_PROVIDER_FEE_OUTPUT_MISMATCH";
            return false;
        }
        output = CollaborativeDDOutput{*quote.provider_fee_script, quote.service_fee.value, DDOutputRole::PROVIDER_FEE};
    }

    return true;
}

bool ValidateQuoteTransactionAndSignature(const PaymasterQuote& quote,
                                        const XOnlyPubKey& provider_identity_key,
                                        std::string& error)
{
    if (!HasExpectedFeeSlots(quote) ||
        (quote.carrier_return_script && !IsP2TR(*quote.carrier_return_script)) ||
        (quote.provider_fee_script && !IsP2TR(*quote.provider_fee_script)) ||
        (quote.dgb_change_script && !IsP2TR(*quote.dgb_change_script))) {
        error = "PAYMASTER_INVALID_QUOTE_FEE_OUTPUT";
        return false;
    }
    if (quote.unsigned_txid.IsNull() || quote.template_commitment.IsNull() ||
        CTransaction{quote.unsigned_transaction}.GetHash() != quote.unsigned_txid) {
        error = "PAYMASTER_INVALID_QUOTE_TRANSACTION";
        return false;
    }
    if (quote.identity_signature.size() != 64 ||
        !provider_identity_key.VerifySchnorr(GetPaymasterQuoteSignatureHash(quote), quote.identity_signature)) {
        error = "PAYMASTER_INVALID_QUOTE_SIGNATURE";
        return false;
    }
    error.clear();
    return true;
}

} // namespace

uint256 GetPaymentIntentCoreHash(const PaymentIntent& intent)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Payment Intent Core v2");
    hasher << intent.version << intent.genesis_hash << intent.provider_id << intent.request_id
           << intent.session_id << intent.client_nonce << intent.user_dd_inputs
           << intent.recipient_script << intent.recipient_amount << intent.user_dd_change_script
           << intent.offer_id << static_cast<uint8_t>(intent.funding_model)
           << static_cast<uint8_t>(intent.sponsorship_scope)
           << intent.policy_hash << intent.sponsorship_authorization_hash
           << intent.expires_at << intent.canonical_request_hash
           << static_cast<uint8_t>(intent.requested_fee_mode)
           << static_cast<uint8_t>(intent.privacy_profile)
           << static_cast<uint8_t>(intent.selection_mode);
    if (intent.IsSponsoredBatch()) hasher << intent.batch_recipients;
    if (intent.AllowsFeeReplacement()) hasher << intent.maximum_replacement_fee;
    return hasher.GetSHA256();
}

uint256 GetPaymentIntentHash(const PaymentIntent& intent)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Payment Intent v2");
    hasher << GetPaymentIntentCoreHash(intent) << intent.user_input_proofs;
    return hasher.GetSHA256();
}

uint256 GetUserInputControlHash(const PaymentIntent& intent, const COutPoint& outpoint)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster User Input v2");
    hasher << intent.genesis_hash << intent.provider_id << intent.client_nonce
           << GetPaymentIntentCoreHash(intent) << outpoint << intent.expires_at;
    return hasher.GetSHA256();
}

uint256 GetPaymasterQuoteSignatureHash(const PaymasterQuote& quote)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Quote v1");
    hasher << quote.version << quote.genesis_hash << quote.provider_id << quote.quote_id
           << quote.intent_hash << quote.offer_id << quote.policy_hash
           << static_cast<uint8_t>(quote.funding_model)
           << static_cast<uint8_t>(quote.sponsorship_scope) << quote.sponsorship_authorization_hash
           << quote.fee_rate_bps << quote.service_fee;
    hasher << static_cast<uint8_t>(quote.reserved_carrier.has_value() ? 1U : 0U);
    if (quote.reserved_carrier) {
        hasher << quote.reserved_carrier->outpoint
               << quote.reserved_carrier->creating_tx.GetHash()
               << quote.reserved_carrier->value;
    }
    hasher << static_cast<uint64_t>(quote.reserved_dgb_inputs.size());
    for (const VerifiedDGBInput& input : quote.reserved_dgb_inputs) {
        hasher << input.outpoint << input.creating_tx.GetHash() << input.value;
    }
    hasher
        << Using<OptionalFieldFormatter<CScript>>(quote.carrier_return_script)
        << Using<OptionalFieldFormatter<CScript>>(quote.provider_fee_script)
        << Using<OptionalFieldFormatter<CScript>>(quote.dgb_change_script) << quote.network_fee
        << quote.created_at << quote.expires_at << quote.retry_until
        << quote.unsigned_transaction.GetHash() << quote.unsigned_txid
        << quote.template_commitment;
    return hasher.GetSHA256();
}

uint256 GetPaymasterResultSignatureHash(const PaymasterResult& result)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Result v1");
    hasher << result.version << result.genesis_hash << result.provider_id << result.commit_key
           << result.result_sequence << static_cast<uint8_t>(result.status)
           << Using<OptionalFieldFormatter<uint256>>(result.txid)
           << Using<OptionalFieldFormatter<uint256>>(result.raw_transaction_hash);
    hasher << static_cast<uint8_t>(result.final_transaction.has_value() ? 1U : 0U);
    if (result.final_transaction) {
        const CTransaction transaction{*result.final_transaction};
        hasher << transaction.GetHash() << transaction.GetWitnessHash();
    }
    hasher << result.updated_at;
    return hasher.GetSHA256();
}

uint256 GetPaymasterCommitKey(const PaymasterId& provider_id,
                              const uint256& client_nonce,
                              const uint256& intent_hash,
                              const uint256& quote_id,
                              const uint256& template_commitment)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Commit Key v1");
    hasher << provider_id << client_nonce << intent_hash << quote_id << template_commitment;
    return hasher.GetSHA256();
}

bool ValidateIntentRecipients(const PaymentIntent& intent, std::string& error)
{
    if (intent.IsSponsoredBatch()) {
        const auto total = ValidatePaymentBatch(intent.batch_recipients, /*minimum_dd=*/100, error);
        if (!total) return false;
        if (intent.recipient_script.empty() && intent.recipient_amount == *total &&
            (intent.requested_fee_mode == FeeMode::PAYMASTER ||
             (intent.IsCanonicalBatch() && intent.requested_fee_mode == FeeMode::AUTO)) &&
            (!intent.IsCanonicalBatch() || IsCanonicalPaymentBatch(intent.batch_recipients))) return true;
    } else if (intent.batch_recipients.empty() && IsP2TR(intent.recipient_script) &&
               intent.recipient_amount.value >= 100 && intent.recipient_amount.value <= MAX_DD_OUTPUT_CENTS) {
        return true;
    }
    error = "PAYMASTER_INVALID_INTENT_PAYMENT";
    return false;
}

bool ValidateSponsoredBatchQuoteOutputs(const PaymentIntent& intent,
                                        const PaymasterQuote& quote, std::string& error)
{
    if (!ValidateIntentRecipients(intent, error)) return false;
    const bool dd_change = !intent.user_dd_change_script.empty();
    const auto& outputs = quote.unsigned_transaction.vout;
    std::optional<CollaborativeDDOutput> fee_output;
    if (!GetQuoteServiceFeeOutput(quote, fee_output, error)) return false;
    const size_t dd_output_count = intent.batch_recipients.size() + dd_change + fee_output.has_value();
    const bool paid = intent.IsCanonicalBatch() && intent.funding_model == FundingModel::USER_PAID;
    if (!intent.IsSponsoredBatch() || quote.funding_model != intent.funding_model ||
        quote.sponsorship_scope != intent.sponsorship_scope || !HasExpectedFeeSlots(quote) ||
        (!paid && (quote.funding_model != FundingModel::SPONSORED || quote.service_fee.value != 0)) ||
        outputs.size() != dd_output_count + quote.dgb_change_script.has_value() + 1 ||
        outputs.back().nValue != 0 || outputs.back().scriptPubKey.empty() ||
        outputs.back().scriptPubKey.front() != OP_RETURN) {
        error = "PAYMASTER_BATCH_QUOTE_OUTPUT_LAYOUT";
        return false;
    }

    const CTransaction transaction{quote.unsigned_transaction};
    const uint256& txid = transaction.GetHash();
    for (uint32_t index{0}; index < intent.batch_recipients.size(); ++index) {
        const auto& recipient = intent.batch_recipients[index];
        CAmount amount{0};
        if (outputs[index].nValue != 0 || outputs[index].scriptPubKey != recipient.script_pub_key ||
            !ExtractDDAmountFromTransaction(transaction, COutPoint{txid, index}, amount) ||
            amount != recipient.amount.value) {
            error = "PAYMASTER_BATCH_RECIPIENT_OUTPUT";
            return false;
        }
    }
    if (dd_change) {
        const uint32_t index = intent.batch_recipients.size();
        CAmount change{0};
        if (outputs[index].nValue != 0 || outputs[index].scriptPubKey != intent.user_dd_change_script ||
            !ExtractDDAmountFromTransaction(transaction, COutPoint{txid, index}, change) || change < 100) {
            error = "PAYMASTER_USER_CHANGE_MISMATCH";
            return false;
        }
    }
    if (fee_output) {
        const uint32_t index = dd_output_count - 1;
        CAmount amount{0};
        if (outputs[index].nValue != 0 || outputs[index].scriptPubKey != fee_output->script_pub_key ||
            !ExtractDDAmountFromTransaction(transaction, COutPoint{txid, index}, amount) || amount != fee_output->amount) {
            error = "PAYMASTER_INVALID_QUOTE_FEE_OUTPUT";
            return false;
        }
    }
    if (quote.dgb_change_script &&
        (outputs[dd_output_count].nValue <= 0 || outputs[dd_output_count].scriptPubKey != *quote.dgb_change_script)) {
        error = "PAYMASTER_DGB_CHANGE_MISMATCH";
        return false;
    }
    error.clear();
    return true;
}

bool ValidatePaymentIntent(const PaymentIntent& intent,
                           const uint256& expected_genesis,
                           int64_t now,
                           const std::vector<XOnlyPubKey>& user_output_keys,
                           std::string& error)
{
    return ValidatePaymentIntent(intent, expected_genesis, now, user_output_keys,
        CollaborativeSigningOrder::USER_FIRST, error);
}

bool ValidatePaymentIntent(const PaymentIntent& intent,
                           const uint256& expected_genesis,
                           int64_t now,
                           const std::vector<XOnlyPubKey>& user_output_keys,
                           CollaborativeSigningOrder order,
                           std::string& error)
{
    if (!PaymentIntentMatchesSigningOrder(intent, order) || intent.genesis_hash != expected_genesis) {
        error = "PAYMASTER_WRONG_PROTOCOL_OR_CHAIN";
        return false;
    }
    if (intent.provider_id.IsNull() || !IsCanonicalRequestId(intent.request_id) ||
        intent.session_id.IsNull() || intent.client_nonce.IsNull() || intent.offer_id.IsNull() ||
        intent.policy_hash.IsNull() || intent.canonical_request_hash.IsNull()) {
        error = "PAYMASTER_INVALID_INTENT_ID";
        return false;
    }
    if ((intent.funding_model != FundingModel::USER_PAID &&
         intent.funding_model != FundingModel::SPONSORED) ||
        (intent.sponsorship_scope != SponsorshipScope::PUBLIC &&
         intent.sponsorship_scope != SponsorshipScope::RESTRICTED) ||
        (intent.requested_fee_mode != FeeMode::PAYMASTER &&
         intent.requested_fee_mode != FeeMode::AUTO) ||
        (intent.privacy_profile != PrivacyProfile::STANDARD &&
         intent.privacy_profile != PrivacyProfile::HIGH) ||
        (intent.selection_mode != SelectionMode::LOWEST_TOTAL_COST &&
         intent.selection_mode != SelectionMode::PRIVACY_WEIGHTED)) {
        error = "PAYMASTER_INVALID_FUNDING_MODEL_OR_SCOPE";
        return false;
    }
    if (intent.user_dd_inputs.empty() || intent.user_dd_inputs.size() > MAX_PAYMENT_INTENT_INPUTS ||
        intent.user_input_proofs.size() != intent.user_dd_inputs.size() ||
        user_output_keys.size() != intent.user_dd_inputs.size()) {
        error = "PAYMASTER_INVALID_INTENT_INPUT_COUNT";
        return false;
    }
    if (!ValidateIntentRecipients(intent, error)) return false;
    if ((!intent.user_dd_change_script.empty() && !IsP2TR(intent.user_dd_change_script)) ||
        intent.expires_at <= now || TimeDeltaExceeds(intent.expires_at, now, MAX_QUOTE_TTL_SECONDS)) {
        error = "PAYMASTER_INVALID_INTENT_PAYMENT";
        return false;
    }
    if (!ValidateSponsorshipBinding(intent.funding_model, intent.sponsorship_scope,
                                    0, DDCents{0}, intent.sponsorship_authorization_hash, error,
                                    intent.UsesMerchantVoucher())) {
        return false;
    }
    std::set<COutPoint> unique_inputs;
    for (size_t i = 0; i < intent.user_dd_inputs.size(); ++i) {
        if (intent.user_dd_inputs[i].IsNull() ||
            !unique_inputs.insert(intent.user_dd_inputs[i]).second ||
            intent.user_input_proofs[i].outpoint != intent.user_dd_inputs[i] ||
            intent.user_input_proofs[i].signature.size() != 64 ||
            !user_output_keys[i].IsFullyValid()) {
            error = "PAYMASTER_INVALID_USER_INPUT_PROOF";
            return false;
        }
    }
    for (size_t i = 0; i < intent.user_dd_inputs.size(); ++i) {
        if (!user_output_keys[i].VerifySchnorr(GetUserInputControlHash(intent, intent.user_dd_inputs[i]),
                                               intent.user_input_proofs[i].signature)) {
            error = "PAYMASTER_INVALID_USER_INPUT_SIGNATURE";
            return false;
        }
    }
    error.clear();
    return true;
}

bool ValidatePaymasterQuote(const PaymasterQuote& quote,
                            const PaymentIntent& intent,
                            const ProviderPolicy& policy,
                            const XOnlyPubKey& provider_identity_key,
                            DDCents maximum_service_fee,
                            int64_t now,
                            std::string& error)
{
    if (!ValidateQuoteBinding(quote, intent, provider_identity_key, error)) return false;
    if (quote.policy_hash != GetProviderPolicyHash(policy) ||
        policy.UsesMerchantVouchers() != (intent.UsesMerchantVoucher())) {
        error = "PAYMASTER_QUOTE_BINDING_MISMATCH";
        return false;
    }
    if (quote.network_fee.value > policy.maximum_network_fee.value) {
        error = "PAYMASTER_INVALID_QUOTE_LIMITS";
        return false;
    }
    if (!ValidateQuoteResources(quote, policy.quote_ttl, now, error)) return false;
    std::string fee_error;
    const auto expected_fee = EvaluateServiceFee(policy, quote.funding_model,
                                                 intent.recipient_amount, fee_error);
    if (!expected_fee || quote.fee_rate_bps != ProviderServiceFeeRate(policy, quote.funding_model) ||
        !(quote.service_fee == expected_fee->service_fee) || quote.service_fee.value < 0 ||
        maximum_service_fee.value < 0 || quote.service_fee.value > maximum_service_fee.value) {
        error = expected_fee ? "PAYMASTER_QUOTE_FEE_MISMATCH" : fee_error;
        return false;
    }
    return ValidateQuoteTransactionAndSignature(quote, provider_identity_key, error);
}

bool ValidatePaymasterQuoteForClient(const PaymasterQuote& quote,
                                     const PaymentIntent& intent,
                                     const OfferTerms& offer,
                                     const XOnlyPubKey& provider_identity_key,
                                     DDCents maximum_service_fee,
                                     int64_t now,
                                     std::string& error)
{
    if (!ValidateQuoteBinding(quote, intent, provider_identity_key, error)) return false;
    if (quote.offer_id != offer.offer_id || quote.policy_hash != offer.policy_hash ||
        quote.funding_model != offer.funding_model || quote.sponsorship_scope != offer.scope) {
        error = "PAYMASTER_QUOTE_BINDING_MISMATCH";
        return false;
    }
    if (intent.recipient_amount.value < offer.min_payment.value ||
        intent.recipient_amount.value > offer.max_payment.value) {
        error = "PAYMASTER_INVALID_QUOTE_LIMITS";
        return false;
    }
    if (!ValidateQuoteResources(quote, MAX_QUOTE_TTL_SECONDS, now, error)) return false;
    const uint32_t expected_rate = offer.funding_model == FundingModel::USER_PAID ? offer.fee_rate_bps : 0;
    const auto computed_fee = ComputePaymasterFee(
        intent.recipient_amount, expected_rate,
        offer.maximum_user_paid_service_fee);
    const DDCents expected_fee = offer.funding_model == FundingModel::SPONSORED ? DDCents{0} : computed_fee.value_or(DDCents{-1});
    std::string binding_error;
    if (!computed_fee || quote.fee_rate_bps != expected_rate ||
        !(quote.service_fee == expected_fee) || maximum_service_fee.value < 0 ||
        quote.service_fee.value > maximum_service_fee.value ||
        !ValidateSponsorshipBinding(quote.funding_model, quote.sponsorship_scope,
                                    quote.fee_rate_bps, quote.service_fee,
                                    quote.sponsorship_authorization_hash, binding_error,
                                    intent.UsesMerchantVoucher())) {
        error = binding_error.empty() ? "PAYMASTER_QUOTE_FEE_MISMATCH" : binding_error;
        return false;
    }
    return ValidateQuoteTransactionAndSignature(quote, provider_identity_key, error);
}

bool PreflightProviderQuoteRequest(
    const PaymasterQuoteRequest& request,
    const ProviderPolicy& policy,
    const std::vector<CollaborativeInput>& user_inputs,
    const CChainParams& chain_params,
    const CCoinsViewCache& coins,
    int64_t now,
    ProviderQuotePreflightResult& result,
    std::string& error)
{
    result = {};
    const PaymentIntent& intent = request.intent;
    if (intent.AllowsFeeReplacement() &&
        (chain_params.GetChainType() != ChainType::REGTEST ||
         !MoneyRange(intent.maximum_replacement_fee.value) ||
         intent.maximum_replacement_fee.value <= MIN_PAYMASTER_TX_FEE ||
         intent.maximum_replacement_fee.value > policy.maximum_network_fee.value)) {
        error = "PAYMASTER_REPLACEMENT_FEE_LIMIT";
        return false;
    }
    if (!ValidateProviderPolicy(policy, error)) return false;
    if (intent.IsSponsoredBatch()) {
        if (!intent.IsCanonicalBatch() && chain_params.GetChainType() != ChainType::REGTEST) {
            error = "PAYMASTER_BATCH_REGTEST_ONLY";
            return false;
        }
        if (!ValidatePaymentBatch(intent.batch_recipients, chain_params, error)) return false;
    }
    if (now <= 0 || intent.policy_hash != GetProviderPolicyHash(policy) ||
        !PolicyAllowsFundingModel(policy, intent.funding_model) ||
        policy.sponsorship_scope != intent.sponsorship_scope ||
        policy.UsesMerchantVouchers() != (IsMerchantVoucherDirectProtocolVersion(request.version)) ||
        user_inputs.size() != intent.user_dd_inputs.size()) {
        error = "PAYMASTER_INVALID_QUOTE_BUILD_PARAMETERS";
        return false;
    }
    for (size_t index = 0; index < user_inputs.size(); ++index) {
        if (user_inputs[index].outpoint != intent.user_dd_inputs[index]) {
            error = "PAYMASTER_INVALID_USER_QUOTE_INPUT";
            return false;
        }
    }
    const uint256& expected_genesis = chain_params.GenesisBlock().GetHash();
    const auto order{SigningOrderForDirectVersion(request.version)};
    if (!ValidateQuoteRequestEnvelope(request, expected_genesis, now, order, error)) {
        return false;
    }

    ProviderQuotePreflightResult candidate;
    if (!ValidateCollaborativeUserDDInputs(user_inputs, coins,
                                           candidate.user_inputs, error) ||
        !ValidatePaymentIntent(intent, expected_genesis, now,
                               candidate.user_inputs.output_keys, order, error)) {
        return false;
    }

    const auto fee_plan = EvaluateServiceFee(policy, intent.funding_model,
                                             intent.recipient_amount, error);
    if (!fee_plan) return false;
    if (fee_plan->total_user_charge.value >
        candidate.user_inputs.total_dd_amount) {
        error = "PAYMASTER_INSUFFICIENT_USER_DD";
        return false;
    }
    candidate.user_change = candidate.user_inputs.total_dd_amount -
                            fee_plan->total_user_charge.value;
    const CAmount minimum_dd =
        GetMinimumDDOutput(chain_params.GetDigiDollarParams());
    if ((candidate.user_change == 0) != intent.user_dd_change_script.empty() ||
        (candidate.user_change > 0 &&
         (candidate.user_change < minimum_dd ||
          candidate.user_change > MAX_DD_OUTPUT_CENTS))) {
        error = "PAYMASTER_USER_CHANGE_MISMATCH";
        return false;
    }

    candidate.fee_plan = *fee_plan;
    result = std::move(candidate);
    error.clear();
    return true;
}

bool BuildQuoteTransferParameters(
    const PaymentIntent& intent,
    const PaymasterQuote& quote,
    const std::vector<CollaborativeInput>& user_inputs,
    CAmount user_dd_total,
    CAmount provider_dgb_total,
    CollaborativeTransferParams& transfer,
    std::string& error)
{
    transfer = {};
    CollaborativeTransferParams candidate;
    candidate.inputs = user_inputs;
    if (quote.reserved_carrier) {
        candidate.inputs.push_back({quote.reserved_carrier->outpoint,
                                    MakeTransactionRef(quote.reserved_carrier->creating_tx),
                                    InputRole::PROVIDER_CARRIER});
    }
    for (const VerifiedDGBInput& input : quote.reserved_dgb_inputs) {
        candidate.inputs.push_back({input.outpoint, MakeTransactionRef(input.creating_tx),
                                    InputRole::PROVIDER_DGB});
    }

    if (intent.recipient_amount.value > user_dd_total || quote.service_fee.value < 0 ||
        quote.service_fee.value > user_dd_total - intent.recipient_amount.value) {
        error = "PAYMASTER_USER_DD_CONSERVATION";
        return false;
    }
    const CAmount user_change = user_dd_total - intent.recipient_amount.value - quote.service_fee.value;
    if (intent.IsSponsoredBatch()) {
        if (!ValidateIntentRecipients(intent, error)) return false;
        for (const auto& recipient : intent.batch_recipients) {
            candidate.dd_outputs.push_back({recipient.script_pub_key, recipient.amount.value, DDOutputRole::RECIPIENT});
        }
    } else {
        candidate.dd_outputs.push_back(
            {intent.recipient_script, intent.recipient_amount.value, DDOutputRole::RECIPIENT});
    }
    if (user_change > 0) {
        if (intent.user_dd_change_script.empty()) {
            error = "PAYMASTER_USER_CHANGE_MISMATCH";
            return false;
        }
        candidate.dd_outputs.push_back(
            {intent.user_dd_change_script, user_change, DDOutputRole::USER_CHANGE});
    } else if (!intent.user_dd_change_script.empty()) {
        error = "PAYMASTER_USER_CHANGE_MISMATCH";
        return false;
    }

    std::optional<CollaborativeDDOutput> fee_output;
    if (!GetQuoteServiceFeeOutput(quote, fee_output, error)) return false;
    if (fee_output) candidate.dd_outputs.push_back(*fee_output);

    if (quote.network_fee.value <= 0 || quote.network_fee.value > provider_dgb_total) {
        error = "PAYMASTER_DGB_CONSERVATION";
        return false;
    }
    const CAmount dgb_change = provider_dgb_total - quote.network_fee.value;
    if (dgb_change > 0) {
        if (!quote.dgb_change_script) {
            error = "PAYMASTER_DGB_CHANGE_MISMATCH";
            return false;
        }
        candidate.dgb_outputs.emplace_back(dgb_change, *quote.dgb_change_script);
    } else if (quote.dgb_change_script) {
        error = "PAYMASTER_DGB_CHANGE_MISMATCH";
        return false;
    }
    candidate.fee_rate = 1;
    transfer = std::move(candidate);
    error.clear();
    return true;
}

bool ApplyQuoteFeeReplacement(const PaymentIntent& intent, const PaymasterQuote& quote,
                              CMutableTransaction& transaction, std::string& error)
{
    if (!intent.AllowsFeeReplacement()) return true;
    if (transaction.vin.empty() || transaction.vout.size() < 3 || !quote.dgb_change_script ||
        transaction.nVersion != MakeDigiDollarVersion(::DD_TX_TRANSFER) || transaction.nLockTime != 0 ||
        !MoneyRange(quote.network_fee.value) || quote.network_fee.value < MIN_PAYMASTER_TX_FEE ||
        !MoneyRange(intent.maximum_replacement_fee.value) || intent.maximum_replacement_fee.value <= quote.network_fee.value) {
        error = "PAYMASTER_REPLACEMENT_ORIGINAL_TEMPLATE";
        return false;
    }
    const auto& change = transaction.vout[transaction.vout.size() - 2];
    const CAmount extra_fee = intent.maximum_replacement_fee.value - quote.network_fee.value;
    if (change.scriptPubKey != *quote.dgb_change_script || !IsStandardPaymasterDGBChange(change) ||
        extra_fee > change.nValue || !IsStandardPaymasterDGBChange(CTxOut{change.nValue - extra_fee, change.scriptPubKey})) {
        error = "PAYMASTER_REPLACEMENT_DGB_CHANGE";
        return false;
    }
    transaction.vin.front().nSequence = MAX_BIP125_RBF_SEQUENCE;
    error.clear();
    return true;
}

uint256 GetPaymasterFeeReplacementApprovalHash(const PaymasterFeeReplacementApproval& approval,
                                              const COutPoint& input)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Fee Replacement Approval v1");
    hasher << approval.version << approval.genesis_hash << approval.provider_id << approval.session_id
           << approval.original_template_commitment << approval.terms << approval.replacement_commitment
           << approval.expires_at << input;
    return hasher.GetSHA256();
}

uint256 GetPaymasterFeeReplacementApprovalId(const PaymasterFeeReplacementApproval& approval)
{
    HashWriter hasher = TaggedHash("DigiByte Paymaster Fee Replacement Approval ID v1");
    return (hasher << approval).GetSHA256();
}

bool ValidatePaymasterFeeReplacementApproval(const PaymasterFeeReplacementApproval& approval,
    const PaymentIntent& intent, const PaymasterQuote& quote, const CollaborativePSBTTemplate& original,
    int64_t now, CollaborativePSBTTemplate& replacement, std::string& error)
{
    replacement = {};
    if (approval.version != PaymasterFeeReplacementApproval::CURRENT_VERSION ||
        approval.genesis_hash.IsNull() || approval.genesis_hash != intent.genesis_hash || approval.genesis_hash != quote.genesis_hash ||
        approval.provider_id.IsNull() || approval.provider_id != intent.provider_id || approval.provider_id != quote.provider_id ||
        approval.session_id.IsNull() || approval.session_id != intent.session_id ||
        approval.original_template_commitment.IsNull() || approval.original_template_commitment != quote.template_commitment ||
        quote.intent_hash != GetPaymentIntentHash(intent) ||
        !PaymentIntentMatchesSigningOrder(intent, CollaborativeSigningOrder::PROVIDER_FIRST) ||
        !IsPaymasterAuthorizationCurrent(approval.expires_at, now) ||
        TimeDeltaExceeds(approval.expires_at, now, MAX_QUOTE_TTL_SECONDS) ||
        intent.user_dd_inputs.empty() || intent.user_dd_inputs.size() > MAX_PAYMENT_INTENT_INPUTS ||
        approval.input_approvals.size() != intent.user_dd_inputs.size()) {
        error = "PAYMASTER_REPLACEMENT_APPROVAL_BINDING";
        return false;
    }

    CollaborativePSBTTemplate candidate;
    uint256 commitment;
    if (!BuildPaymasterFeeReplacement(intent, quote, original, approval.terms, candidate, commitment, error)) return false;
    if (commitment != approval.replacement_commitment || original.input_roles.size() < intent.user_dd_inputs.size()) {
        error = "PAYMASTER_REPLACEMENT_APPROVAL_BINDING";
        return false;
    }
    for (size_t index{0}; index < intent.user_dd_inputs.size(); ++index) {
        const auto& input = intent.user_dd_inputs[index];
        const auto& proof = approval.input_approvals[index];
        CTxOut prevout;
        int witness_version;
        std::vector<unsigned char> program;
        if (proof.outpoint != input || proof.signature.size() != 64 ||
            original.psbt.tx->vin[index].prevout != input || original.input_roles[index] != InputRole::USER_DD ||
            !original.psbt.GetInputUTXO(prevout, static_cast<int>(index)) ||
            !prevout.scriptPubKey.IsWitnessProgram(witness_version, program) || witness_version != 1 || program.size() != 32 ||
            !XOnlyPubKey{program}.VerifySchnorr(GetPaymasterFeeReplacementApprovalHash(approval, input), proof.signature)) {
            error = "PAYMASTER_REPLACEMENT_INVALID_INPUT_APPROVAL";
            return false;
        }
    }
    replacement = std::move(candidate);
    error.clear();
    return true;
}

std::optional<DGBSatoshis> EstimateProviderQuoteNetworkFee(
    const PaymentIntent& intent,
    const ProviderQuotePreflightResult& preflight,
    const ProviderQuoteBuildParameters& parameters,
    const CFeeRate& rate,
    DGBSatoshis maximum_fee,
    std::string& error)
{
    const CScript taproot_placeholder{CScript{} << OP_1 << std::vector<unsigned char>(32)};
    PaymasterQuote shape;
    shape.reserved_carrier = parameters.reserved_carrier;
    shape.reserved_dgb_inputs = parameters.reserved_dgb_inputs;
    shape.service_fee = preflight.fee_plan.service_fee;
    shape.network_fee = DGBSatoshis{MIN_PAYMASTER_TX_FEE};
    shape.dgb_change_script = taproot_placeholder;
    if (preflight.fee_plan.output_kind == FeeOutputKind::CARRIER_SUCCESSOR) shape.carrier_return_script = taproot_placeholder;
    if (preflight.fee_plan.output_kind == FeeOutputKind::PROVIDER_OUTPUT) shape.provider_fee_script = taproot_placeholder;

    CAmount dgb_total{0};
    for (const VerifiedDGBInput& input : parameters.reserved_dgb_inputs) {
        if (!MoneyRange(input.value.value) || input.value.value > MAX_MONEY - dgb_total) {
            error = "PAYMASTER_INVALID_QUOTE_DGB_INPUT";
            return std::nullopt;
        }
        dgb_total += input.value.value;
    }
    CollaborativeTransferParams transfer;
    if (!BuildQuoteTransferParameters(intent, shape, parameters.user_inputs,
            preflight.user_inputs.total_dd_amount, dgb_total, transfer, error)) return std::nullopt;
    return CalculatePaymasterNetworkFee(EstimateCollaborativeTransferVSize(transfer), rate, maximum_fee, error);
}

bool BuildUnsignedProviderQuote(
    const PaymasterQuoteRequest& request,
    const ProviderPolicy& policy,
    const ProviderQuoteBuildParameters& parameters,
    const CChainParams& chain_params,
    const CCoinsViewCache& coins,
    ProviderQuoteBuildResult& result,
    std::string& error)
{
    PaymasterQuote empty_quote;
    CollaborativePSBTTemplate empty_template;
    result.quote = std::move(empty_quote);
    result.trusted_template = std::move(empty_template);
    const PaymentIntent& intent = request.intent;
    if (parameters.quote_id.IsNull() ||
        parameters.created_at <= 0 || parameters.expires_at <= parameters.created_at ||
        parameters.retry_until < parameters.expires_at ||
        TimeDeltaExceeds(parameters.retry_until, parameters.created_at, DEFAULT_RETRY_SECONDS)) {
        error = "PAYMASTER_INVALID_QUOTE_BUILD_PARAMETERS";
        return false;
    }
    ProviderQuotePreflightResult preflight;
    if (!PreflightProviderQuoteRequest(
            request, policy, parameters.user_inputs, chain_params, coins,
            parameters.created_at, preflight, error)) {
        return false;
    }
    if (TimeDeltaExceeds(parameters.expires_at, parameters.created_at,
                         policy.quote_ttl)) {
        error = "PAYMASTER_INVALID_QUOTE_BUILD_PARAMETERS";
        return false;
    }

    const ServiceFeePlan& fee_plan = preflight.fee_plan;
    const bool carrier_fee = fee_plan.output_kind == FeeOutputKind::CARRIER_SUCCESSOR;
    const bool provider_fee = fee_plan.output_kind == FeeOutputKind::PROVIDER_OUTPUT;
    if (parameters.reserved_carrier.has_value() != carrier_fee ||
        parameters.carrier_return_script.has_value() != carrier_fee ||
        parameters.provider_fee_script.has_value() != provider_fee ||
        (parameters.reserved_carrier && !ValidCarrier(*parameters.reserved_carrier)) ||
        parameters.reserved_dgb_inputs.empty()) {
        error = "PAYMASTER_INVALID_QUOTE_FEE_SLOT";
        return false;
    }

    CAmount dgb_total{0};
    std::set<COutPoint> provider_outpoints;
    for (const VerifiedDGBInput& input : parameters.reserved_dgb_inputs) {
        if (!ValidDGBInput(input) || !provider_outpoints.insert(input.outpoint).second ||
            input.value.value > std::numeric_limits<CAmount>::max() - dgb_total) {
            error = "PAYMASTER_INVALID_QUOTE_DGB_INPUT";
            return false;
        }
        dgb_total += input.value.value;
    }
    if (parameters.reserved_carrier &&
        !provider_outpoints.insert(parameters.reserved_carrier->outpoint).second) {
        error = "PAYMASTER_INVALID_QUOTE_CARRIER";
        return false;
    }
    if (parameters.network_fee.value <= 0 ||
        parameters.network_fee.value > policy.maximum_network_fee.value ||
        parameters.network_fee.value > dgb_total) {
        error = "PAYMASTER_INVALID_QUOTE_NETWORK_FEE";
        return false;
    }

    PaymasterQuote quote;
    quote.genesis_hash = intent.genesis_hash;
    quote.provider_id = intent.provider_id;
    quote.quote_id = parameters.quote_id;
    quote.intent_hash = GetPaymentIntentHash(intent);
    quote.offer_id = intent.offer_id;
    quote.policy_hash = intent.policy_hash;
    quote.funding_model = intent.funding_model;
    quote.sponsorship_scope = intent.sponsorship_scope;
    quote.sponsorship_authorization_hash = intent.sponsorship_authorization_hash;
    quote.fee_rate_bps = ProviderServiceFeeRate(policy, intent.funding_model);
    quote.service_fee = fee_plan.service_fee;
    quote.reserved_carrier = parameters.reserved_carrier;
    quote.reserved_dgb_inputs = parameters.reserved_dgb_inputs;
    quote.carrier_return_script = parameters.carrier_return_script;
    quote.provider_fee_script = parameters.provider_fee_script;
    quote.dgb_change_script = parameters.dgb_change_script;
    quote.network_fee = parameters.network_fee;
    quote.created_at = parameters.created_at;
    quote.expires_at = parameters.expires_at;
    quote.retry_until = parameters.retry_until;

    CollaborativeTransferParams transfer;
    if (!BuildQuoteTransferParameters(
            intent, quote, parameters.user_inputs,
            preflight.user_inputs.total_dd_amount, dgb_total, transfer, error)) {
        return false;
    }
    auto built = intent.IsSponsoredBatch()
        ? BuildUnsignedCollaborativeTransfer(transfer, chain_params, coins, intent.batch_recipients,
              intent.IsCanonicalBatch() ? intent.funding_model : FundingModel::SPONSORED)
        : BuildUnsignedCollaborativeTransfer(transfer, chain_params, coins);
    if (!built.success) {
        error = built.error;
        return false;
    }
    if (!ApplyQuoteFeeReplacement(intent, quote, built.tx, error)) return false;
    quote.unsigned_transaction = built.tx;
    quote.unsigned_txid = CTransaction{built.tx}.GetHash();

    CollaborativePSBTTemplate trusted;
    if (!CreateCollaborativePSBTTemplate(built.tx, transfer.inputs, trusted, error)) return false;
    quote.template_commitment = GetCollaborativeTemplateCommitment(intent, quote, trusted);
    result.quote = std::move(quote);
    result.trusted_template = std::move(trusted);
    error.clear();
    return true;
}

bool ValidatePaymasterResult(const PaymasterResult& result,
                             const uint256& expected_genesis,
                             const PaymasterId& expected_provider,
                             const uint256& expected_commit_key,
                             const XOnlyPubKey& provider_identity_key,
                             uint64_t minimum_sequence,
                             std::string& error)
{
    if (result.version != PaymasterResult::CURRENT_VERSION || result.genesis_hash != expected_genesis ||
        result.provider_id != expected_provider || result.provider_id != GetPaymasterId(provider_identity_key) ||
        result.commit_key != expected_commit_key) {
        error = "PAYMASTER_RESULT_BINDING_MISMATCH";
        return false;
    }
    if (!ValidatePaymasterResultShape(result, error)) return false;
    if (result.result_sequence < minimum_sequence) {
        error = "PAYMASTER_INVALID_RESULT_SEQUENCE";
        return false;
    }
    if (!provider_identity_key.VerifySchnorr(GetPaymasterResultSignatureHash(result),
                                             result.identity_signature)) {
        error = "PAYMASTER_INVALID_RESULT_SIGNATURE";
        return false;
    }
    error.clear();
    return true;
}

bool ValidatePaymasterResultShape(const PaymasterResult& result, std::string& error)
{
    if (result.version != PaymasterResult::CURRENT_VERSION || result.genesis_hash.IsNull() ||
        result.provider_id.IsNull() || result.commit_key.IsNull() || result.result_sequence == 0 ||
        result.updated_at <= 0) {
        error = "PAYMASTER_INVALID_RESULT_SEQUENCE";
        return false;
    }
    if (result.status != PaymasterResultStatus::NO_FINAL_COMMIT &&
        result.status != PaymasterResultStatus::USER_PSBT_ACCEPTED &&
        result.status != PaymasterResultStatus::FINAL_COMMITTED &&
        result.status != PaymasterResultStatus::BROADCAST_ATTEMPTED &&
        result.status != PaymasterResultStatus::SLOT_UNAVAILABLE &&
        result.status != PaymasterResultStatus::REJECTED) {
        error = "PAYMASTER_INVALID_RESULT_STATUS";
        return false;
    }
    const bool has_all_final = result.txid && result.raw_transaction_hash && result.final_transaction;
    const bool has_any_final = result.txid || result.raw_transaction_hash || result.final_transaction;
    const bool requires_final = result.status == PaymasterResultStatus::FINAL_COMMITTED ||
                                result.status == PaymasterResultStatus::BROADCAST_ATTEMPTED;
    if ((has_any_final && !has_all_final) || requires_final != has_all_final) {
        error = "PAYMASTER_INVALID_RESULT_ARTIFACTS";
        return false;
    }
    if (has_all_final) {
        const CTransaction transaction{*result.final_transaction};
        if (transaction.GetHash() != *result.txid || transaction.GetWitnessHash() != *result.raw_transaction_hash) {
            error = "PAYMASTER_INVALID_RESULT_TRANSACTION";
            return false;
        }
    }
    if (result.identity_signature.size() != 64) {
        error = "PAYMASTER_INVALID_RESULT_SIGNATURE";
        return false;
    }
    error.clear();
    return true;
}

} // namespace DigiDollar::Paymaster
