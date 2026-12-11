// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Deterministic transaction layout and value-conservation tests. */

#include <boost/test/unit_test.hpp>

#include <chainparams.h>
#include <coins.h>
#include <consensus/digidollar.h>
#include <consensus/params.h>
#include <digidollar/validation.h>
#include <key.h>
#include <paymaster/protocol.h>
#include <paymaster/reservation.h>
#include <paymaster/txbuilder.h>
#include <paymaster/validation.h>
#include <paymaster/wire.h>
#include <policy/feerate.h>
#include <script/interpreter.h>
#include <streams.h>
#include <test/util/setup_common.h>
#include <util/rbf.h>
#include <version.h>

namespace {

using namespace DigiDollar::Paymaster;

CScript NewP2TRScript()
{
    CKey key;
    key.MakeNewKey(true);
    const auto tweaked = XOnlyPubKey{key.GetPubKey()}.CreateTapTweak(nullptr);
    BOOST_REQUIRE(tweaked.has_value());
    return CScript{} << OP_1 << ToByteVector(tweaked->first);
}

CTransactionRef MakeDDSource(CAmount amount, uint32_t nonce,
                             const CScript& script)
{
    CMutableTransaction tx;
    tx.SetDigiDollarType(::DD_TX_TRANSFER);
    tx.vin.emplace_back(COutPoint{uint256::ONE, nonce});
    tx.vout.emplace_back(0, script);
    tx.vout.emplace_back(0, CScript{} << OP_RETURN << std::vector<unsigned char>{'D', 'D'}
                                      << CScriptNum(DD_TX_TRANSFER) << CScriptNum(amount));
    return MakeTransactionRef(std::move(tx));
}

CTransactionRef MakeDDSource(CAmount amount, uint32_t nonce)
{
    return MakeDDSource(amount, nonce, NewP2TRScript());
}

CTransactionRef MakeDGBSource(CAmount amount, uint32_t nonce)
{
    CMutableTransaction tx;
    tx.nVersion = 2;
    tx.vin.emplace_back(COutPoint{uint256::ONE, nonce});
    tx.vout.emplace_back(amount, NewP2TRScript());
    return MakeTransactionRef(std::move(tx));
}

struct CollaborativeFixture : BasicTestingSetup {
    CCoinsView base;
    CCoinsViewCache coins{&base};
    CTransactionRef user_dd{MakeDDSource(2000, 1)};
    CTransactionRef carrier{MakeDDSource(100, 2)};
    CTransactionRef provider_dgb{MakeDGBSource(COIN, 3)};

    CollaborativeFixture()
    {
        coins.AddCoin(COutPoint{user_dd->GetHash(), 0}, Coin{user_dd->vout[0], 500, false}, false);
        coins.AddCoin(COutPoint{carrier->GetHash(), 0}, Coin{carrier->vout[0], 500, false}, false);
        coins.AddCoin(COutPoint{provider_dgb->GetHash(), 0}, Coin{provider_dgb->vout[0], 500, false}, false);
    }

    CollaborativeTransferParams ValidParams() const
    {
        CollaborativeTransferParams params;
        params.inputs = {
            {COutPoint{user_dd->GetHash(), 0}, user_dd, InputRole::USER_DD},
            {COutPoint{carrier->GetHash(), 0}, carrier, InputRole::PROVIDER_CARRIER},
            {COutPoint{provider_dgb->GetHash(), 0}, provider_dgb, InputRole::PROVIDER_DGB},
        };
        params.dd_outputs = {
            {NewP2TRScript(), 1000, DDOutputRole::RECIPIENT},
            {NewP2TRScript(), 995, DDOutputRole::USER_CHANGE},
            {NewP2TRScript(), 105, DDOutputRole::CARRIER_SUCCESSOR},
        };
        params.dgb_outputs = {CTxOut{9 * COIN / 10, CScript{} << OP_TRUE}};
        params.fee_rate = 100000;
        return params;
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(paymaster_txbuilder_tests, CollaborativeFixture)

BOOST_AUTO_TEST_CASE(estimated_miner_fee_rounds_up_and_respects_floor_and_cap)
{
    std::string error;
    constexpr DGBSatoshis ceiling{20'000'000};
    const auto small = CalculatePaymasterNetworkFee(250, CFeeRate{1'000}, ceiling, error);
    BOOST_REQUIRE_MESSAGE(small.has_value(), error);
    BOOST_CHECK_EQUAL(small->value, MIN_PAYMASTER_TX_FEE);
    const auto rounded = CalculatePaymasterNetworkFee(2001, CFeeRate{5'000'001}, ceiling, error);
    BOOST_REQUIRE_MESSAGE(rounded.has_value(), error);
    BOOST_CHECK_EQUAL(rounded->value, 10'005'003);
    BOOST_CHECK(!CalculatePaymasterNetworkFee(2001, CFeeRate{5'000'001}, DGBSatoshis{10'005'002}, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_NETWORK_FEE_CAP_TOO_LOW");
    BOOST_CHECK(!CalculatePaymasterNetworkFee(250, CFeeRate{0}, ceiling, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_NETWORK_FEE_ESTIMATE_UNAVAILABLE");
    BOOST_CHECK(!CalculatePaymasterNetworkFee(0, CFeeRate{1'000}, ceiling, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_NETWORK_FEE_SIZE_INVALID");
}

BOOST_AUTO_TEST_CASE(builds_fixed_unsigned_carrier_transfer)
{
    const auto params = ValidParams();
    const auto first = BuildUnsignedCollaborativeTransfer(params, Params(), coins);
    const auto second = BuildUnsignedCollaborativeTransfer(params, Params(), coins);

    BOOST_REQUIRE_MESSAGE(first.success, first.error);
    BOOST_REQUIRE_MESSAGE(second.success, second.error);
    BOOST_CHECK(CTransaction{first.tx} == CTransaction{second.tx});
    BOOST_CHECK_EQUAL(first.miner_fee, COIN / 10);
    BOOST_CHECK_EQUAL(first.tx.vin.size(), 3U);
    BOOST_CHECK_EQUAL(first.tx.vout.size(), 5U);
    BOOST_CHECK(first.tx.IsDigiDollar());
}

BOOST_AUTO_TEST_CASE(fee_replacement_changes_only_provider_dgb_change_across_variants)
{
    auto params = ValidParams();
    CKey client_key, provider_key, provider_identity;
    client_key.MakeNewKey(true);
    provider_key.MakeNewKey(true);
    provider_identity.MakeNewKey(true);
    const auto tweaked = XOnlyPubKey{client_key.GetPubKey()}.CreateTapTweak(nullptr);
    BOOST_REQUIRE(tweaked.has_value());
    const auto payment_source = MakeDDSource(2000, 4, CScript{} << OP_1 << ToByteVector(tweaked->first));
    const COutPoint client_input{payment_source->GetHash(), 0};
    coins.AddCoin(client_input, Coin{payment_source->vout[0], 500, false}, false);
    params.inputs.front() = {client_input, payment_source, InputRole::USER_DD};
    const auto provider_tweak = XOnlyPubKey{provider_key.GetPubKey()}.CreateTapTweak(nullptr);
    BOOST_REQUIRE(provider_tweak.has_value());
    CMutableTransaction funding{*provider_dgb};
    funding.vout.front().scriptPubKey = CScript{} << OP_1 << ToByteVector(provider_tweak->first);
    const auto funding_source = MakeTransactionRef(funding);
    const COutPoint funding_input{funding_source->GetHash(), 0};
    coins.AddCoin(funding_input, Coin{funding_source->vout[0], 500, false}, false);
    params.inputs.erase(params.inputs.begin() + 1);
    params.inputs.back() = {funding_input, funding_source, InputRole::PROVIDER_DGB};
    params.dd_outputs.pop_back();
    params.dd_outputs.back().amount = 1000;
    params.dgb_outputs.front().scriptPubKey = NewP2TRScript();
    auto root = BuildUnsignedCollaborativeTransfer(params, Params(), coins);
    BOOST_REQUIRE_MESSAGE(root.success, root.error);

    PaymentIntent intent;
    intent.version = PaymentIntent::PROVIDER_FIRST_VERSION | FEE_REPLACEMENT_VERSION_FLAG;
    intent.genesis_hash = Params().GenesisBlock().GetHash();
    const XOnlyPubKey provider_identity_key{provider_identity.GetPubKey()};
    intent.provider_id = GetPaymasterId(provider_identity_key);
    intent.request_id = "550e8400-e29b-41d4-a716-446655441217";
    intent.session_id = uint256S("02");
    intent.client_nonce = uint256S("03");
    intent.expires_at = 105;
    intent.user_dd_inputs = {client_input};
    intent.maximum_replacement_fee = DGBSatoshis{root.miner_fee + 50'000};
    intent.recipient_script = params.dd_outputs.front().script_pub_key;
    intent.recipient_amount = DDCents{params.dd_outputs.front().amount};
    BOOST_CHECK(PaymentIntentMatchesSigningOrder(intent, CollaborativeSigningOrder::PROVIDER_FIRST));
    BOOST_CHECK(!PaymentIntentMatchesSigningOrder(intent, CollaborativeSigningOrder::USER_FIRST));
    CDataStream signed_terms{SER_NETWORK, ::PROTOCOL_VERSION};
    signed_terms << intent;
    PaymentIntent decoded;
    signed_terms >> decoded;
    BOOST_REQUIRE(signed_terms.empty());
    BOOST_CHECK(decoded.maximum_replacement_fee == intent.maximum_replacement_fee);
    BOOST_CHECK(GetPaymentIntentCoreHash(decoded) == GetPaymentIntentCoreHash(intent));
    ++decoded.maximum_replacement_fee.value;
    BOOST_CHECK(GetPaymentIntentCoreHash(decoded) != GetPaymentIntentCoreHash(intent));
    PaymasterQuote quote;
    quote.genesis_hash = intent.genesis_hash;
    quote.provider_id = intent.provider_id;
    quote.quote_id = uint256S("04");
    quote.intent_hash = GetPaymentIntentHash(intent);
    quote.created_at = 90;
    quote.expires_at = 105;
    quote.retry_until = 170;
    quote.network_fee = DGBSatoshis{root.miner_fee};
    quote.reserved_dgb_inputs = {{funding_input, funding, DGBSatoshis{funding.vout.at(0).nValue}}};
    quote.dgb_change_script = params.dgb_outputs.front().scriptPubKey;
    std::string error;
    BOOST_REQUIRE_MESSAGE(ApplyQuoteTransactionLimits(intent, quote, root.tx, error), error);
    BOOST_CHECK_EQUAL(root.tx.vin.front().nSequence, MAX_BIP125_RBF_SEQUENCE);
    quote.unsigned_transaction = root.tx;
    quote.unsigned_txid = CTransaction{root.tx}.GetHash();
    CollaborativePSBTTemplate source;
    BOOST_REQUIRE_MESSAGE(CreateCollaborativePSBTTemplate(root.tx, params.inputs, source, error), error);
    quote.template_commitment = GetCollaborativeTemplateCommitment(intent, quote, source);
    quote.identity_signature.resize(64);
    BOOST_REQUIRE(provider_identity.SignSchnorr(GetPaymasterQuoteSignatureHash(quote),
        quote.identity_signature, nullptr, uint256{}));

    PaymasterFeeReplacementTerms terms{quote.unsigned_txid, quote.network_fee,
        DGBSatoshis{root.miner_fee + 10'000}, intent.maximum_replacement_fee};
    CollaborativePSBTTemplate first;
    uint256 first_commitment;
    BOOST_REQUIRE_MESSAGE(BuildPaymasterFeeReplacement(intent, quote, source, terms,
        first, first_commitment, error), error);
    BOOST_REQUIRE(first.psbt.tx.has_value());
    BOOST_CHECK(first.psbt.tx->vin == root.tx.vin);
    BOOST_CHECK(first.psbt.tx->vout.front() == root.tx.vout.front());
    BOOST_CHECK(first.psbt.tx->vout.back() == root.tx.vout.back());
    const size_t change = root.tx.vout.size() - 2;
    BOOST_CHECK_EQUAL(first.psbt.tx->vout[change].nValue, root.tx.vout[change].nValue - 10'000);

    PaymasterFeeReplacementApproval approval;
    approval.genesis_hash = intent.genesis_hash;
    approval.provider_id = intent.provider_id;
    approval.session_id = intent.session_id;
    approval.original_template_commitment = quote.template_commitment;
    approval.terms = terms;
    approval.replacement_commitment = first_commitment;
    approval.expires_at = 110;
    approval.input_approvals.push_back({client_input, std::vector<unsigned char>(64)});
    const uint256 empty_merkle_root;
    BOOST_REQUIRE(client_key.SignSchnorr(GetPaymasterFeeReplacementApprovalHash(approval, client_input),
        approval.input_approvals.front().signature, &empty_merkle_root, uint256{}));
    CollaborativePSBTTemplate approved;
    BOOST_REQUIRE_MESSAGE(ValidatePaymasterFeeReplacementApproval(approval, intent, quote, source, 100, approved, error), error);
    BOOST_CHECK(CTransaction{*approved.psbt.tx}.GetHash() == CTransaction{*first.psbt.tx}.GetHash());
    auto provider_psbt = approved.psbt;
    const auto sign_input = [&](PartiallySignedTransaction& psbt, unsigned int input, const CKey& key) {
        const auto txdata = PrecomputePSBTData(psbt);
        ScriptExecutionData execution;
        execution.m_annex_init = true;
        execution.m_annex_present = false;
        uint256 sighash;
        BOOST_REQUIRE(SignatureHashSchnorr(sighash, execution, CTransaction{*psbt.tx}, input,
            SIGHASH_DEFAULT, SigVersion::TAPROOT, txdata, MissingDataBehavior::FAIL));
        std::vector<unsigned char> signature(64);
        BOOST_REQUIRE(key.SignSchnorr(sighash, signature, &empty_merkle_root, uint256{}));
        psbt.inputs[input].final_script_witness.stack = {std::move(signature)};
        psbt.inputs[input].sighash_type.reset();
    };
    const auto bytes = [](const auto&... items) {
        CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
        (stream << ... << items);
        const auto data = MakeUCharSpan(stream);
        return std::vector<unsigned char>(data.begin(), data.end());
    };
    sign_input(provider_psbt, 1, provider_key);
    PaymasterFeeReplacementResponse response;
    response.genesis_hash = approval.genesis_hash;
    response.provider_id = approval.provider_id;
    response.session_id = approval.session_id;
    response.approval_id = GetPaymasterFeeReplacementApprovalId(approval);
    response.signed_at = 103;
    response.provider_psbt = bytes(provider_psbt);
    BOOST_REQUIRE(provider_identity.SignSchnorr(GetPaymasterFeeReplacementResponseHash(response),
        response.identity_signature, nullptr, uint256{}));
    PartiallySignedTransaction verified;
    BOOST_REQUIRE_MESSAGE(ValidatePaymasterFeeReplacementResponse(response, approval, intent, quote, source,
        provider_identity_key, 120, verified, error), error);
    BOOST_CHECK(verified.inputs.front().final_script_witness.IsNull());
    PaymasterFeeReplacementHistory history;
    history.commit_key = GetPaymasterCommitKey(quote.provider_id, intent.client_nonce, quote.intent_hash,
        quote.quote_id, quote.template_commitment);
    history.variants.push_back({approval, response, {}});
    std::vector<uint256> variants;
    BOOST_REQUIRE_MESSAGE(ValidatePaymasterFeeReplacementHistory(history, intent, quote, source,
        provider_identity_key, 120, variants, error), error);
    BOOST_REQUIRE_EQUAL(variants.size(), 1U);
    BOOST_CHECK(variants.front() == CTransaction{*first.psbt.tx}.GetHash());

    // Either party's signature may outlive its signing deadline. Historical
    // accounting still requires both exact inputs and the retained provider witness.
    ProviderFirstSignatureResponse original_response;
    original_response.genesis_hash = intent.genesis_hash;
    original_response.provider_id = intent.provider_id;
    original_response.request_id = intent.request_id;
    original_response.session_id = intent.session_id;
    original_response.authorization_id = uint256S("05");
    original_response.signed_at = 100;
    auto original_provider_psbt = source.psbt;
    sign_input(original_provider_psbt, 1, provider_key);
    original_response.provider_psbt = bytes(original_provider_psbt);
    BOOST_REQUIRE(provider_identity.SignSchnorr(GetProviderFirstResponseSignatureHash(original_response),
        original_response.identity_signature, nullptr, uint256{}));

    PaymasterQuoteRequest request;
    request.version = PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION;
    request.intent = intent;
    PaymasterQuoteResponse quote_response;
    quote_response.version = request.version;
    quote_response.request_id = intent.request_id;
    quote_response.session_id = intent.session_id;
    quote_response.quote = quote;
    ProviderAttempt attempt;
    attempt.version = ProviderAttempt::PROVIDER_FIRST_VERSION;
    attempt.session_id = intent.session_id;
    attempt.provider_id = quote.provider_id;
    attempt.provider_identity_key = provider_identity_key;
    attempt.client_nonce = intent.client_nonce;
    attempt.intent_hash = quote.intent_hash;
    attempt.quote_id = quote.quote_id;
    attempt.template_commitment = quote.template_commitment;
    attempt.unsigned_txid = quote.unsigned_txid;
    attempt.commit_key = history.commit_key;
    attempt.quote_expires_at = quote.expires_at;
    attempt.retry_until = quote.retry_until;
    attempt.quote_request = bytes(request);
    attempt.signed_quote = bytes(quote_response);
    attempt.unsigned_psbt = bytes(source.psbt);
    attempt.unsigned_transaction = bytes(root.tx);
    attempt.input_roles = {ReservationRole::USER_DD, ReservationRole::PROVIDER_DGB};
    attempt.provider_signed_at = attempt.updated_at = original_response.signed_at;
    attempt.provider_signed_result = bytes(original_response);
    BOOST_REQUIRE_MESSAGE(BuildProviderAuthorizationManifest(intent, quote, source, uint256S("06"),
        attempt.provider_manifest, error), error);

    sign_input(verified, 0, client_key);
    CMutableTransaction final;
    BOOST_REQUIRE(FinalizeAndExtractPSBT(verified, final));
    ProviderCommitRecord commit;
    commit.version = ProviderCommitRecord::FEE_REPLACEMENT_VERSION;
    commit.commit_key = attempt.commit_key;
    commit.provider_id = attempt.provider_id;
    commit.quote_id = quote.quote_id;
    commit.template_commitment = quote.template_commitment;
    commit.final_txid = attempt.final_txid = CTransaction{final}.GetHash();
    commit.raw_transaction_hash = CTransaction{final}.GetWitnessHash();
    commit.final_transaction = attempt.final_transaction = bytes(final);
    commit.provider_inputs = {funding_input};
    commit.committed_at = 120;
    commit.retry_until = attempt.retry_until;
    commit.replacement_authorization = bytes(approval, response);
    CDataStream row{bytes(commit), SER_DISK, ::PROTOCOL_VERSION};
    ProviderCommitRecord decoded_commit;
    row >> decoded_commit;
    BOOST_REQUIRE(row.empty());
    ProviderCommitArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(ValidateProviderCommitArtifacts(attempt, decoded_commit, artifacts, error), error);
    BOOST_CHECK(artifacts.network_fee == terms.network_fee);
    BOOST_CHECK(CTransaction{artifacts.final_transaction}.GetHash() == commit.final_txid);
    decoded_commit.replacement_authorization.push_back(1);
    BOOST_CHECK(!ValidateProviderCommitArtifacts(attempt, decoded_commit, artifacts, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REPLACEMENT_COMMIT_ENCODING");

    history.variants.push_back(history.variants.front());
    BOOST_CHECK(!ValidatePaymasterFeeReplacementHistory(history, intent, quote, source,
        provider_identity_key, 120, variants, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REPLACEMENT_HISTORY_BINDING");
    response.provider_psbt.back() ^= 1;
    BOOST_CHECK(!ValidatePaymasterFeeReplacementResponse(response, approval, intent, quote, source,
        provider_identity_key, 120, verified, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REPLACEMENT_RESPONSE_BINDING");
    BOOST_CHECK(!ValidatePaymasterFeeReplacementApproval(approval, intent, quote, source, 110, approved, error));
    ++approval.expires_at;
    BOOST_CHECK(!ValidatePaymasterFeeReplacementApproval(approval, intent, quote, source, 100, approved, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REPLACEMENT_INVALID_INPUT_APPROVAL");

    const auto first_txid = CTransaction{*first.psbt.tx}.GetHash();
    terms.predecessor_txid = first_txid;
    terms.predecessor_fee = terms.network_fee;
    terms.network_fee.value += 10'000;
    CollaborativePSBTTemplate second;
    uint256 second_commitment;
    BOOST_REQUIRE_MESSAGE(BuildPaymasterFeeReplacement(intent, quote, source, terms,
        second, second_commitment, error), error);
    BOOST_CHECK(second.psbt.tx->vin == root.tx.vin);
    BOOST_CHECK_EQUAL(second.psbt.tx->vout[change].nValue, root.tx.vout[change].nValue - 20'000);
    BOOST_CHECK(first_commitment != second_commitment);

    terms.maximum_network_fee.value = terms.network_fee.value - 1;
    BOOST_CHECK(!BuildPaymasterFeeReplacement(intent, quote, source, terms, second, second_commitment, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REPLACEMENT_FEE_LIMIT");
    terms.maximum_network_fee = intent.maximum_replacement_fee;
    terms.network_fee.value = terms.predecessor_fee.value;
    BOOST_CHECK(!BuildPaymasterFeeReplacement(intent, quote, source, terms, second, second_commitment, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REPLACEMENT_FEE_LIMIT");
    auto excessive = intent;
    excessive.maximum_replacement_fee.value = COIN - 1;
    auto excess_template = root.tx;
    BOOST_CHECK(!ApplyQuoteTransactionLimits(excessive, quote, excess_template, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REPLACEMENT_DGB_CHANGE");
    terms.network_fee.value = terms.predecessor_fee.value + 10'000;
    terms.predecessor_txid = quote.unsigned_txid;
    BOOST_CHECK(!BuildPaymasterFeeReplacement(intent, quote, source, terms, second, second_commitment, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REPLACEMENT_PREDECESSOR");

    auto expiring_quote = quote;
    BOOST_REQUIRE(DigiDollar::SetTransferExpiryHeight(expiring_quote.unsigned_transaction, 1080));
    auto reconstructed = root.tx;
    BOOST_REQUIRE_MESSAGE(ApplyQuoteTransactionLimits(intent, expiring_quote, reconstructed, error), error);
    BOOST_CHECK_EQUAL(reconstructed.nVersion, MakeDigiDollarVersion(::DD_TX_TRANSFER, DigiDollar::TRANSFER_EXPIRY_FLAG));
    BOOST_CHECK_EQUAL(reconstructed.vin.front().nSequence, 0x80000438U);
    expiring_quote.unsigned_txid = CTransaction{reconstructed}.GetHash();
    CollaborativePSBTTemplate expiring_source;
    BOOST_REQUIRE_MESSAGE(CreateCollaborativePSBTTemplate(reconstructed, params.inputs, expiring_source, error), error);
    expiring_quote.template_commitment = GetCollaborativeTemplateCommitment(intent, expiring_quote, expiring_source);
    terms.predecessor_txid = expiring_quote.unsigned_txid;
    terms.predecessor_fee = quote.network_fee;
    terms.network_fee.value = quote.network_fee.value + 10'000;
    BOOST_REQUIRE_MESSAGE(BuildPaymasterFeeReplacement(intent, expiring_quote, expiring_source, terms,
        first, first_commitment, error), error);
    BOOST_CHECK(first.psbt.tx->vin == reconstructed.vin);
    BOOST_CHECK_EQUAL(first.psbt.tx->nVersion, reconstructed.nVersion);

    ++reconstructed.vin.front().nSequence;
    BOOST_CHECK(!ApplyQuoteTransactionLimits(intent, expiring_quote, reconstructed, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_TRANSFER_EXPIRY_ENCODING");

}

BOOST_AUTO_TEST_CASE(binds_public_batch_to_ordered_recipient_outputs)
{
    auto params = ValidParams();
    params.inputs.erase(params.inputs.begin() + 1);
    const std::vector<PaymentBatchRecipient> recipients{
        {NewP2TRScript(), DDCents{100}},
        {NewP2TRScript(), DDCents{1400}},
    };
    params.dd_outputs = {
        {recipients[0].script_pub_key, recipients[0].amount.value, DDOutputRole::RECIPIENT},
        {recipients[1].script_pub_key, recipients[1].amount.value, DDOutputRole::RECIPIENT},
        {NewP2TRScript(), 500, DDOutputRole::USER_CHANGE},
    };
    const auto result = BuildUnsignedCollaborativeTransfer(params, Params(), coins, recipients);
    BOOST_REQUIRE_MESSAGE(result.success, result.error);
    BOOST_CHECK_EQUAL(result.miner_fee, COIN / 10);
    const CTransaction tx{result.tx};
    for (uint32_t index{0}; index < recipients.size(); ++index) {
        CAmount amount{0};
        BOOST_REQUIRE(DigiDollar::ExtractDDAmountFromTransaction(tx, COutPoint{tx.GetHash(), index}, amount));
        BOOST_CHECK_EQUAL(amount, recipients[index].amount.value);
        BOOST_CHECK(tx.vout[index].scriptPubKey == recipients[index].script_pub_key);
    }
    PaymentIntent intent;
    intent.version = PaymentIntent::SPONSORED_BATCH_VERSION;
    intent.recipient_amount = DDCents{1500};
    intent.batch_recipients = recipients;
    intent.user_dd_change_script = params.dd_outputs.back().script_pub_key;
    PaymasterQuote quote;
    quote.unsigned_transaction = result.tx;
    quote.dgb_change_script = params.dgb_outputs.front().scriptPubKey;
    std::string error;
    BOOST_REQUIRE_MESSAGE(ValidateSponsoredBatchQuoteOutputs(intent, quote, error), error);
    auto tampered = quote;
    std::swap(tampered.unsigned_transaction.vout[0], tampered.unsigned_transaction.vout[1]);
    BOOST_CHECK(!ValidateSponsoredBatchQuoteOutputs(intent, tampered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BATCH_RECIPIENT_OUTPUT");

    BOOST_CHECK_EQUAL(BuildUnsignedCollaborativeTransfer(params, Params(), coins).error, "PAYMASTER_RECIPIENT_COUNT");
    std::swap(params.dd_outputs[0], params.dd_outputs[1]);
    BOOST_CHECK_EQUAL(BuildUnsignedCollaborativeTransfer(params, Params(), coins, recipients).error,
                      "PAYMASTER_BATCH_RECIPIENT_OUTPUT");
    params.dd_outputs.erase(params.dd_outputs.begin());
    BOOST_CHECK_EQUAL(BuildUnsignedCollaborativeTransfer(params, Params(), coins, recipients).error,
                      "PAYMASTER_RECIPIENT_COUNT");
}

BOOST_AUTO_TEST_CASE(validates_batch_limits_before_using_wallet_inputs)
{
    std::string error;
    std::vector<PaymentBatchRecipient> recipients{
        {NewP2TRScript(), DDCents{MAX_DD_OUTPUT_CENTS - 100}},
        {NewP2TRScript(), DDCents{100}},
    };
    const auto at_limit = ValidatePaymentBatch(recipients, Params(), error);
    BOOST_REQUIRE_MESSAGE(at_limit.has_value(), error);
    BOOST_CHECK_EQUAL(at_limit->value, MAX_DD_OUTPUT_CENTS);
    recipients[1].amount = DDCents{101};
    BOOST_CHECK(!ValidatePaymentBatch(recipients, Params(), error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BATCH_TOTAL");
    recipients[1].amount = DDCents{99};
    BOOST_CHECK(!ValidatePaymentBatch(recipients, Params(), error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BATCH_INVALID_RECIPIENT");
    recipients[1] = recipients[0];
    BOOST_CHECK(!ValidatePaymentBatch(recipients, Params(), error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BATCH_DUPLICATE_RECIPIENT");

    recipients.clear();
    for (size_t index{0}; index < 16; ++index) {
        recipients.push_back({NewP2TRScript(), DDCents{32768}});
    }
    recipients.push_back({NewP2TRScript(), DDCents{32767}});
    recipients.push_back({NewP2TRScript(), DDCents{8388608}});
    BOOST_CHECK_MESSAGE(ValidatePaymentBatch(recipients, Params(), error).has_value(), error);
    recipients.push_back({NewP2TRScript(), DDCents{100}});
    BOOST_CHECK(!ValidatePaymentBatch(recipients, Params(), error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_METADATA_TOO_LARGE");
    recipients.resize(MAX_PAYMENT_BATCH_RECIPIENTS + 1);
    BOOST_CHECK(!ValidatePaymentBatch(recipients, Params(), error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BATCH_RECIPIENT_COUNT");
}

BOOST_AUTO_TEST_CASE(rejects_prevout_not_matching_creating_transaction)
{
    auto params = ValidParams();
    params.inputs[0].creating_tx = carrier;
    const auto result = BuildUnsignedCollaborativeTransfer(params, Params(), coins);
    BOOST_CHECK(!result.success);
    BOOST_CHECK_EQUAL(result.error, "PAYMASTER_INVALID_CREATING_TRANSACTION");
}

BOOST_AUTO_TEST_CASE(rejects_dd_conservation_failure)
{
    auto params = ValidParams();
    params.dd_outputs[1].amount = 994;
    const auto result = BuildUnsignedCollaborativeTransfer(params, Params(), coins);
    BOOST_CHECK(!result.success);
    BOOST_CHECK_EQUAL(result.error, "PAYMASTER_DD_CONSERVATION");
}

BOOST_AUTO_TEST_CASE(rejects_sub_minimum_user_change)
{
    auto params = ValidParams();
    params.dd_outputs[1].amount = 99;
    params.dd_outputs[0].amount = 1896;
    const auto result = BuildUnsignedCollaborativeTransfer(params, Params(), coins);
    BOOST_CHECK(!result.success);
    BOOST_CHECK_EQUAL(result.error, "PAYMASTER_INVALID_DD_OUTPUT");
}

BOOST_AUTO_TEST_CASE(rejects_underfunded_miner_fee)
{
    auto params = ValidParams();
    params.dgb_outputs[0].nValue += 1;
    const auto result = BuildUnsignedCollaborativeTransfer(params, Params(), coins);
    BOOST_CHECK(!result.success);
    BOOST_CHECK_EQUAL(result.error, "PAYMASTER_INSUFFICIENT_MINER_FEE");
}

BOOST_AUTO_TEST_CASE(rejects_unknown_input_and_output_roles)
{
    auto params = ValidParams();
    params.inputs[0].role = static_cast<InputRole>(0xff);
    auto result = BuildUnsignedCollaborativeTransfer(params, Params(), coins);
    BOOST_CHECK(!result.success);
    BOOST_CHECK_EQUAL(result.error, "PAYMASTER_INVALID_INPUT_ROLE");

    params = ValidParams();
    params.dd_outputs[0].role = static_cast<DDOutputRole>(0xff);
    result = BuildUnsignedCollaborativeTransfer(params, Params(), coins);
    BOOST_CHECK(!result.success);
    BOOST_CHECK_EQUAL(result.error, "PAYMASTER_INVALID_DD_OUTPUT_ROLE");
}

BOOST_AUTO_TEST_CASE(validates_exact_user_dd_inputs_against_chainstate)
{
    const CollaborativeInput valid{
        COutPoint{user_dd->GetHash(), 0}, user_dd, InputRole::USER_DD};
    ValidatedUserDDInputs validated;
    std::string error;
    BOOST_REQUIRE_MESSAGE(
        ValidateCollaborativeUserDDInputs({valid}, coins, validated, error),
        error);
    BOOST_CHECK_EQUAL(validated.total_dd_amount, 2000);
    BOOST_REQUIRE_EQUAL(validated.output_keys.size(), 1U);
    BOOST_CHECK(validated.output_keys.front().IsFullyValid());

    BOOST_CHECK(!ValidateCollaborativeUserDDInputs({}, coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_NO_INPUTS");

    auto wrong_role = valid;
    wrong_role.role = InputRole::PROVIDER_CARRIER;
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {wrong_role}, coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_INPUT_ROLE");

    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {valid, valid}, coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DUPLICATE_INPUT");

    auto missing_tx = valid;
    missing_tx.creating_tx.reset();
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {missing_tx}, coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CREATING_TRANSACTION");

    auto wrong_hash = valid;
    wrong_hash.creating_tx = carrier;
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {wrong_hash}, coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CREATING_TRANSACTION");

    auto bad_index = valid;
    bad_index.outpoint.n = 99;
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {bad_index}, coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CREATING_TRANSACTION");

    const CTransactionRef absent = MakeDDSource(300, 101);
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {{COutPoint{absent->GetHash(), 0}, absent, InputRole::USER_DD}},
        coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PREVOUT_MISMATCH");
}

BOOST_AUTO_TEST_CASE(rejects_nonexact_coin_coinbase_amount_and_p2tr)
{
    ValidatedUserDDInputs validated;
    std::string error;

    const CTransactionRef mismatched = MakeDDSource(300, 102);
    const COutPoint mismatched_outpoint{mismatched->GetHash(), 0};
    coins.AddCoin(mismatched_outpoint,
                  Coin{CTxOut{1, mismatched->vout[0].scriptPubKey}, 500, false}, false);
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {{mismatched_outpoint, mismatched, InputRole::USER_DD}},
        coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PREVOUT_MISMATCH");

    const CTransactionRef coinbase_coin = MakeDDSource(300, 103);
    const COutPoint coinbase_outpoint{coinbase_coin->GetHash(), 0};
    coins.AddCoin(coinbase_outpoint,
                  Coin{coinbase_coin->vout[0], 500, true}, false);
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {{coinbase_outpoint, coinbase_coin, InputRole::USER_DD}},
        coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PREVOUT_MISMATCH");

    CMutableTransaction coinbase_source;
    coinbase_source.SetDigiDollarType(::DD_TX_TRANSFER);
    coinbase_source.vin.emplace_back(COutPoint{});
    coinbase_source.vout.emplace_back(0, NewP2TRScript());
    coinbase_source.vout.emplace_back(
        0, CScript{} << OP_RETURN << std::vector<unsigned char>{'D', 'D'}
                     << CScriptNum(DD_TX_TRANSFER) << CScriptNum(300));
    const CTransactionRef coinbase_tx =
        MakeTransactionRef(std::move(coinbase_source));
    const COutPoint coinbase_tx_outpoint{coinbase_tx->GetHash(), 0};
    coins.AddCoin(coinbase_tx_outpoint,
                  Coin{coinbase_tx->vout[0], 500, false}, false);
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {{coinbase_tx_outpoint, coinbase_tx, InputRole::USER_DD}},
        coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PREVOUT_MISMATCH");

    const CTransactionRef zero_dd = MakeDDSource(0, 104);
    const COutPoint zero_outpoint{zero_dd->GetHash(), 0};
    coins.AddCoin(zero_outpoint, Coin{zero_dd->vout[0], 500, false}, false);
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {{zero_outpoint, zero_dd, InputRole::USER_DD}},
        coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_DD_INPUT");

    const CScript invalid_p2tr =
        CScript{} << OP_1 << std::vector<unsigned char>(32, 0xff);
    const CTransactionRef bad_key = MakeDDSource(300, 105, invalid_p2tr);
    const COutPoint bad_key_outpoint{bad_key->GetHash(), 0};
    coins.AddCoin(bad_key_outpoint,
                  Coin{bad_key->vout[0], 500, false}, false);
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {{bad_key_outpoint, bad_key, InputRole::USER_DD}},
        coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_DD_INPUT");

    const CTransactionRef spent = MakeDDSource(300, 106);
    const COutPoint spent_outpoint{spent->GetHash(), 0};
    coins.AddCoin(spent_outpoint, Coin{spent->vout[0], 500, false}, false);
    BOOST_REQUIRE(coins.SpendCoin(spent_outpoint));
    BOOST_CHECK(!ValidateCollaborativeUserDDInputs(
        {{spent_outpoint, spent, InputRole::USER_DD}},
        coins, validated, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PREVOUT_MISMATCH");
}

BOOST_AUTO_TEST_CASE(provider_quote_builder_reconstructs_signed_client_template)
{
    CKey user_key;
    CKey provider_identity_key;
    user_key.MakeNewKey(true);
    provider_identity_key.MakeNewKey(true);
    const auto user_tweak = XOnlyPubKey{user_key.GetPubKey()}.CreateTapTweak(nullptr);
    BOOST_REQUIRE(user_tweak);
    const CScript user_script = CScript{} << OP_1 << ToByteVector(user_tweak->first);
    CMutableTransaction user_source;
    user_source.SetDigiDollarType(::DD_TX_TRANSFER);
    user_source.vin.emplace_back(COutPoint{uint256::ONE, 90});
    user_source.vout.emplace_back(0, user_script);
    user_source.vout.emplace_back(0, CScript{} << OP_RETURN
                                               << std::vector<unsigned char>{'D', 'D'}
                                               << CScriptNum(DD_TX_TRANSFER)
                                               << CScriptNum(2000));
    const CTransactionRef user_prev = MakeTransactionRef(std::move(user_source));
    const COutPoint user_outpoint{user_prev->GetHash(), 0};
    coins.AddCoin(user_outpoint, Coin{user_prev->vout[0], 500, false}, false);

    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.sponsorship_scope = SponsorshipScope::PUBLIC;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{1000000};
    policy.maximum_network_fee = DGBSatoshis{COIN / 10};
    const int64_t now{100000};
    PaymasterQuoteRequest request;
    request.intent.genesis_hash = Params().GenesisBlock().GetHash();
    request.intent.provider_id = GetPaymasterId(XOnlyPubKey{provider_identity_key.GetPubKey()});
    request.intent.request_id = "550e8400-e29b-41d4-a716-446655440090";
    request.intent.session_id = uint256S("91");
    request.intent.client_nonce = uint256S("92");
    request.intent.canonical_request_hash = uint256S("9201");
    request.intent.user_dd_inputs = {user_outpoint};
    request.intent.recipient_script = NewP2TRScript();
    request.intent.recipient_amount = DDCents{1000};
    request.intent.user_dd_change_script = NewP2TRScript();
    request.intent.offer_id = uint256S("93");
    request.intent.funding_model = FundingModel::USER_PAID;
    request.intent.sponsorship_scope = SponsorshipScope::PUBLIC;
    request.intent.policy_hash = GetProviderPolicyHash(policy);
    request.intent.expires_at = now + 60;
    UserInputControlProof proof;
    proof.outpoint = user_outpoint;
    proof.signature.resize(64);
    const uint256 empty_merkle_root;
    BOOST_REQUIRE(user_key.SignSchnorr(GetUserInputControlHash(request.intent, user_outpoint),
                                       proof.signature, &empty_merkle_root, uint256{}));
    request.intent.user_input_proofs.push_back(proof);

    const std::vector<CollaborativeInput> user_inputs{
        {user_outpoint, user_prev, InputRole::USER_DD}};
    ProviderQuotePreflightResult preflight;
    std::string error;
    BOOST_REQUIRE_MESSAGE(PreflightProviderQuoteRequest(
                              request, policy, user_inputs, Params(), coins,
                              now, preflight, error),
                          error);
    BOOST_CHECK_EQUAL(preflight.user_inputs.total_dd_amount, 2000);
    BOOST_CHECK_EQUAL(preflight.user_inputs.output_keys.size(), 1U);
    BOOST_CHECK_EQUAL(preflight.fee_plan.service_fee.value, 5);
    BOOST_CHECK_EQUAL(preflight.user_change, 995);

    ProviderQuoteBuildParameters parameters;
    parameters.quote_id = uint256S("94");
    parameters.user_inputs = user_inputs;
    parameters.reserved_carrier = VerifiedDDCarrier{
        COutPoint{carrier->GetHash(), 0}, CMutableTransaction{*carrier}, DDCents{100}};
    parameters.reserved_dgb_inputs = {VerifiedDGBInput{
        COutPoint{provider_dgb->GetHash(), 0}, CMutableTransaction{*provider_dgb},
        DGBSatoshis{COIN}}};
    parameters.carrier_return_script = NewP2TRScript();
    parameters.dgb_change_script = NewP2TRScript();
    parameters.network_fee = DGBSatoshis{COIN / 10};
    parameters.created_at = now;
    parameters.expires_at = now + policy.quote_ttl;
    parameters.retry_until = now + DEFAULT_RETRY_SECONDS;

    ProviderQuoteBuildResult built;
    BOOST_REQUIRE_MESSAGE(BuildUnsignedProviderQuote(
                              request, policy, parameters, Params(), coins, built, error),
                          error);
    BOOST_CHECK_EQUAL(built.quote.service_fee.value, 5);
    BOOST_CHECK_EQUAL(built.trusted_template.input_roles.size(), 3U);
    BOOST_CHECK(built.quote.unsigned_txid == CTransaction{built.quote.unsigned_transaction}.GetHash());
    built.quote.identity_signature.resize(64);
    BOOST_REQUIRE(provider_identity_key.SignSchnorr(
        GetPaymasterQuoteSignatureHash(built.quote), built.quote.identity_signature,
        nullptr, uint256{}));
    BOOST_REQUIRE_MESSAGE(ValidatePaymasterQuote(
                              built.quote, request.intent, policy,
                              XOnlyPubKey{provider_identity_key.GetPubKey()},
                              DDCents{5}, now, error),
                          error);

    parameters.dgb_change_script.reset();
    BOOST_CHECK(!BuildUnsignedProviderQuote(
        request, policy, parameters, Params(), coins, built, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DGB_CHANGE_MISMATCH");

    auto invalid_request = request;
    invalid_request.version = 0;
    BOOST_CHECK(!PreflightProviderQuoteRequest(
        invalid_request, policy, user_inputs, Params(), coins, now,
        preflight, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_QUOTE_REQUEST");

    invalid_request = request;
    invalid_request.intent.genesis_hash = uint256S("ff");
    BOOST_CHECK(!PreflightProviderQuoteRequest(
        invalid_request, policy, user_inputs, Params(), coins, now,
        preflight, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_QUOTE_REQUEST");

    invalid_request = request;
    invalid_request.intent.user_input_proofs[0].signature[0] ^= 1;
    BOOST_CHECK(!PreflightProviderQuoteRequest(
        invalid_request, policy, user_inputs, Params(), coins, now,
        preflight, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_USER_INPUT_SIGNATURE");

    invalid_request = request;
    invalid_request.intent.recipient_amount = DDCents{1991};
    invalid_request.intent.user_input_proofs[0].signature.resize(64);
    BOOST_REQUIRE(user_key.SignSchnorr(
        GetUserInputControlHash(invalid_request.intent, user_outpoint),
        invalid_request.intent.user_input_proofs[0].signature,
        &empty_merkle_root, uint256{}));
    BOOST_CHECK(!PreflightProviderQuoteRequest(
        invalid_request, policy, user_inputs, Params(), coins, now,
        preflight, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INSUFFICIENT_USER_DD");

    invalid_request = request;
    invalid_request.intent.user_dd_change_script.clear();
    invalid_request.intent.user_input_proofs[0].signature.resize(64);
    BOOST_REQUIRE(user_key.SignSchnorr(
        GetUserInputControlHash(invalid_request.intent, user_outpoint),
        invalid_request.intent.user_input_proofs[0].signature,
        &empty_merkle_root, uint256{}));
    BOOST_CHECK(!PreflightProviderQuoteRequest(
        invalid_request, policy, user_inputs, Params(), coins, now,
        preflight, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_USER_CHANGE_MISMATCH");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_CASE(marked_dd_transfer_expiry_is_inclusive_and_explicitly_activated)
{
    Consensus::Params params;
    CMutableTransaction tx;
    tx.SetDigiDollarType(::DD_TX_TRANSFER);
    tx.vin.resize(1);
    BOOST_CHECK(!DigiDollar::SetTransferExpiryHeight(tx, 0));
    BOOST_CHECK(!DigiDollar::SetTransferExpiryHeight(tx, 500'000'000));
    BOOST_REQUIRE(DigiDollar::SetTransferExpiryHeight(tx, 1080));
    BOOST_CHECK_EQUAL(tx.vin.front().nSequence, 0x80000438U);
    const auto height = DigiDollar::GetTransferExpiryHeight(CTransaction{tx});
    BOOST_REQUIRE(height.has_value());
    BOOST_CHECK_EQUAL(*height, 1080);
    BOOST_CHECK(DigiDollar::CheckTransferExpiry(params, 1081, CTransaction{tx}) == nullptr);
    params.dd_transfer_expiry_height = 1070;
    BOOST_CHECK(DigiDollar::CheckTransferExpiry(params, 1069, CTransaction{tx}) == nullptr);
    BOOST_CHECK(DigiDollar::CheckTransferExpiry(params, 1080, CTransaction{tx}) == nullptr);
    BOOST_CHECK_EQUAL(DigiDollar::CheckTransferExpiry(params, 1081, CTransaction{tx}), "bad-dd-expired");

    for (const uint32_t sequence : {0x80000000U, 0x80000000U | 500'000'000U, 1080U}) {
        tx.vin.front().nSequence = sequence;
        BOOST_CHECK_EQUAL(DigiDollar::CheckTransferExpiry(params, 1080, CTransaction{tx}), "bad-dd-expiry-encoding");
    }
    tx.vin.front().nSequence = 0x80000438U;
    tx.nLockTime = 1;
    BOOST_CHECK_EQUAL(DigiDollar::CheckTransferExpiry(params, 1080, CTransaction{tx}), "bad-dd-expiry-encoding");
    tx.SetDigiDollarType(::DD_TX_TRANSFER);
    BOOST_CHECK(DigiDollar::CheckTransferExpiry(params, 1081, CTransaction{tx}) == nullptr);
}

BOOST_AUTO_TEST_CASE(marked_expiry_maturity_requires_unspent_funding_and_active_schedule)
{
    using namespace DigiDollar::Paymaster;
    const COutPoint funding{uint256S("ad11"), 0};
    const CTxOut previous_output{1000, CScript{} << OP_TRUE};
    CMutableTransaction tx;
    tx.SetDigiDollarType(::DD_TX_TRANSFER);
    tx.vin.emplace_back(funding);
    BOOST_REQUIRE(DigiDollar::SetTransferExpiryHeight(tx, 1080));
    CollaborativePSBTTemplate trusted;
    trusted.psbt = PartiallySignedTransaction{tx};
    trusted.psbt.inputs.front().witness_utxo = previous_output;
    CCoinsView parent;
    CCoinsViewCache coins{&parent};
    coins.AddCoin(funding, Coin{previous_output, 99, false}, false);

    const uint256 one_short = uint256S("a1319");
    const uint256 exact_depth = uint256S("a1320");

    Consensus::Params consensus;
    consensus.DigiDollarHeight = 0;
    consensus.nDDActivationHeight = 650;
    consensus.dd_transfer_expiry_height = 1070;
    coins.SetBestBlock(one_short);
    BOOST_CHECK(!ProveMaturePaymasterExpiry(trusted, consensus, one_short, 1319, coins));
    BOOST_CHECK(!ProveMaturePaymasterExpiry(trusted, consensus, exact_depth, 1320, coins));
    coins.SetBestBlock(exact_depth);
    const auto proof = ProveMaturePaymasterExpiry(trusted, consensus, exact_depth, 1320, coins);
    BOOST_REQUIRE(proof);
    BOOST_CHECK_EQUAL(proof->last_valid_height, 1080);
    BOOST_CHECK(proof->tip == exact_depth);

    consensus.dd_transfer_expiry_height = 1081;
    BOOST_CHECK(!ProveMaturePaymasterExpiry(trusted, consensus, exact_depth, 1320, coins));
    consensus.dd_transfer_expiry_height = 1070;
    BOOST_REQUIRE(coins.SpendCoin(funding));
    BOOST_CHECK(!ProveMaturePaymasterExpiry(trusted, consensus, exact_depth, 1320, coins));
    coins.AddCoin(funding, Coin{previous_output, 1081, false}, false);
    BOOST_CHECK(!ProveMaturePaymasterExpiry(trusted, consensus, exact_depth, 1320, coins));
}
