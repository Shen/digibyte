// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Atomic persistence, crash-replay, budget, and recovery invariants. */

#include <boost/test/unit_test.hpp>

#include <chainparams.h>
#include <hash.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <wallet/context.h>
#include <wallet/digidollarwallet.h>
#include <wallet/rpc/paymaster_send.h>
#include <key.h>
#include <key_io.h>
#include <paymaster/error.h>
#include <paymaster/manager.h>
#include <paymaster/protocol.h>
#include <paymaster/psbt.h>
#include <paymaster/wire.h>
#include <script/descriptor.h>
#include <script/signingprovider.h>
#include <script/standard.h>
#include <streams.h>
#include <test/util/mining.h>
#include <test/util/txmempool.h>
#include <test/util/validation.h>
#include <txmempool.h>
#include <util/rbf.h>
#include <util/time.h>
#include <validation.h>
#include <validationinterface.h>
#include <wallet/paymasterapplication_internal.h>
#include <wallet/paymastercheckpoint.h>
#include <wallet/paymasterclientview.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterintegration.h>
#include <wallet/paymasterservice.h>
#include <wallet/paymasterprovider.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/paymasterstore.h>
#include <wallet/paymasterstore_internal.h>
#include <wallet/paymastersessionindex.h>
#include <wallet/rpc/paymaster.h>
#include <wallet/rpc/paymaster_internal.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/test/paymaster_chain.h>
#include <wallet/test/util.h>
#include <wallet/test/paymaster_checkpoint.h>
#include <wallet/test/wallet_test_fixture.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <set>
#include <thread>

namespace wallet::paymaster_app {
bool GetOrCreateFinalProviderResult(CWallet& wallet, PaymasterStore& store,
    const DigiDollar::Paymaster::ProviderCommitRecord& commit, int64_t now,
    DigiDollar::Paymaster::PaymasterResult& result, std::string& error);
} // namespace wallet::paymaster_app

using namespace DigiDollar::Paymaster;
using namespace wallet;
using wallet::paymaster_store::internal::MAX_PROVIDER_CAPACITY_CLEANUP_RESPONSES;
using wallet::paymaster_store::internal::MAX_PROVIDER_CAPACITY_CLEANUP_BYTES;

namespace {

class SessionIndexDatabase : public MockableDatabase
{
    class CapacityCursor : public DatabaseCursor {
        std::unique_ptr<DatabaseCursor> m_cursor;
        SessionIndexDatabase& m_database;
        bool m_sessions;
    public:
        CapacityCursor(std::unique_ptr<DatabaseCursor> cursor, SessionIndexDatabase& database, bool sessions = false)
            : m_cursor(std::move(cursor)), m_database(database), m_sessions(sessions) {}
        Status Next(DataStream& key, DataStream& value) override
        {
            const auto status = m_cursor->Next(key, value);
            if (status == Status::MORE) {
                if (m_sessions) {
                    ++m_database.session_rows;
                    m_database.session_bytes += key.size() + value.size();
                } else {
                    ++m_database.capacity_rows;
                    m_database.capacity_bytes += key.size() + value.size();
                }
            }
            return status;
        }
    };
    class Batch : public MockableBatch {
        SessionIndexDatabase& m_database;
    public:
        explicit Batch(SessionIndexDatabase& db)
            : MockableBatch(db.m_records, db.m_pass, &db.m_on_write, &db.m_refuse_write,
                            db.m_txn_pass, &db.m_fail_write_at, &db.m_write_count, &db.m_fail_commit),
              m_database(db) {}
        std::unique_ptr<DatabaseCursor> GetNewPrefixCursor(Span<const std::byte> prefix) override
        {
            DataStream expected;
            expected << DBKeys::PAYMASTER_SESSION;
            if (prefix.size() == expected.size() && std::equal(prefix.begin(), prefix.end(), expected.begin())) {
                ++m_database.session_scans;
            }
            DataStream recoveries;
            recoveries << DBKeys::PAYMASTER_ALT_RECOVERY;
            if (prefix.size() == recoveries.size() && std::equal(prefix.begin(), prefix.end(), recoveries.begin()))
                ++m_database.recovery_scans;
            return MockableBatch::GetNewPrefixCursor(prefix);
        }
        std::unique_ptr<DatabaseCursor> GetNewRangeCursor(Span<const std::byte> begin, Span<const std::byte> end) override
        {
            DataStream prefix;
            prefix << DBKeys::PAYMASTER_CAPACITY_RESPONSE;
            auto cursor = MockableBatch::GetNewRangeCursor(begin, end);
            if (begin.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), begin.begin())) {
                ++m_database.capacity_ranges;
                return std::make_unique<CapacityCursor>(std::move(cursor), m_database);
            }
            DataStream sessions;
            sessions << DBKeys::PAYMASTER_SESSION;
            if (begin.size() >= sessions.size() && std::equal(sessions.begin(), sessions.end(), begin.begin())) {
                ++m_database.session_ranges;
                return std::make_unique<CapacityCursor>(std::move(cursor), m_database, true);
            }
            return cursor;
        }
    };
public:
    size_t session_scans{0};
    size_t session_rows{0}, session_bytes{0}, session_ranges{0}, recovery_scans{0};
    size_t capacity_ranges{0};
    size_t capacity_rows{0};
    size_t capacity_bytes{0};
    std::unique_ptr<DatabaseBatch> MakeBatch(bool flush_on_close = true) override
    {
        return std::make_unique<Batch>(*this);
    }
};

struct PruneRegtestWalletTestingSetup : WalletTestingSetup {
    PruneRegtestWalletTestingSetup() : WalletTestingSetup{ChainType::REGTEST} {}
};

class ScopedRecoveryMockTime
{
public:
    explicit ScopedRecoveryMockTime(int64_t now) : m_previous{GetMockTime()}
    {
        // Drain genesis/tip notifications before installing records with
        // deliberately small synthetic timestamps.
        SyncWithValidationInterfaceQueue();
        SetMockTime(now);
    }

    ~ScopedRecoveryMockTime()
    {
        SyncWithValidationInterfaceQueue();
        SetMockTime(m_previous);
    }

private:
    const std::chrono::seconds m_previous;
};

template <typename T>
std::vector<unsigned char> SerializePaymasterTestObject(const T& object)
{
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << object;
    const auto bytes = MakeUCharSpan(stream);
    return {bytes.begin(), bytes.end()};
}

PaymasterEquivocationEvidence MakeTestEquivocationEvidence(
    const PaymasterId& provider_id,
    EquivocationKind kind,
    const uint256& semantic_key,
    std::vector<unsigned char> first_artifact,
    std::vector<unsigned char> second_artifact,
    int64_t observed_at)
{
    PaymasterEquivocationEvidence evidence;
    evidence.kind = kind;
    evidence.provider_id = provider_id;
    evidence.semantic_key = semantic_key;
    evidence.first_artifact_hash = Hash(first_artifact);
    evidence.second_artifact_hash = Hash(second_artifact);
    evidence.first_artifact = std::move(first_artifact);
    evidence.second_artifact = std::move(second_artifact);
    if (evidence.second_artifact_hash < evidence.first_artifact_hash) {
        std::swap(evidence.first_artifact_hash,
                  evidence.second_artifact_hash);
        std::swap(evidence.first_artifact, evidence.second_artifact);
    }
    evidence.observed_at = observed_at;
    evidence.evidence_id = GetEquivocationEvidenceId(
        kind, provider_id, semantic_key, evidence.first_artifact_hash,
        evidence.second_artifact_hash);
    return evidence;
}

bool CommitTestCapacitySnapshot(PaymasterStore& store,
                                const std::string& request_id,
                                const uint256& attempt_id,
                                const PaymentIntent& intent,
                                const CKey& provider_key,
                                int64_t now,
                                std::string& error,
                                const VerifiedDGBInput* capacity_input = nullptr)
{
    PaymasterCapacityRequest request;
    request.version = DigiDollar::Paymaster::PROTOCOL_VERSION;
    request.genesis_hash = intent.genesis_hash;
    request.provider_id = intent.provider_id;
    request.request_id = request_id;
    request.session_id = intent.session_id;
    request.client_nonce = intent.client_nonce;
    request.funding_model = intent.funding_model;
    request.requires_carrier = false;
    request.created_at = now;
    request.expires_at = std::min(intent.expires_at, now + 20);
    const std::vector<unsigned char> request_bytes =
        SerializePaymasterTestObject(request);
    if (!store.PrepareCapacityRequest(request_id, attempt_id, request_bytes,
                                      now, error)) {
        return false;
    }

    PaymasterCapacityProof proof;
    proof.version = DigiDollar::Paymaster::PROTOCOL_VERSION;
    proof.genesis_hash = request.genesis_hash;
    proof.provider_id = request.provider_id;
    proof.request_id = request.request_id;
    proof.session_id = request.session_id;
    proof.client_nonce = request.client_nonce;
    proof.funding_model = request.funding_model;
    proof.requires_carrier = request.requires_carrier;
    proof.snapshot_id = attempt_id;
    proof.created_at = now + 1;
    proof.expires_at = request.expires_at;
    CapacityDGBInput dgb;
    if (capacity_input) {
        dgb.input = *capacity_input;
    } else {
        CMutableTransaction creating_tx;
        creating_tx.vin.emplace_back(COutPoint{attempt_id, 0});
        creating_tx.vout.emplace_back(1000, CScript{} << OP_TRUE);
        dgb.input.outpoint = COutPoint{CTransaction{creating_tx}.GetHash(), 0};
        dgb.input.creating_tx = std::move(creating_tx);
        dgb.input.value = DGBSatoshis{1000};
    }
    dgb.control_proof.reference_block = uint256S("01");
    dgb.control_proof.expires_at = proof.expires_at;
    dgb.control_proof.signature.assign(64, 1);
    PaymasterLiquiditySlot slot;
    slot.dgb_inputs = {dgb};
    proof.liquidity_slots = {slot};
    proof.identity_signature.resize(64);
    if (!provider_key.SignSchnorr(GetCapacityProofSignatureHash(proof),
                                  proof.identity_signature, nullptr,
                                  uint256{})) {
        error = "PAYMASTER_TEST_CAPACITY_SIGNING";
        return false;
    }

    ValidatedCapacitySnapshot snapshot;
    snapshot.snapshot_id = proof.snapshot_id;
    snapshot.resource_commitment = GetCapacityResourceCommitment(proof);
    snapshot.session_id = request.session_id;
    snapshot.attempt_id = attempt_id;
    snapshot.provider_id = proof.provider_id;
    snapshot.client_nonce = proof.client_nonce;
    snapshot.request_hash = Hash(request_bytes);
    snapshot.capacity_proof = SerializePaymasterTestObject(proof);
    snapshot.created_at = proof.created_at;
    snapshot.expires_at = proof.expires_at;
    snapshot.validated_at = now + 1;
    snapshot.funding_model = proof.funding_model;
    snapshot.requires_carrier = proof.requires_carrier;
    bool equivocation{false};
    if (!store.StageCapacityProofClaimCandidate(
            attempt_id, snapshot.capacity_proof, now + 1, equivocation,
            error) ||
        equivocation) {
        if (error.empty()) {
            error = "PAYMASTER_TEST_CAPACITY_CLAIM_CANDIDATE";
        }
        return false;
    }
    return store.CommitValidatedCapacitySnapshot(
        request_id, attempt_id, snapshot, now + 1, error);
}

struct ValidClientResultArtifacts {
    CKey provider_identity_key;
    ProviderAttempt attempt;
    CMutableTransaction final_transaction;
    COutPoint user_input;
    uint256 genesis_hash;
};

bool BuildValidClientResultArtifacts(wallet::CWallet& wallet,
                                     const PaymentSession& session,
                                     const std::string& request_id,
                                     const uint256& attempt_id,
                                     int64_t now,
                                     ValidClientResultArtifacts& artifacts,
                                     std::string& error,
                                     const ProviderPolicy* provider_policy = nullptr,
                                     bool with_dd_output = false,
                                     bool rpc_binding = false,
                                     DDCents service_fee = DDCents{0},
                                     const ValidClientResultArtifacts* previous = nullptr,
                                     CollaborativeSigningOrder order = CollaborativeSigningOrder::USER_FIRST)
{
    const bool provider_first = order == CollaborativeSigningOrder::PROVIDER_FIRST;
    const auto direct_version = provider_first ? PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION : DigiDollar::Paymaster::PROTOCOL_VERSION;
    artifacts.provider_identity_key = CKey{};
    artifacts.attempt = ProviderAttempt{};
    artifacts.final_transaction = CMutableTransaction{};
    artifacts.user_input = COutPoint{};
    artifacts.genesis_hash.SetNull();
    CScript wallet_script;
    CTransactionRef user_tx;
    if (previous) {
        LOCK(wallet.cs_wallet);
        wallet_script = previous->attempt.client_manifest.recipient_script;
        user_tx = wallet.mapWallet.at(previous->user_input.hash).tx;
    } else {
        CKey wallet_key;
        wallet_key.MakeNewKey(true);
        FlatSigningProvider signing_provider;
        std::unique_ptr<Descriptor> descriptor = Parse(
            "tr(" + EncodeSecret(wallet_key) + ")", signing_provider, error,
            /*require_checksum=*/false);
        if (!descriptor) return false;
        WalletDescriptor wallet_descriptor{std::move(descriptor), 0, 0, 1, 0};
        {
            LOCK(wallet.cs_wallet);
            wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
            if (!wallet.AddWalletDescriptor(
                    wallet_descriptor, signing_provider, "", false)) {
                error = "PAYMASTER_TEST_DESCRIPTOR";
                return false;
            }
        }

        TaprootBuilder taproot;
        taproot.Finalize(XOnlyPubKey{wallet_key.GetPubKey()});
        wallet_script = GetScriptForDestination(taproot.GetOutput());
        CMutableTransaction user_previous;
        user_previous.vin.emplace_back(COutPoint{attempt_id, 1});
        user_previous.vout.emplace_back(4000, wallet_script);
        user_tx = MakeTransactionRef(std::move(user_previous));
        {
            LOCK(wallet.cs_wallet);
            if (!wallet.AddToWallet(user_tx, TxStateInMempool{})) {
                error = "PAYMASTER_TEST_WALLET_TX";
                return false;
            }
        }
    }
    CMutableTransaction provider_previous;
    provider_previous.vin.emplace_back(COutPoint{attempt_id, 2});
    provider_previous.vout.emplace_back(2000, wallet_script);
    const CTransactionRef provider_tx =
        MakeTransactionRef(std::move(provider_previous));

    CMutableTransaction transaction;
    transaction.vin.emplace_back(COutPoint{user_tx->GetHash(), 0});
    transaction.vin.emplace_back(COutPoint{provider_tx->GetHash(), 0});
    if (with_dd_output) {
        transaction.SetDigiDollarType(::DD_TX_TRANSFER);
        transaction.vout.emplace_back(0, wallet_script); // recipient
        transaction.vout.emplace_back(0, wallet_script); // equal-valued self-change
        if (service_fee.value > 0) transaction.vout.emplace_back(0, wallet_script); // provider fee
        transaction.vout.emplace_back(5500, wallet_script);
        CScript dd_amounts = CScript{} << OP_RETURN <<
            std::vector<unsigned char>{'D', 'D'} << CScriptNum(::DD_TX_TRANSFER) <<
            CScriptNum(1000) << CScriptNum(1000);
        if (service_fee.value > 0) dd_amounts << CScriptNum(service_fee.value);
        transaction.vout.emplace_back(0, dd_amounts);
    } else {
        transaction.vout.emplace_back(5500, wallet_script);
    }
    CollaborativePSBTTemplate trusted;
    if (!CreateCollaborativePSBTTemplate(
            transaction,
            {{transaction.vin[0].prevout, user_tx, InputRole::USER_DD},
             {transaction.vin[1].prevout, provider_tx, InputRole::PROVIDER_DGB}},
            trusted, error)) {
        return false;
    }

    artifacts.provider_identity_key.MakeNewKey(true);
    const XOnlyPubKey provider_identity{
        artifacts.provider_identity_key.GetPubKey()};
    const PaymasterId provider_id{GetPaymasterId(provider_identity)};
    artifacts.genesis_hash = rpc_binding ? Params().GenesisBlock().GetHash() : uint256S("53");

    PaymentIntent intent;
    if (provider_first) intent.version = PaymentIntent::PROVIDER_FIRST_VERSION;
    intent.genesis_hash = artifacts.genesis_hash;
    intent.provider_id = provider_id;
    intent.request_id = request_id;
    intent.session_id = session.session_id;
    intent.client_nonce = uint256S("5101");
    intent.canonical_request_hash = session.canonical_request_hash;
    intent.requested_fee_mode = session.fee_mode_requested;
    intent.user_dd_inputs = {transaction.vin[0].prevout};
    if (!rpc_binding) {
        intent.user_input_proofs = {
            {transaction.vin[0].prevout, std::vector<unsigned char>(64, 1)}};
    }
    intent.recipient_script = wallet_script;
    intent.recipient_amount = DDCents{1000};
    intent.user_dd_change_script = wallet_script;
    intent.offer_id = uint256S("5102");
    intent.funding_model = service_fee.value > 0 ? FundingModel::USER_PAID : FundingModel::SPONSORED;
    intent.sponsorship_scope = SponsorshipScope::PUBLIC;
    intent.policy_hash = provider_policy ? GetProviderPolicyHash(*provider_policy) : uint256S("5103");
    intent.expires_at = now + 60;

    const VerifiedDGBInput provider_input{
        transaction.vin[1].prevout, CMutableTransaction{*provider_tx},
        DGBSatoshis{2000}};
    PaymasterCapacityProof capacity_proof;
    capacity_proof.version = direct_version;
    capacity_proof.genesis_hash = intent.genesis_hash;
    capacity_proof.provider_id = intent.provider_id;
    capacity_proof.request_id = request_id;
    capacity_proof.session_id = intent.session_id;
    capacity_proof.client_nonce = intent.client_nonce;
    capacity_proof.funding_model = intent.funding_model;
    capacity_proof.requires_carrier = false;
    capacity_proof.snapshot_id = attempt_id;
    capacity_proof.created_at = now;
    capacity_proof.expires_at = now + 60;
    CapacityDGBInput capacity_input;
    capacity_input.input = provider_input;
    capacity_input.control_proof.reference_block = uint256::ONE;
    capacity_input.control_proof.expires_at = capacity_proof.expires_at;
    capacity_input.control_proof.signature.assign(64, 1);
    PaymasterLiquiditySlot capacity_slot;
    capacity_slot.dgb_inputs = {capacity_input};
    capacity_proof.liquidity_slots = {capacity_slot};
    capacity_proof.identity_signature.assign(64, 0);
    if (!artifacts.provider_identity_key.SignSchnorr(
            GetCapacityProofSignatureHash(capacity_proof),
            capacity_proof.identity_signature, nullptr, uint256{})) {
        error = "PAYMASTER_TEST_CAPACITY_SIGNING";
        return false;
    }

    PaymasterCapacityRequest capacity_request;
    capacity_request.version = direct_version;
    capacity_request.genesis_hash = intent.genesis_hash;
    capacity_request.provider_id = intent.provider_id;
    capacity_request.request_id = request_id;
    capacity_request.session_id = intent.session_id;
    capacity_request.client_nonce = intent.client_nonce;
    capacity_request.funding_model = intent.funding_model;
    capacity_request.requires_carrier = capacity_proof.requires_carrier;
    capacity_request.created_at = capacity_proof.created_at;
    capacity_request.expires_at = capacity_proof.expires_at;
    const std::vector<unsigned char> capacity_request_bytes =
        SerializePaymasterTestObject(capacity_request);

    ValidatedCapacitySnapshot capacity;
    capacity.snapshot_id = capacity_proof.snapshot_id;
    capacity.resource_commitment =
        GetCapacityResourceCommitment(capacity_proof);
    capacity.session_id = intent.session_id;
    capacity.attempt_id = attempt_id;
    capacity.provider_id = intent.provider_id;
    capacity.client_nonce = intent.client_nonce;
    capacity.request_hash = Hash(capacity_request_bytes);
    capacity.capacity_proof = SerializePaymasterTestObject(capacity_proof);
    capacity.created_at = capacity_proof.created_at;
    capacity.expires_at = capacity_proof.expires_at;
    capacity.validated_at = now;
    capacity.funding_model = capacity_proof.funding_model;
    capacity.requires_carrier = capacity_proof.requires_carrier;

    PaymasterQuote quote;
    quote.genesis_hash = intent.genesis_hash;
    quote.provider_id = intent.provider_id;
    quote.quote_id = uint256S("5105");
    quote.intent_hash = GetPaymentIntentHash(intent);
    quote.offer_id = intent.offer_id;
    quote.policy_hash = intent.policy_hash;
    quote.funding_model = intent.funding_model;
    quote.sponsorship_scope = intent.sponsorship_scope;
    quote.service_fee = service_fee;
    if (service_fee.value > 0) quote.provider_fee_script = wallet_script;
    quote.reserved_dgb_inputs = {provider_input};
    quote.dgb_change_script = wallet_script;
    quote.network_fee = DGBSatoshis{500};
    quote.created_at = now;
    quote.expires_at = now + 60;
    quote.retry_until = now + 600;
    quote.unsigned_transaction = transaction;
    quote.unsigned_txid = CTransaction{transaction}.GetHash();
    quote.template_commitment =
        GetCollaborativeTemplateCommitment(intent, quote, trusted);
    quote.identity_signature.assign(64, 0);
    if (!artifacts.provider_identity_key.SignSchnorr(
            GetPaymasterQuoteSignatureHash(quote), quote.identity_signature,
            nullptr, uint256{})) {
        error = "PAYMASTER_TEST_QUOTE_SIGNING";
        return false;
    }

    PaymasterQuoteRequest request;
    request.version = direct_version;
    request.intent = intent;
    PaymasterQuoteResponse response;
    response.version = direct_version;
    response.request_id = request_id;
    response.session_id = session.session_id;
    response.quote = quote;

    ProviderAttempt& attempt = artifacts.attempt;
    if (provider_first) attempt.version = ProviderAttempt::PROVIDER_FIRST_VERSION;
    attempt.session_id = session.session_id;
    attempt.attempt_id = attempt_id;
    attempt.provider_id = provider_id;
    attempt.provider_identity_key = provider_identity;
    attempt.state = AttemptState::USER_SIGNED;
    attempt.client_nonce = intent.client_nonce;
    attempt.intent_hash = quote.intent_hash;
    attempt.quote_id = quote.quote_id;
    attempt.unsigned_txid = quote.unsigned_txid;
    attempt.template_commitment = quote.template_commitment;
    attempt.commit_key = GetPaymasterCommitKey(
        attempt.provider_id, attempt.client_nonce, attempt.intent_hash,
        attempt.quote_id, attempt.template_commitment);
    attempt.capacity_request = capacity_request_bytes;
    attempt.quote_request = SerializePaymasterTestObject(request);
    if (rpc_binding) attempt.unsigned_intent = SerializePaymasterTestObject(intent);
    attempt.signed_quote = SerializePaymasterTestObject(response);
    attempt.unsigned_transaction = SerializePaymasterTestObject(transaction);
    attempt.unsigned_psbt = SerializePaymasterTestObject(trusted.psbt);
    attempt.input_roles = {
        ReservationRole::USER_DD, ReservationRole::PROVIDER_DGB};
    attempt.capacity_snapshot = capacity;
    attempt.quote_expires_at = quote.expires_at;
    attempt.retry_until = quote.retry_until;
    attempt.created_at = now;
    attempt.updated_at = now;
    if (!BuildClientAuthorizationManifest(
            intent, quote, capacity, trusted, service_fee,
            attempt.client_manifest, error)) {
        return false;
    }
    attempt.accepted_client_manifest_id =
        attempt.client_manifest.manifest_id;
    attempt.client_manifest_accepted_at = now;

    PartiallySignedTransaction signed_psbt{trusted.psbt};
    const auto sign = [&](SigningParty party) {
        return SignCollaborativePSBTForParty(wallet, signed_psbt, trusted, party,
            order, std::numeric_limits<int64_t>::max(), error);
    };
    if (!sign(provider_first ? SigningParty::PROVIDER : SigningParty::USER)) return false;
    if (!provider_first) attempt.user_signed_psbt = SerializePaymasterTestObject(signed_psbt);
    if (!sign(provider_first ? SigningParty::USER : SigningParty::PROVIDER) ||
        !FinalizeAndExtractPSBT(signed_psbt, artifacts.final_transaction)) {
        if (error.empty()) error = "PAYMASTER_TEST_FINALIZE";
        return false;
    }
    if (provider_first) {
        attempt.user_signed_psbt = SerializePaymasterTestObject(signed_psbt);
        attempt.final_transaction = SerializePaymasterTestObject(artifacts.final_transaction);
        attempt.final_txid = CTransaction{artifacts.final_transaction}.GetHash();
        attempt.state = AttemptState::FINAL_COMMITTED;
    }
    artifacts.user_input = transaction.vin[0].prevout;
    return true;
}

void SeedResultlessClientPayment(wallet::CWallet& wallet, const std::string& request_id,
                                PaymentSession& session, ValidClientResultArtifacts& artifacts,
                                DDCents service_fee = DDCents{0},
                                CollaborativeSigningOrder order = CollaborativeSigningOrder::USER_FIRST)
{
    PaymasterStore store{wallet};
    std::string error;
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE,
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(wallet, session, request_id,
        uint256S("98"), 101, artifacts, error, nullptr, true, true, service_fee, nullptr, order), error);
    session.attempt_ids = {artifacts.attempt.attempt_id};
    session.user_inputs = {artifacts.user_input};
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::PENDING_NETWORK;
    session.updated_at = 101;
    ClientSafetyPolicy policy;
    policy.maximum_service_fee_per_transaction = service_fee;
    policy.maximum_service_fee_per_day = service_fee;
    policy.updated_at = 100;
    ClientFeeLedger ledger;
    ledger.accounting_time_high_water = 100;
    BOOST_REQUIRE_MESSAGE(ReserveClientFee(ledger, policy, artifacts.attempt.commit_key,
        service_fee, 101, error), error);
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    if (order == CollaborativeSigningOrder::PROVIDER_FIRST) {
        const auto& attempt = artifacts.attempt;
        session.final_txid = attempt.final_txid;
        session.pending_phase = PendingPhase::PROVIDER_SIGNED_KNOWN;
        BOOST_REQUIRE_MESSAGE(SpendClientFee(ledger, attempt.commit_key, 101, error), error);
        BOOST_REQUIRE(batch.WritePaymasterUserAuthorization({UserAuthorizationRecord::CURRENT_VERSION,
            attempt.commit_key, attempt.attempt_id, Hash(attempt.user_signed_psbt), 101, attempt.retry_until}, false));
    }
    BOOST_REQUIRE(batch.WritePaymasterAttempt(artifacts.attempt));
    BOOST_REQUIRE(batch.WritePaymasterTemplate(artifacts.attempt.template_commitment, artifacts.attempt.attempt_id));
    BOOST_REQUIRE(batch.WritePaymasterUnsignedTx(artifacts.attempt.unsigned_txid, artifacts.attempt.attempt_id));
    BOOST_REQUIRE(batch.WritePaymasterSession(session));
    BOOST_REQUIRE(batch.WritePaymasterClientSafetyPolicy(policy));
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(ledger));
}

// Historical fixture only: production creates self-return records through
// CommitClientAlternativeRecoveryFinal after full Recovery authorization.
// Keep old-record reader/reorg regressions without a weaker production writer.
void SeedHistoricalSelfRecovery(wallet::CWallet& wallet, const SelfRecoveryRecord& recovery)
{
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    PaymentSession session;
    BOOST_REQUIRE(batch.ReadPaymasterSession(recovery.request_id, session));
    BOOST_REQUIRE(batch.TxnBegin());
    BOOST_REQUIRE(batch.WritePaymasterRecovery(recovery, false));
    session.recovery_txid = recovery.recovery_txid;
    session.pending_phase = PendingPhase::PENDING_NETWORK;
    session.updated_at = std::max(session.updated_at, recovery.created_at);
    BOOST_REQUIRE(batch.WritePaymasterSession(session));
    BOOST_REQUIRE(batch.TxnCommit());
}

// Mine real active block anchors for the otherwise isolated wallet-artifact
// fixtures. Their injected transactions still test persistence, not consensus.
void EnsurePruneChain(const node::NodeContext& node, const CScript& coinbase_script = CScript{} << OP_TRUE)
{
    BOOST_REQUIRE(Params().GetChainType() == ChainType::REGTEST);
    ScopedRecoveryMockTime mining_time{std::max(GetTime(), int64_t{Params().GenesisBlock().nTime} + 10000)};
    while (WITH_LOCK(cs_main, return node.chainman->ActiveChain().Height()) < DEFAULT_REORG_SAFETY_DEPTH - 1) {
        BOOST_REQUIRE(!MineBlock(node, coinbase_script).IsNull());
    }
}

void SetFinalWalletObservation(wallet::CWallet& wallet, const CMutableTransaction& transaction,
                               int depth, bool in_mempool = false);

template <typename CheckRetained>
void CheckLaggingPruneObservation(WalletTestingSetup& fixture, PaymasterStore& store,
                                  const std::string& request_id, const CMutableTransaction& transaction,
                                  CheckRetained check_retained)
{
    auto& wallet = fixture.m_wallet;
    auto& node = fixture.m_node;
    std::string error;
    SetFinalWalletObservation(wallet, transaction, DEFAULT_REORG_SAFETY_DEPTH);
    {
        // Delay the actual disconnect callback with the wallet lock, while
        // permitting the active chain to change under its existing mutexes.
        LOCK(wallet.cs_wallet);
        auto* tip = WITH_LOCK(cs_main, return node.chainman->ActiveChain().Tip());
        BOOST_REQUIRE(tip);
        auto& wallet_tx = wallet.mapWallet.at(CTransaction{transaction}.GetHash());
        const TxState confirmed_state = wallet_tx.m_state;
        const auto before_wrong_anchor = GetMockableDatabase(wallet).m_records;
        // The height alone is insufficient: this hash is active at the tip,
        // but is not the confirmed block at height zero.
        wallet_tx.m_state = TxStateConfirmed{tip->GetBlockHash(), 0, 0};
        const bool retained_wrong_anchor = store.PruneFinalSession(request_id, error);
        wallet_tx.m_state = confirmed_state;
        BOOST_REQUIRE_MESSAGE(retained_wrong_anchor, error);
        BOOST_CHECK(GetMockableDatabase(wallet).m_records == before_wrong_anchor);
        check_retained();
        const int cached_height = wallet.GetLastBlockHeight();
        BlockValidationState disconnected;
        BOOST_REQUIRE_MESSAGE(node.chainman->ActiveChainstate().InvalidateBlock(disconnected, tip), disconnected.ToString());
        BOOST_CHECK_EQUAL(wallet.GetLastBlockHeight(), cached_height);
        BOOST_CHECK_EQUAL(WITH_LOCK(cs_main, return node.chainman->ActiveChain().Height()), cached_height - 1);
        const auto before = GetMockableDatabase(wallet).m_records;
        BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{transaction},
            DEFAULT_REORG_SAFETY_DEPTH, false, 106, error), error);
        BOOST_REQUIRE_MESSAGE(store.PruneFinalSession(request_id, error), error);
        BOOST_CHECK(GetMockableDatabase(wallet).m_records == before);
        check_retained();
    }
    SyncWithValidationInterfaceQueue();
    // Isolate the later commit-failure checks from updatedBlockTip's real
    // reconciliation: the replacement block must not observe a terminal final.
    SetFinalWalletObservation(wallet, transaction, 0);
    // A distinct replacement block returns the active chain to safety depth.
    EnsurePruneChain(node, CScript{} << OP_2);
    SetFinalWalletObservation(wallet, transaction, DEFAULT_REORG_SAFETY_DEPTH);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{transaction}, 1, false, 106, error), error);
    check_retained();
}

// Update the canonical wallet observation separately from notification hints,
// binding every simulated confirmation to an existing active block anchor.
void SetFinalWalletObservation(wallet::CWallet& wallet, const CMutableTransaction& transaction,
                               int depth, bool in_mempool)
{
    LOCK2(wallet.cs_wallet, cs_main);
    const auto& active_chain = wallet.chain().context()->chainman->ActiveChain();
    const auto* tip = active_chain.Tip();
    BOOST_REQUIRE(tip);
    BOOST_REQUIRE_GE(tip->nHeight + 1, std::abs(depth));
    const auto* block = active_chain[tip->nHeight - std::max(1, std::abs(depth)) + 1];
    BOOST_REQUIRE(block);
    wallet.SetLastBlockProcessed(tip->nHeight, tip->GetBlockHash());
    const auto tx = MakeTransactionRef(transaction);
    BOOST_REQUIRE(wallet.AddToWallet(tx, TxStateInactive{}));
    auto& state = wallet.mapWallet.at(tx->GetHash()).m_state;
    if (depth > 0) {
        state = TxStateConfirmed{block->GetBlockHash(), block->nHeight, 0};
    } else if (depth < 0) {
        state = TxStateConflicted{block->GetBlockHash(), block->nHeight};
    } else if (in_mempool) {
        state = TxStateInMempool{};
    } else {
        state = TxStateInactive{};
    }
}

CMutableTransaction SeedRecoveryAfterSignedPayment(wallet::CWallet& wallet, PaymentSession& session,
                                                    const ValidClientResultArtifacts& artifacts, int64_t now)
{
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION,
        artifacts.user_input, session.request_id, session.session_id,
        ReservationRole::USER_DD, true, 101}));
    BOOST_REQUIRE(batch.WritePaymasterLockedUTXO(artifacts.user_input));
    wallet.LockPaymasterCoin(artifacts.user_input);
    CMutableTransaction transaction;
    transaction.SetDigiDollarType(::DD_TX_TRANSFER);
    transaction.vin.emplace_back(artifacts.user_input);
    transaction.vout.emplace_back(0, artifacts.attempt.client_manifest.user_dd_change_script);
    SelfRecoveryRecord recovery;
    recovery.request_id = session.request_id;
    recovery.session_id = session.session_id;
    recovery.user_inputs = session.user_inputs;
    recovery.recovery_txid = CTransaction{transaction}.GetHash();
    recovery.final_transaction = SerializePaymasterTestObject(transaction);
    recovery.raw_transaction_hash = Hash(recovery.final_transaction);
    recovery.created_at = now;
    SeedHistoricalSelfRecovery(wallet, recovery);
    BOOST_REQUIRE(batch.ReadPaymasterSession(recovery.request_id, session));
    return transaction;
}

// Simulate a pre-fix wallet that released the original fee at one confirmation.
CMutableTransaction SeedLegacyClientRecovery(wallet::CWallet& wallet,
                                             PaymentSession& session,
                                             ValidClientResultArtifacts& artifacts)
{
    SeedResultlessClientPayment(wallet, "550e8400-e29b-41d4-a716-4466554400b1",
                               session, artifacts, DDCents{100});
    auto transaction = SeedRecoveryAfterSignedPayment(wallet, session, artifacts, 103);
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    std::string error;
    session.state = SessionState::CANCELED_SAFE;
    session.pending_phase = PendingPhase::NONE;
    BOOST_REQUIRE(batch.WritePaymasterSession(session));
    ClientFeeLedger ledger;
    BOOST_REQUIRE(batch.ReadPaymasterClientFeeLedger(ledger));
    BOOST_REQUIRE(ReleaseClientFee(ledger, artifacts.attempt.commit_key, 104, error));
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(ledger));
    return transaction;
}

// Exercise the transaction begin, every row write, and commit boundary without
// changing shared wallet test infrastructure. This models rejected database
// operations, not power loss or a real SQLite/disk-full recovery.
template <typename Operation, typename CheckPreserved>
void CheckPaymasterWriteFailures(wallet::CWallet& wallet, size_t writes,
                                 Operation operation, CheckPreserved check_preserved)
{
    auto& database = GetMockableDatabase(wallet);
    const MockableData before{database.m_records};
    const uint64_t flags = wallet.GetWalletFlags();
    BOOST_REQUIRE(database.m_txn_pass);
    for (size_t boundary = 0; boundary < writes + 2; ++boundary) {
        BOOST_TEST_CONTEXT("database failure boundary " << boundary << ", writes " << writes) {
            database.ClearFailureInjection();
            const char* expected_error;
            if (boundary == 0) {
                database.m_txn_pass = false;
                expected_error = "PAYMASTER_DATABASE_BEGIN";
            } else if (boundary <= writes) {
                database.FailWriteAt(boundary - 1);
                expected_error = "PAYMASTER_DATABASE_WRITE";
            } else {
                database.FailCommit();
                expected_error = "PAYMASTER_DATABASE_COMMIT";
            }
            std::string error;
            const bool succeeded = operation(error);
            const size_t attempted_writes = database.m_write_count;
            database.m_txn_pass = true;
            database.ClearFailureInjection();
            BOOST_REQUIRE(!succeeded);
            BOOST_CHECK_EQUAL(error, expected_error);
            BOOST_CHECK_EQUAL(attempted_writes, std::min(boundary, writes));
            BOOST_REQUIRE(database.m_records == before);
            BOOST_CHECK_EQUAL(wallet.GetWalletFlags(), flags);
            check_preserved();
        }
    }
}

// Reuse the signed client-payment fixture, including durable input protection.
void SeedClientViewPayment(WalletTestingSetup& fixture, PaymentSession& session,
                           ValidClientResultArtifacts& artifacts)
{
    auto& wallet = fixture.m_wallet;
    {
        LOCK2(cs_main, wallet.cs_wallet);
        const CBlockIndex* tip = fixture.m_node.chainman->ActiveChain().Tip();
        BOOST_REQUIRE(tip);
        wallet.SetLastBlockProcessed(tip->nHeight, tip->GetBlockHash());
    }
    SeedResultlessClientPayment(wallet, "550e8400-e29b-41d4-a716-4466554400d1", session, artifacts);
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION,
        artifacts.user_input, session.request_id, session.session_id,
        ReservationRole::USER_DD, true, 101}));
    BOOST_REQUIRE(batch.WritePaymasterLockedUTXO(artifacts.user_input));
    wallet.LockPaymasterCoin(artifacts.user_input);
}

void SeedClientFallbackViewPayment(WalletTestingSetup& fixture, PaymentSession& session,
                                   ValidClientResultArtifacts& previous,
                                   ValidClientResultArtifacts& current)
{
    SeedClientViewPayment(fixture, session, previous);
    std::string error;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(fixture.m_wallet, session,
        session.request_id, uint256S("d8"), 102, current, error, nullptr, true, true,
        DDCents{20}, &previous), error);
    previous.attempt.state = AttemptState::REJECTED;
    previous.attempt.user_signed_psbt.clear();
    previous.attempt.accepted_client_manifest_id.SetNull();
    previous.attempt.client_manifest_accepted_at = 0;
    session.attempt_ids.push_back(current.attempt.attempt_id);
    session.requested_amount = DDCents{1000};
    LOCK(fixture.m_wallet.cs_wallet);
    WalletBatch batch{fixture.m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterAttempt(previous.attempt));
    BOOST_REQUIRE(batch.WritePaymasterAttempt(current.attempt));
    BOOST_REQUIRE(batch.WritePaymasterSession(session));
}

AlternativeRecoveryRecord MakeClientViewRecovery(const PaymentSession& session,
                                                  const ValidClientResultArtifacts& artifacts)
{
    CKey identity;
    identity.MakeNewKey(true);
    AlternativeRecoveryRecord recovery;
    recovery.request_id = session.request_id;
    recovery.session_id = session.session_id;
    recovery.original_provider_id = artifacts.attempt.provider_id;
    recovery.recovery_provider_identity_key = XOnlyPubKey{identity.GetPubKey()};
    recovery.recovery_provider_id = GetPaymasterId(recovery.recovery_provider_identity_key);
    recovery.offer_id = uint256S("d2");
    recovery.policy_hash = uint256S("d3");
    recovery.original_commit_key = artifacts.attempt.commit_key;
    recovery.original_template_commitment = artifacts.attempt.template_commitment;
    recovery.client_nonce = uint256S("d4");
    recovery.recovery_id = GetAlternativeRecoveryId(recovery.request_id, recovery.session_id,
        recovery.recovery_provider_id, recovery.client_nonce);
    recovery.created_at = recovery.updated_at = 102;
    return recovery;
}

PaymasterResult MakeClientViewResult(const ValidClientResultArtifacts& artifacts)
{
    PaymasterResult result;
    result.genesis_hash = artifacts.genesis_hash;
    result.provider_id = artifacts.attempt.provider_id;
    result.commit_key = artifacts.attempt.commit_key;
    result.result_sequence = 1;
    result.status = PaymasterResultStatus::USER_PSBT_ACCEPTED;
    result.updated_at = 102;
    result.identity_signature.resize(64);
    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
        GetPaymasterResultSignatureHash(result), result.identity_signature, nullptr, uint256{}));
    return result;
}

void CheckUnreadableClientArtifact(WalletTestingSetup& fixture, const PaymentSession& session,
                                   const char* expected_error,
                                   bool check_payment_snapshot = false)
{
    auto& wallet = fixture.m_wallet;
    PaymasterStore store{wallet};
    const auto before = GetMockableDatabase(wallet).m_records;
    const size_t transactions_before = WITH_LOCK(wallet.cs_wallet, return wallet.mapWallet.size());
    std::vector<COutPoint> locks_before;
    {
        LOCK(wallet.cs_wallet);
        wallet.ListLockedCoins(locks_before);
    }
    paymaster_app::ClientSessionView view;
    std::string error;
    BOOST_CHECK(!paymaster_app::LoadClientSessionView(store, session, GetTime(), view, error));
    BOOST_CHECK_EQUAL(error, expected_error);
    BOOST_CHECK(view.allowed_actions.empty());
    BOOST_CHECK_EXCEPTION(paymaster_app::CaptureClientSession(store, session, "refresh"), ApplicationError,
        [&](const ApplicationError& failure) {
            return failure.kind == ErrorKind::WALLET && failure.code == expected_error &&
                failure.disposition == ErrorDisposition::RECONCILE && !failure.session_absent;
        });

    WalletContext context;
    context.chain = fixture.m_node.chain.get();
    context.args = fixture.m_node.args;
    context.wallets.emplace_back(&wallet, [](wallet::CWallet*) {});
    JSONRPCRequest request;
    request.context = &context;
    const auto expected_rpc_error = [&](const UniValue& failure) {
        const auto& data = failure.find_value("data");
        return failure.find_value("code").isNum() &&
            failure.find_value("code").getInt<int>() == RPC_WALLET_ERROR &&
            failure.find_value("message").isStr() &&
            failure.find_value("message").get_str() == expected_error &&
            data.find_value("paymaster_code").isStr() &&
            data.find_value("paymaster_code").get_str() == expected_error &&
            data.find_value("disposition").isStr() &&
            data.find_value("disposition").get_str() == "reconcile" &&
            !data.find_value("session_absent").isTrue();
    };
    // Test the public RPC adapters: neither a partial list nor a capability
    // error may hide the underlying unreadable durable artifact.
    request.strMethod = "listdigidollarsendsessions";
    request.params = UniValue{UniValue::VARR};
    BOOST_CHECK_EXCEPTION(listdigidollarsendsessions().HandleRequest(request), UniValue, expected_rpc_error);
    UniValue lookup{UniValue::VOBJ};
    lookup.pushKV("request_id", session.request_id);
    if (check_payment_snapshot) {
        BOOST_CHECK_EXCEPTION(paymaster_app::CaptureSessionPayment(session, &store), ApplicationError,
            [&](const ApplicationError& failure) {
                return failure.kind == ErrorKind::WALLET && failure.code == expected_error &&
                    failure.disposition == ErrorDisposition::RECONCILE && !failure.session_absent;
            });
        request.strMethod = "getdigidollarsendsession";
        request.params = UniValue{UniValue::VARR};
        request.params.push_back(lookup);
        BOOST_CHECK_EXCEPTION(getdigidollarsendsession().HandleRequest(request), UniValue, expected_rpc_error);
    }
    for (const char* action : {"refresh", "retry_same", "fallback", "abandon_unsigned", "cancel_to_self"}) {
        BOOST_TEST_CONTEXT("resolve action " << action) {
            request.strMethod = "resolvepaymastersession";
            request.params = UniValue{UniValue::VARR};
            request.params.push_back(lookup);
            request.params.push_back(action);
            BOOST_CHECK_EXCEPTION(resolvepaymastersession().HandleRequest(request), UniValue, expected_rpc_error);
        }
    }
    BOOST_CHECK(GetMockableDatabase(wallet).m_records == before);
    BOOST_CHECK_EQUAL(WITH_LOCK(wallet.cs_wallet, return wallet.mapWallet.size()), transactions_before);
    std::vector<COutPoint> locks_after;
    {
        LOCK(wallet.cs_wallet);
        wallet.ListLockedCoins(locks_after);
    }
    BOOST_CHECK(locks_after == locks_before);
    BOOST_REQUIRE(!session.user_inputs.empty());
    BOOST_CHECK(IsPaymasterInputReserved(wallet, session.user_inputs.front()));
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(paymaster_wallet_store_tests, WalletTestingSetup)

BOOST_AUTO_TEST_CASE(provider_successor_plan_keeps_carrier_and_fee_outputs_distinct)
{
    using namespace wallet::paymaster_store::internal;
    LOCK(m_wallet.cs_wallet);
    CKey owner;
    owner.MakeNewKey(true);
    FlatSigningProvider keys;
    std::string descriptor_error;
    auto descriptor = Parse("tr(" + EncodeSecret(owner) + ")", keys, descriptor_error, false);
    BOOST_REQUIRE_MESSAGE(descriptor, descriptor_error);
    WalletDescriptor wallet_descriptor{std::move(descriptor), 0, 0, 1, 0};
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    BOOST_REQUIRE(m_wallet.AddWalletDescriptor(wallet_descriptor, keys, "", false));
    TaprootBuilder taproot;
    taproot.Finalize(XOnlyPubKey{owner.GetPubKey()});
    const CScript owned = GetScriptForDestination(taproot.GetOutput());
    ProviderPoolEntry source;
    source.outpoint = COutPoint{uint256::ONE, 1};
    source.asset = PoolAsset::DD_CARRIER;
    source.state = PoolEntryState::COMMITTED;
    source.script_pub_key = owned;
    source.carrier_value = DDCents{100};
    source.updated_at = 100;
    for (const int64_t fee : {0, 1, 99, 100, 200}) {
        CMutableTransaction transaction;
        transaction.SetDigiDollarType(DD_TX_TRANSFER);
        transaction.vin.emplace_back(source.outpoint);
        transaction.vout.emplace_back(0, owned); // Client return.
        const int64_t carrier = 100 + (fee < 100 ? fee : 0);
        transaction.vout.emplace_back(0, owned); // Carrier, same script as fee.
        CScript metadata = CScript{} << OP_RETURN << std::vector<unsigned char>{'D', 'D'}
            << CScriptNum(2) << CScriptNum(200) << CScriptNum(carrier);
        if (fee >= 100) {
            transaction.vout.emplace_back(0, owned);
            metadata << CScriptNum(fee);
        }
        const uint32_t dgb_index = transaction.vout.size();
        transaction.vout.emplace_back(COIN / 2, owned);
        transaction.vout.emplace_back(0, metadata);
        ProviderCommitRecord commit;
        commit.commit_key = uint256S("77");
        commit.final_txid = CTransaction{transaction}.GetHash();
        commit.committed_at = 100;
        ProviderPoolSuccessorPlan plan;
        plan.carrier_input = source.outpoint;
        plan.carrier_output = 1;
        plan.dgb_change_output = dgb_index;
        plan.service_fee = DDCents{fee};
        plan.maximum_network_fee = DGBSatoshis{COIN / 5};
        std::vector<ProviderPoolEntry> entries{source};
        bool changed{false};
        std::string error;
        BOOST_REQUIRE_MESSAGE(RegisterProviderPoolSuccessors(m_wallet, plan, commit,
            CTransaction{transaction}, std::nullopt, entries, changed, error), error);
        BOOST_REQUIRE(changed);
        BOOST_REQUIRE_EQUAL(entries.size(), 3U);
        BOOST_CHECK_EQUAL(entries[1].outpoint.n, 1U);
        BOOST_CHECK_EQUAL(entries[1].carrier_value.value, carrier);
        BOOST_CHECK(entries[1].state == PoolEntryState::PENDING_SUCCESSOR);
        BOOST_CHECK_EQUAL(entries[2].outpoint.n, dgb_index);
        BOOST_CHECK_EQUAL(entries[2].dgb_value.value, COIN / 2);
        BOOST_REQUIRE_MESSAGE(RegisterProviderPoolSuccessors(m_wallet, plan, commit,
            CTransaction{transaction}, std::nullopt, entries, changed, error), error);
        BOOST_CHECK(!changed);
        BOOST_CHECK_EQUAL(entries.size(), 3U);
        // A wrong role/index cannot convert a fee into reserve principal.
        auto invalid = plan;
        invalid.carrier_output = dgb_index;
        const auto before = SerializePaymasterTestObject(entries);
        BOOST_CHECK(!RegisterProviderPoolSuccessors(m_wallet, invalid, commit,
            CTransaction{transaction}, std::nullopt, entries, changed, error));
        BOOST_CHECK(SerializePaymasterTestObject(entries) == before);
        if (fee == 1) {
            // A prior repair may compact this later commit's consumed source
            // before the final database write creates its history row.
            const std::vector<ProviderPoolEntry> original{source};
            std::vector<ProviderPoolEntry> compacted;
            BOOST_REQUIRE_MESSAGE(RegisterProviderPoolSuccessors(m_wallet, plan, commit,
                CTransaction{transaction}, std::nullopt, compacted, changed, error, &original), error);
            BOOST_CHECK_EQUAL(compacted.size(), 2U);
            BOOST_CHECK_EQUAL(compacted.front().carrier_value.value, 101);
        }
    }
}

BOOST_AUTO_TEST_CASE(scheduled_relay_rounds_visit_every_bounded_stream_independently)
{
    SyncWithValidationInterfaceQueue();
    auto owned = std::make_unique<SessionIndexDatabase>();
    auto& database = *owned;
    wallet::CWallet wallet{m_node.chain.get(), "bounded-relay-round", std::move(owned)};
    WalletBatch batch{database};
    constexpr size_t rows{129};
    const auto candidate = [](const uint256& key) {
        ProviderCommitRecord commit;
        commit.commit_key = commit.final_txid = key;
        commit.provider_id = commit.quote_id = commit.template_commitment = key;
        commit.raw_transaction_hash = key;
        commit.final_transaction = {1};
        commit.provider_inputs.emplace_back(key, 0);
        return commit;
    };
    {
        LOCK(wallet.cs_wallet);
        BOOST_REQUIRE(batch.TxnBegin());
        for (size_t i{0}; i < rows; ++i) {
            PaymentSession session;
            session.request_id = strprintf("550e8400-e29b-41d4-a716-%012u", i);
            session.session_id = uint256S(strprintf("%064x", i + 1));
            session.created_at = session.updated_at = 100;
            session.state = SessionState::FAILED;
            BOOST_REQUIRE(batch.WritePaymasterSession(session));
            // These entries deliberately lack financial authority. They test
            // candidate scheduling, and must all fail before any broadcast.
            BOOST_REQUIRE(batch.WritePaymasterProviderCommit(candidate(uint256S(strprintf("%064x", i + 1)))));
        }
        BOOST_REQUIRE(batch.TxnCommit());
    }
    const auto before = database.m_records;
    const auto observe = [&] {
        return RecoverDurablePaymasterCommits(wallet, 1000, true, ExactFinalBroadcastMode::OBSERVE_ONLY);
    };
    observe();
    const auto observation_after = GetPaymasterScanPosition(database, PaymasterScan::CLIENT_FINALS).request;
    BOOST_CHECK(!observation_after.empty());
    BOOST_CHECK(BeginPaymasterRelayRound(database));
    BOOST_CHECK(!BeginPaymasterRelayRound(database));
    PrimePaymasterSessionIndex(database, {});
    BOOST_CHECK(GetPaymasterRelayRound(database).active);
    size_t offered{0}, passes{0};
    while (!GetPaymasterRelayRound(database).Complete() && passes++ < 8) {
        const auto report = RecoverDurablePaymasterCommits(wallet, 1000, true, ExactFinalBroadcastMode::RELAY);
        BOOST_CHECK_EQUAL(report.recovered, 0U);
        offered += report.candidates;
        const auto provider_after = GetPaymasterScanPosition(database, PaymasterScan::RELAY_PROVIDER_COMMITS).record;
        const auto client_after = GetPaymasterScanPosition(database, PaymasterScan::RELAY_CLIENT_FINALS).request;
        const auto signed_after = GetPaymasterScanPosition(database, PaymasterScan::RELAY_SIGNED_ATTEMPTS).request;
        const auto round = GetPaymasterRelayRound(database);
        if (passes == 1) {
            PrimePaymasterSessionIndex(database, {});
            LOCK(wallet.cs_wallet);
            BOOST_REQUIRE(batch.TxnBegin());
            BOOST_REQUIRE(batch.WritePaymasterProviderCommit(candidate(uint256S("1")), true));
            batch.TxnAbort();
            const auto scans = database.session_scans;
            std::vector<PaymentSession> found;
            BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database, uint256S("ff"), found));
            BOOST_CHECK_GT(database.session_scans, scans);
            BOOST_CHECK(found.empty());
        }
        observe();
        BOOST_CHECK(GetPaymasterScanPosition(database, PaymasterScan::RELAY_PROVIDER_COMMITS).record == provider_after);
        BOOST_CHECK_EQUAL(GetPaymasterScanPosition(database, PaymasterScan::RELAY_CLIENT_FINALS).request, client_after);
        BOOST_CHECK_EQUAL(GetPaymasterScanPosition(database, PaymasterScan::RELAY_SIGNED_ATTEMPTS).request, signed_after);
        BOOST_CHECK_EQUAL(GetPaymasterRelayRound(database).active, round.active);
        BOOST_CHECK_EQUAL(GetPaymasterRelayRound(database).Complete(), round.Complete());
    }
    BOOST_CHECK(GetPaymasterRelayRound(database).Complete());
    BOOST_CHECK_GT(passes, 1U);
    BOOST_CHECK_EQUAL(offered, rows);
    BOOST_CHECK_EQUAL(RecoverDurablePaymasterCommits(wallet, 1000, true, ExactFinalBroadcastMode::RELAY).candidates, 0U);
    BOOST_CHECK(database.m_records == before);
    const auto observation_before_reset = GetPaymasterScanPosition(database, PaymasterScan::CLIENT_FINALS).request;
    ResetPaymasterRelayRound(database);
    BOOST_CHECK(!GetPaymasterRelayRound(database).active);
    BOOST_CHECK(GetPaymasterScanPosition(database, PaymasterScan::RELAY_CLIENT_FINALS).request.empty());
    BOOST_CHECK_EQUAL(GetPaymasterScanPosition(database, PaymasterScan::CLIENT_FINALS).request, observation_before_reset);

    // A corrupt provider page must not strand the other two streams. Repair
    // only the synthetic bad row, then finish the same scheduled round.
    const auto bad_key = uint256S(strprintf("%064x", 1));
    const auto raw_key = std::make_pair(DBKeys::PAYMASTER_PROVIDER_COMMIT, bad_key);
    BOOST_REQUIRE(database.MakeBatch()->Write(raw_key, uint16_t{65535}));
    for (size_t i{0}; i < 4; ++i) {
        const auto report = RecoverDurablePaymasterCommits(wallet, 1000, true, ExactFinalBroadcastMode::RELAY);
        BOOST_CHECK(!report.errors.empty());
    }
    auto round = GetPaymasterRelayRound(database);
    BOOST_CHECK(round.active && !round.provider_commits_complete && round.signed_attempts_complete && round.client_finals_complete);
    BOOST_REQUIRE(batch.WritePaymasterProviderCommit(candidate(bad_key), true));
    for (size_t i{0}; i < 8 && !GetPaymasterRelayRound(database).Complete(); ++i)
        RecoverDurablePaymasterCommits(wallet, 1000, true, ExactFinalBroadcastMode::RELAY);
    BOOST_CHECK(GetPaymasterRelayRound(database).Complete());
    ForgetPaymasterSessionIndex(database);
    BOOST_CHECK(!GetPaymasterRelayRound(database).active);
    BOOST_CHECK(GetPaymasterScanPosition(database, PaymasterScan::RELAY_PROVIDER_COMMITS).record.IsNull());
}

BOOST_AUTO_TEST_CASE(scheduled_relay_pages_preserve_ordinary_cadence_and_cancel_on_policy)
{
    ScopedRecoveryMockTime time{GetTime()};
    if (m_node.chainman->IsInitialBlockDownload())
        static_cast<TestChainstateManager&>(*m_node.chainman).JumpOutOfIbd();
    BOOST_REQUIRE(m_node.chain->isReadyToBroadcast());
    auto owned = std::make_unique<SessionIndexDatabase>();
    auto& database = *owned;
    auto observed = std::make_shared<wallet::CWallet>(m_node.chain.get(), "relay-cadence", std::move(owned));
    observed->SetBroadcastTransactions(true);
    WalletContext background;
    background.wallets.push_back(observed);
    {
        LOCK(observed->cs_wallet);
        WalletBatch batch{database};
        BOOST_REQUIRE(batch.TxnBegin());
        for (size_t i{0}; i < 129; ++i) {
            PaymentSession session;
            session.request_id = strprintf("550e8400-e29b-41d4-a716-%012u", i);
            session.session_id = uint256S(strprintf("%064x", i + 1));
            session.created_at = session.updated_at = 100;
            session.state = SessionState::FAILED;
            BOOST_REQUIRE(batch.WritePaymasterSession(session));
        }
        BOOST_REQUIRE(batch.TxnCommit());
    }
    BOOST_REQUIRE(database.MakeBatch()->Write(
        std::make_pair(DBKeys::PAYMASTER_PROVIDER_COMMIT, uint256S("1")), uint16_t{65535}));
    const auto before = database.m_records;
    // Find the already chosen ordinary deadline without changing it. A fresh
    // random choice on any continuation tick would be visible here.
    const auto next_due = [&] {
        const int64_t current = GetTime();
        int64_t low = current, high = current + 37 * 60 * 60;
        while (low < high) {
            const int64_t middle = low + (high - low) / 2;
            SetMockTime(middle);
            if (observed->ShouldResend()) high = middle;
            else low = middle + 1;
        }
        SetMockTime(current);
        return high;
    };
    SetMockTime(GetTime() + 37 * 60 * 60);
    BOOST_REQUIRE(observed->ShouldResend());
    MaybeResendWalletTxs(background);
    BOOST_CHECK(!observed->ShouldResend());
    const auto deadline = next_due();
    auto round = GetPaymasterRelayRound(database);
    BOOST_CHECK(round.active && !round.provider_commits_complete && !round.client_finals_complete);
    const auto first_page = GetPaymasterScanPosition(database, PaymasterScan::RELAY_CLIENT_FINALS).request;
    BOOST_CHECK(!first_page.empty());
    {
        // A validation callback can lazily rebuild the invalid final-session
        // index between scheduler ticks. Its replacement must retain both
        // the active relay opportunity and the continuation already visited.
        LOCK(observed->cs_wallet);
        WalletBatch batch{database};
        const auto scans = database.session_scans;
        std::vector<PaymentSession> found;
        BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database, uint256S("ff"), found));
        BOOST_CHECK_GT(database.session_scans, scans);
        BOOST_CHECK(found.empty());
    }
    BOOST_CHECK(GetPaymasterRelayRound(database).active);
    BOOST_CHECK_EQUAL(GetPaymasterScanPosition(database, PaymasterScan::RELAY_CLIENT_FINALS).request, first_page);
    BOOST_CHECK_EQUAL(next_due(), deadline);
    // The ordinary deadline is in the future. The existing relay opportunity
    // must still visit the remaining source pages on subsequent ticks.
    MaybeResendWalletTxs(background);
    BOOST_CHECK(GetPaymasterScanPosition(database, PaymasterScan::RELAY_CLIENT_FINALS).request != first_page);
    MaybeResendWalletTxs(background);
    round = GetPaymasterRelayRound(database);
    BOOST_CHECK(round.active && !round.provider_commits_complete && round.signed_attempts_complete && round.client_finals_complete);
    BOOST_CHECK_EQUAL(next_due(), deadline);
    // The corrupt page cannot postpone the next ordinary opportunity. It
    // starts a fresh source scan and chooses a later ordinary deadline.
    SetMockTime(deadline);
    BOOST_REQUIRE(observed->ShouldResend());
    MaybeResendWalletTxs(background);
    BOOST_CHECK(!observed->ShouldResend());
    BOOST_CHECK_GT(next_due(), deadline);
    BOOST_CHECK(!GetPaymasterRelayRound(database).client_finals_complete);
    observed->SetBroadcastTransactions(false);
    MaybeResendWalletTxs(background);
    BOOST_CHECK(!GetPaymasterRelayRound(database).active);
    BOOST_CHECK(GetPaymasterScanPosition(database, PaymasterScan::RELAY_CLIENT_FINALS).request.empty());
    BOOST_CHECK(!GetPaymasterScanPosition(database, PaymasterScan::CLIENT_FINALS).request.empty());
    observed->SetBroadcastTransactions(true);
    BeginPaymasterRelayRound(database);
    {
        struct ImportScope {
            std::atomic<bool>& flag;
            const bool before;
            explicit ImportScope(std::atomic<bool>& value) : flag{value}, before{flag.exchange(true)} {}
            ~ImportScope() { flag.store(before); }
        } importing{m_node.chainman->m_blockman.m_importing};
        MaybeResendWalletTxs(background);
        BOOST_CHECK(!GetPaymasterRelayRound(database).active);
    }
    BOOST_CHECK(database.m_records == before);
}

BOOST_AUTO_TEST_CASE(background_maintenance_pages_terminal_history_and_reuses_final_index)
{
    SyncWithValidationInterfaceQueue();
    auto owned = std::make_unique<SessionIndexDatabase>();
    auto& db = *owned;
    wallet::CWallet observed_wallet{m_node.chain.get(), "bounded-background", std::move(owned)};
    WalletBatch batch{db};
    {
        LOCK(observed_wallet.cs_wallet);
        BOOST_REQUIRE(batch.TxnBegin());
        for (size_t i{0}; i < 1025; ++i) {
            PaymentSession session;
            session.request_id = strprintf("550e8400-e29b-41d4-a716-%012u", i);
            session.session_id = uint256S(strprintf("%064x", i + 1));
            session.created_at = session.updated_at = 100;
            session.state = SessionState::FAILED;
            BOOST_REQUIRE(batch.WritePaymasterSession(session));
        }
        BOOST_REQUIRE(batch.TxnCommit());
    }
    PaymasterStore store{observed_wallet};
    std::string error;
    const auto before = db.m_records;
    for (size_t pass{0}; pass < 17; ++pass) {
        db.session_rows = db.session_bytes = 0;
        BOOST_REQUIRE_MESSAGE(store.ReconcileFinalSessionsAtTip(1000, error), error);
        BOOST_CHECK_LE(db.session_rows, 2 * PAYMASTER_BACKGROUND_SESSION_ROWS);
        BOOST_CHECK_LE(db.session_bytes, 2 * PAYMASTER_BACKGROUND_SESSION_BYTES);
        const auto position = GetPaymasterScanPosition(db, PaymasterScan::RECONCILIATION);
        BOOST_CHECK_EQUAL(position.request.empty(), pass == 16);
        db.session_rows = 0;
        const auto recovery = RecoverDurablePaymasterCommits(observed_wallet, 1000, true);
        BOOST_CHECK(recovery.errors.empty());
        BOOST_CHECK_EQUAL(recovery.candidates, 0U);
        BOOST_CHECK_LE(db.session_rows, 2 * PAYMASTER_BACKGROUND_SESSION_ROWS);
        BOOST_CHECK_EQUAL(GetPaymasterScanPosition(db, PaymasterScan::CLIENT_FINALS).request.empty(), pass == 16);
        BOOST_CHECK_EQUAL(GetPaymasterScanPosition(db, PaymasterScan::SIGNED_ATTEMPTS).request.empty(), pass == 16);
    }
    BOOST_CHECK_EQUAL(db.session_scans, 0U);
    BOOST_CHECK(db.m_records == before);
    // One cold reconstruction, then point lookups. The derived index still
    // cannot authorize this unrelated transaction.
    CMutableTransaction transaction;
    transaction.vin.emplace_back(COutPoint{uint256S("abc"), 0});
    transaction.vout.emplace_back(1, CScript{});
    for (size_t i{0}; i < 10; ++i) {
        BOOST_CHECK(!store.ValidateClientDurableFinalForBroadcast(CTransaction{transaction}, 1000, nullptr, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_FINAL_AUTHORIZATION_REQUIRED");
        BOOST_CHECK_EQUAL(db.session_scans, 1U);
    }
    // Failed pages discard progress. Reopen/unload forgets it as well.
    SetPaymasterScanPosition(db, PaymasterScan::RECONCILIATION,
        {"550e8400-e29b-41d4-a716-000000001024", {}});
    BOOST_REQUIRE(db.MakeBatch()->Write(std::make_pair(DBKeys::PAYMASTER_SESSION,
        std::string{"550e8400-e29b-41d4-a716-999999999999"}), uint16_t{65535}));
    BOOST_CHECK(!store.ReconcileFinalSessionsAtTip(1000, error));
    BOOST_CHECK(GetPaymasterScanPosition(db, PaymasterScan::RECONCILIATION).request.empty());
    ForgetPaymasterSessionIndex(db);
    BOOST_CHECK(GetPaymasterScanPosition(db, PaymasterScan::CLIENT_FINALS).request.empty());
}

BOOST_AUTO_TEST_CASE(client_session_pages_bound_raw_rows_before_filtering)
{
    SyncWithValidationInterfaceQueue();
    auto owned = std::make_unique<SessionIndexDatabase>();
    auto& db = *owned;
    wallet::CWallet wallet{m_node.chain.get(), "session-pages", std::move(owned)};
    LOCK(wallet.cs_wallet);
    WalletBatch batch{db};
    BOOST_REQUIRE(batch.TxnBegin());
    for (size_t i{0}; i < 105; ++i) {
        PaymentSession session;
        session.request_id = strprintf("550e8400-e29b-41d4-a716-%012u", i);
        session.session_id = uint256S(strprintf("%064x", i + 1));
        session.created_at = session.updated_at = 100;
        session.provider_side = i < 100;
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
    }
    BOOST_REQUIRE(batch.TxnCommit());
    const auto before = db.m_records;
    std::string cursor;
    std::set<std::string> found;
    size_t pages{0};
    do {
        db.session_rows = db.session_bytes = 0;
        const auto page = wallet::paymaster_app::ListClientSessionPage(wallet, true, 20, cursor);
        BOOST_CHECK_LE(db.session_rows, 20U);
        BOOST_CHECK_LE(db.session_bytes, 20U * 8192);
        BOOST_CHECK_EQUAL(db.session_scans, 0U);
        BOOST_CHECK_EQUAL(db.recovery_scans, 0U);
        if (pages < 5) {
            BOOST_CHECK(page.entries.empty());
            BOOST_CHECK(!page.next.empty()); // Empty filtered pages are not end-of-list.
        }
        for (const auto& entry : page.entries) {
            BOOST_CHECK(found.insert(entry.session.request_id).second);
            BOOST_REQUIRE_EQUAL(entry.view.allowed_actions.size(), 1U);
            BOOST_CHECK_EQUAL(entry.view.allowed_actions.front(), "refresh");
        }
        BOOST_CHECK(page.next.empty() || page.next > cursor);
        cursor = page.next;
        BOOST_REQUIRE_LE(++pages, 6U);
    } while (!cursor.empty());
    BOOST_CHECK_EQUAL(found.size(), 5U);
    BOOST_CHECK(db.m_records == before);
    BOOST_CHECK_EQUAL(db.session_ranges, 6U);
    // Reused historical inputs must not trigger a global release proof while
    // listing. Keep the history visible with refresh only until detail lookup.
    PaymentSession historical, owner;
    BOOST_REQUIRE(batch.ReadPaymasterSession("550e8400-e29b-41d4-a716-000000000104", historical));
    BOOST_REQUIRE(batch.ReadPaymasterSession("550e8400-e29b-41d4-a716-000000000103", owner));
    const COutPoint input{uint256S("abcdef"), 0};
    historical.state = SessionState::FAILED;
    historical.user_inputs = owner.user_inputs = {input};
    BOOST_REQUIRE(batch.WritePaymasterSession(historical));
    BOOST_REQUIRE(batch.WritePaymasterSession(owner));
    BOOST_REQUIRE(batch.WritePaymasterSessionId(owner.session_id, owner.request_id));
    BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION, input,
        owner.request_id, owner.session_id, ReservationRole::USER_DD, false, 100}));
    const auto observed = wallet::paymaster_app::ListClientSessionPage(wallet, true, 20,
        "550e8400-e29b-41d4-a716-000000000103");
    BOOST_REQUIRE_EQUAL(observed.entries.size(), 1U);
    BOOST_CHECK(observed.entries.front().view.requires_attention);
    BOOST_REQUIRE_EQUAL(observed.entries.front().view.allowed_actions.size(), 1U);
    BOOST_CHECK_EQUAL(observed.entries.front().view.allowed_actions.front(), "refresh");
    BOOST_CHECK(!observed.entries.front().view.unsigned_closed); // Summaries never prove closure.
    BOOST_CHECK_EQUAL(db.recovery_scans, 0U);
    PaymasterStore store{wallet};
    wallet::paymaster_app::ClientSessionView detailed;
    std::string error;
    BOOST_REQUIRE_MESSAGE(wallet::paymaster_app::LoadClientSessionView(store, historical, 110, detailed, error), error);
    BOOST_CHECK(!wallet::paymaster_app::IsActiveClientSession(historical, detailed));
    // The detail read proves unsigned closure with point reads only.
    BOOST_CHECK(detailed.unsigned_closed);
    BOOST_CHECK(!detailed.requires_attention);
    BOOST_CHECK_EQUAL(db.recovery_scans, 1U);
    // A self-recovery record is authorization evidence that the session record
    // and the rest of the view do not show. The view demands attention and
    // withholds closure instead of trusting the display fields.
    PaymentSession closed_unsigned;
    BOOST_REQUIRE(batch.ReadPaymasterSession("550e8400-e29b-41d4-a716-000000000102", closed_unsigned));
    closed_unsigned.state = SessionState::FAILED;
    BOOST_REQUIRE(batch.WritePaymasterSession(closed_unsigned));
    wallet::paymaster_app::ClientSessionView closed_view;
    BOOST_REQUIRE_MESSAGE(wallet::paymaster_app::LoadClientSessionView(store, closed_unsigned, 110, closed_view, error), error);
    BOOST_CHECK(closed_view.unsigned_closed);
    SelfRecoveryRecord self_recovery;
    self_recovery.request_id = closed_unsigned.request_id;
    self_recovery.session_id = closed_unsigned.session_id;
    self_recovery.user_inputs = {input};
    self_recovery.recovery_txid = uint256S("5e1f");
    self_recovery.raw_transaction_hash = uint256S("5e20");
    self_recovery.final_transaction = {1};
    self_recovery.created_at = 105;
    BOOST_REQUIRE(batch.WritePaymasterRecovery(self_recovery));
    wallet::paymaster_app::ClientSessionView contradicted;
    BOOST_REQUIRE_MESSAGE(wallet::paymaster_app::LoadClientSessionView(store, closed_unsigned, 110, contradicted, error), error);
    BOOST_CHECK(!contradicted.unsigned_closed);
    BOOST_CHECK(contradicted.authorization_may_exist);
    BOOST_CHECK(contradicted.requires_attention);
    BOOST_CHECK_EQUAL(db.recovery_scans, 1U);
    BOOST_REQUIRE(batch.ErasePaymasterRecovery(closed_unsigned.request_id));
    // A malformed later row must fail that page rather than masquerade as EOF.
    BOOST_REQUIRE(db.MakeBatch()->Write(std::make_pair(DBKeys::PAYMASTER_SESSION,
        std::string{"550e8400-e29b-41d4-a716-999999999999"}), uint16_t{65535}));
    BOOST_CHECK_EXCEPTION(wallet::paymaster_app::ListClientSessionPage(wallet, true, 20,
        "550e8400-e29b-41d4-a716-000000000104"), DigiDollar::Paymaster::ApplicationError,
        [](const auto& e) { return e.kind == DigiDollar::Paymaster::ErrorKind::WALLET; });
}

BOOST_AUTO_TEST_CASE(restored_client_sessions_no_longer_prove_unsigned_closure)
{
    SyncWithValidationInterfaceQueue();
    auto owned = std::make_unique<SessionIndexDatabase>();
    auto& db = *owned;
    const auto make_session = [](unsigned id, bool provider_side, SessionState state,
                                 int64_t created_at, int64_t updated_at) {
        PaymentSession session;
        session.request_id = strprintf("550e8400-e29b-41d4-a716-%012u", id);
        session.session_id = uint256S(strprintf("%064x", id));
        session.provider_side = provider_side;
        session.state = state;
        session.created_at = created_at;
        session.updated_at = updated_at;
        return session;
    };
    const PaymentSession provider = make_session(201, true, SessionState::CREATED, 100, 100);
    BOOST_REQUIRE(WalletBatch{db}.WritePaymasterSession(provider));

    // Provider sessions alone raise no client warning, but the restore is
    // still recorded: the backup can predate a later client session.
    bool marked{true};
    int64_t restored_at{-1};
    std::string error;
    BOOST_REQUIRE_MESSAGE(MarkPaymasterClientRestored(db, 150, marked, error), error);
    BOOST_CHECK(!marked);
    BOOST_REQUIRE(ReadPaymasterClientRestoredAt(db, restored_at, error));
    BOOST_CHECK_EQUAL(restored_at, 150);

    // One session closed in the backup, one still open at the restore.
    const PaymentSession closed_before = make_session(202, false, SessionState::FAILED, 100, 120);
    PaymentSession open_at_restore = make_session(203, false, SessionState::CREATED, 100, 100);
    BOOST_REQUIRE(WalletBatch{db}.WritePaymasterSession(closed_before));
    BOOST_REQUIRE(WalletBatch{db}.WritePaymasterSession(open_at_restore));
    BOOST_REQUIRE_MESSAGE(MarkPaymasterClientRestored(db, 150, marked, error), error);
    BOOST_CHECK(marked);
    // A later restore of an older backup keeps the latest restore time.
    BOOST_REQUIRE_MESSAGE(MarkPaymasterClientRestored(db, 140, marked, error), error);
    BOOST_REQUIRE(ReadPaymasterClientRestoredAt(db, restored_at, error));
    BOOST_CHECK_EQUAL(restored_at, 150);

    wallet::CWallet wallet{m_node.chain.get(), "restored-client", std::move(owned)};
    LOCK(wallet.cs_wallet);
    PaymasterStore store{wallet};
    using wallet::paymaster_app::ClientSessionView;
    using wallet::paymaster_app::LoadClientSessionView;

    // A request missing from a restored wallet may have existed after the backup.
    BOOST_CHECK(!wallet::paymaster_app::ClientSessionAbsenceProvable(store));
    BOOST_CHECK_EXCEPTION(wallet::paymaster_app::ThrowClientSessionNotFound(store), ApplicationError,
        [](const ApplicationError& e) {
            return e.code == "PAYMASTER_SESSION_NOT_FOUND" &&
                   e.disposition == ErrorDisposition::RECONCILE && !e.session_absent;
        });

    // A session closed in the backup could not be signed afterwards.
    ClientSessionView closed_view;
    BOOST_REQUIRE_MESSAGE(LoadClientSessionView(store, closed_before, 160, closed_view, error), error);
    BOOST_CHECK(closed_view.unsigned_closed);
    BOOST_CHECK(!closed_view.authorization_may_exist);
    BOOST_CHECK(!closed_view.requires_attention);

    // An open order may have been signed after the backup. Its restored
    // state cannot authorize a new signature or prove unsigned closure.
    ClientSessionView open_view;
    BOOST_REQUIRE_MESSAGE(LoadClientSessionView(store, open_at_restore, 160, open_view, error), error);
    BOOST_CHECK(open_view.authorization_may_exist);
    BOOST_CHECK(open_view.requires_attention);
    BOOST_CHECK(!open_view.unsigned_closed);
    BOOST_CHECK(open_view.allowed_actions == std::vector<std::string>{"refresh"});

    // Closing it after the restore no longer proves unsigned closure.
    open_at_restore.state = SessionState::FAILED;
    open_at_restore.updated_at = 155;
    BOOST_REQUIRE(WalletBatch{db}.WritePaymasterSession(open_at_restore));
    ClientSessionView closed_after_view;
    BOOST_REQUIRE_MESSAGE(LoadClientSessionView(store, open_at_restore, 160, closed_after_view, error), error);
    BOOST_CHECK(!closed_after_view.unsigned_closed);
    BOOST_CHECK(closed_after_view.authorization_may_exist);
    BOOST_CHECK(closed_after_view.requires_attention);
    BOOST_CHECK(wallet::paymaster_app::IsActiveClientSession(open_at_restore, closed_after_view));

    // Sessions created after the restore are unaffected.
    const PaymentSession created_after = make_session(204, false, SessionState::FAILED, 151, 152);
    BOOST_REQUIRE(WalletBatch{db}.WritePaymasterSession(created_after));
    ClientSessionView after_view;
    BOOST_REQUIRE_MESSAGE(LoadClientSessionView(store, created_after, 160, after_view, error), error);
    BOOST_CHECK(after_view.unsigned_closed);
    BOOST_CHECK(!after_view.authorization_may_exist);

    // An unknown marker version fails closed for views and later restores.
    BOOST_REQUIRE(db.MakeBatch()->Write(std::string{"pmclientrestore"}, std::make_pair(uint8_t{2}, int64_t{150})));
    ClientSessionView unknown_view;
    BOOST_CHECK(!LoadClientSessionView(store, created_after, 160, unknown_view, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_RESTORE_MARKER_INVALID");
    BOOST_CHECK(!MarkPaymasterClientRestored(db, 170, marked, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_RESTORE_MARKER_INVALID");
    // An unreadable marker proves nothing either.
    BOOST_CHECK(!wallet::paymaster_app::ClientSessionAbsenceProvable(store));
}

BOOST_AUTO_TEST_CASE(session_absence_is_provable_only_without_a_restore)
{
    SyncWithValidationInterfaceQueue();
    auto owned = std::make_unique<SessionIndexDatabase>();
    auto& db = *owned;
    wallet::CWallet wallet{m_node.chain.get(), "absence-client", std::move(owned)};
    LOCK(wallet.cs_wallet);
    PaymasterStore store{wallet};
    const auto absent = [&](bool expected) {
        BOOST_CHECK_EQUAL(wallet::paymaster_app::ClientSessionAbsenceProvable(store), expected);
        BOOST_CHECK_EXCEPTION(wallet::paymaster_app::ThrowClientSessionNotFound(store), ApplicationError,
            [&](const ApplicationError& e) { return e.session_absent == expected; });
    };
    absent(true);
    // A backup without any client session still predates later requests.
    bool marked{true};
    std::string error;
    BOOST_REQUIRE_MESSAGE(MarkPaymasterClientRestored(db, 150, marked, error), error);
    BOOST_CHECK(!marked);
    absent(false);
}

BOOST_AUTO_TEST_CASE(restored_wallet_requires_unambiguous_new_session_time)
{
    SyncWithValidationInterfaceQueue();
    wallet::CWallet wallet{m_node.chain.get(), "restore-clock", std::make_unique<SessionIndexDatabase>()};
    LOCK(wallet.cs_wallet);
    PaymasterStore store{wallet};
    bool marked{true};
    std::string error;
    BOOST_REQUIRE_MESSAGE(MarkPaymasterClientRestored(wallet.GetDatabase(), 150, marked, error), error);
    BOOST_CHECK(!marked);
    constexpr auto id{"550e8400-e29b-41d4-a716-446655440033"};
    PaymentSession session;
    for (const int64_t now : {149, 150}) {
        BOOST_CHECK(store.CreateOrJoinSession(id, uint256::ONE, FeeMode::AUTO, now, session, error) ==
                    CreatePaymasterSessionResult::CONFLICT);
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_RESTORE_CLOCK_NOT_ADVANCED");
        BOOST_CHECK(WalletBatch{wallet.GetDatabase()}.ReadPaymasterSessionWithStatus(id, session) == DatabaseReadStatus::NOT_FOUND);
    }
    BOOST_REQUIRE(store.CreateOrJoinSession(id, uint256::ONE, FeeMode::AUTO, 151, session, error) ==
                  CreatePaymasterSessionResult::CREATED);
    bool uncertain{true};
    BOOST_REQUIRE(store.CheckClientRestoreUncertainty(session, uncertain, error));
    BOOST_CHECK(!uncertain);
    // A later restore still fences this session. Even with clock rollback an
    // exact lookup must return the old record and must never create a new one.
    BOOST_REQUIRE_MESSAGE(MarkPaymasterClientRestored(wallet.GetDatabase(), 149, marked, error), error);
    BOOST_CHECK(marked);
    PaymentSession retry;
    BOOST_REQUIRE(store.CreateOrJoinSession(id, uint256::ONE, FeeMode::AUTO, 149, retry, error) ==
                  CreatePaymasterSessionResult::JOINED);
    BOOST_CHECK_EQUAL(retry.session_id, session.session_id);
    BOOST_REQUIRE(store.CheckClientRestoreUncertainty(retry, uncertain, error));
    BOOST_CHECK(uncertain);
}

BOOST_AUTO_TEST_CASE(provider_capacity_pages_bound_scanned_rows_and_bytes)
{
    SessionIndexDatabase database;
    WalletBatch batch{database};
    const auto fill = [&](size_t count, size_t bytes) {
        database.m_records.clear();
        auto raw = database.MakeBatch();
        for (size_t i = 0; i < count; ++i) {
            const auto hash = uint256S(strprintf("%064x", i + 1));
            BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_CAPACITY_RESPONSE, hash),
                std::vector<unsigned char>(bytes, 1)));
        }
    };
    const auto check_pages = [&](size_t expected) {
        uint256 after;
        size_t total{0};
        std::set<uint256> visited;
        do {
            database.capacity_rows = database.capacity_bytes = 0;
            std::vector<std::pair<uint256, std::vector<unsigned char>>> rows;
            uint256 next;
            BOOST_REQUIRE(batch.ListPaymasterCapacityResponsesPage(after,
                MAX_PROVIDER_CAPACITY_CLEANUP_RESPONSES, MAX_PROVIDER_CAPACITY_CLEANUP_BYTES, rows, next));
            BOOST_CHECK_LE(database.capacity_rows, MAX_PROVIDER_CAPACITY_CLEANUP_RESPONSES);
            BOOST_CHECK_LE(database.capacity_bytes, MAX_PROVIDER_CAPACITY_CLEANUP_BYTES);
            BOOST_CHECK_EQUAL(database.capacity_rows, rows.size());
            for (const auto& row : rows) BOOST_CHECK(visited.insert(row.first).second);
            total += rows.size();
            after = next;
        } while (!after.IsNull());
        BOOST_CHECK_EQUAL(total, expected);
    };
    fill(MAX_PROVIDER_CAPACITY_CLEANUP_RESPONSES + 3, 2);
    check_pages(MAX_PROVIDER_CAPACITY_CLEANUP_RESPONSES + 3);
    fill(7, MAX_DIRECT_MESSAGE_BYTES);
    check_pages(7);
    BOOST_CHECK_GE(database.capacity_ranges, 4U);

    // Cache rebuilds preserve progress; wallet unload invalidates all of it.
    SetPaymasterCapacityCleanupCursor(database, uint256::ONE);
    PrimePaymasterSessionIndex(database, {});
    BOOST_CHECK(GetPaymasterCapacityCleanupCursor(database) == uint256::ONE);
    ForgetPaymasterSessionIndex(database);
    BOOST_CHECK(GetPaymasterCapacityCleanupCursor(database).IsNull());
    // An invalid row cannot return an apparently complete successful page.
    fill(1, MAX_DIRECT_MESSAGE_BYTES + 1);
    std::vector<std::pair<uint256, std::vector<unsigned char>>> rows;
    uint256 next;
    BOOST_CHECK(!batch.ListPaymasterCapacityResponsesPage({}, MAX_PROVIDER_CAPACITY_CLEANUP_RESPONSES,
        MAX_PROVIDER_CAPACITY_CLEANUP_BYTES, rows, next));
}

BOOST_AUTO_TEST_CASE(final_session_index_scales_and_tracks_committed_changes)
{
    SyncWithValidationInterfaceQueue();
    for (const size_t count : {100U, 1000U, 8192U}) {
        auto owned = std::make_unique<SessionIndexDatabase>();
        auto& database = *owned;
        wallet::CWallet wallet{m_node.chain.get(), "session-index", std::move(owned)};
        LOCK(wallet.cs_wallet);
        WalletBatch batch{database};
        BOOST_REQUIRE(batch.TxnBegin());
        PaymentSession last;
        for (size_t i = 0; i < count; ++i) {
            PaymentSession session;
            session.request_id = strprintf("550e8400-e29b-41d4-a716-%012u", i);
            session.session_id = uint256S(strprintf("%064x", i + 1));
            session.final_txid = session.session_id;
            BOOST_REQUIRE(batch.WritePaymasterSession(session));
            last = session;
        }
        BOOST_REQUIRE(batch.TxnCommit());
        std::vector<PaymentSession> selected;
        for (size_t i = 0; i < count; ++i) {
            BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database,
                uint256S(strprintf("%064x", i + 1)), selected));
            BOOST_REQUIRE_EQUAL(selected.size(), 1U);
        }
        BOOST_CHECK_EQUAL(database.session_scans, 1U);

        const auto original = last.final_txid;
        last.final_txid = uint256S("ffff");
        BOOST_REQUIRE(batch.WritePaymasterSession(last));
        BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database, original, selected));
        BOOST_CHECK(selected.empty());
        BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database, last.final_txid, selected));
        BOOST_REQUIRE_EQUAL(selected.size(), 1U);
        BOOST_CHECK_EQUAL(database.session_scans, 1U);

        BOOST_REQUIRE(batch.TxnBegin());
        BOOST_REQUIRE(batch.ErasePaymasterSession(last.request_id));
        BOOST_REQUIRE(batch.TxnAbort());
        BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database, last.final_txid, selected));
        BOOST_CHECK_EQUAL(selected.size(), 1U);
        BOOST_CHECK_EQUAL(database.session_scans, 2U);

        database.FailCommit();
        last.final_txid = original;
        BOOST_CHECK(!batch.WritePaymasterSession(last));
        database.ClearFailureInjection();
        BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database, uint256S("ffff"), selected));
        BOOST_CHECK_EQUAL(selected.size(), 1U);
        BOOST_REQUIRE(batch.ErasePaymasterSession(last.request_id));
        BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database, uint256S("ffff"), selected));
        BOOST_CHECK(selected.empty());

        ForgetPaymasterSessionIndex(database); // same reconstruction used on reopen
        BOOST_REQUIRE(ListPaymasterFinalSessions(batch, database, uint256::ONE, selected));
        BOOST_CHECK_EQUAL(selected.size(), 1U);
    }
}

BOOST_AUTO_TEST_CASE(client_session_v4_and_tombstone_v2_compatibility_vectors)
{
    // Frozen bytes from the 46add7e4d3 record layout. RPC integration version
    // changes must not silently change either persistent encoding.
    const auto session_bytes = ParseHex(
        "04002435353065383430302d653239622d343164342d613731362d343436363535343430393032010000000000000000"
        "000000000000000000000000000000000000000000000002000000000000000000000000000000000000000000000000"
        "000000000000000101080001030000000000000000000000000000000000000000000000000000000000000002000000"
        "010400000000000000000000000000000000000000000000000000000000000000640000000000000065000000000000"
        "000500000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000f4010000000000000000");
    const auto tombstone_bytes = ParseHex(
        "02002435353065383430302d653239622d343164342d613731362d343436363535343430393032010000000000000000"
        "000000000000000000000000000000000000000000000002000000000000000000000000000000000000000000000000"
        "000000000000000101080500000000000000000000000000000000000000000000000000000000000000f40100000000"
        "00000000");
    PaymentSession session;
    SpanReader session_reader{::PROTOCOL_VERSION, session_bytes};
    session_reader >> session;
    BOOST_CHECK(session_reader.empty());
    BOOST_CHECK_EQUAL(session.version, 4);
    BOOST_CHECK_EQUAL(session.request_id, "550e8400-e29b-41d4-a716-446655440902");
    BOOST_CHECK(session.state == SessionState::CONFIRMED);
    BOOST_CHECK_EQUAL(session.requested_amount.value, 500);
    BOOST_REQUIRE_EQUAL(session.user_inputs.size(), 1U);
    BOOST_CHECK(session.user_inputs.front() == COutPoint(uint256S("03"), 2));
    BOOST_CHECK(SerializePaymasterTestObject(session) == session_bytes);
    IdempotencyTombstone tombstone;
    SpanReader tombstone_reader{::PROTOCOL_VERSION, tombstone_bytes};
    tombstone_reader >> tombstone;
    BOOST_CHECK(tombstone_reader.empty());
    BOOST_CHECK_EQUAL(tombstone.version, 2);
    BOOST_CHECK(tombstone.final_state == SessionState::CONFIRMED);
    BOOST_CHECK_EQUAL(tombstone.canonical_request_hash, session.canonical_request_hash);
    BOOST_CHECK_EQUAL(tombstone.final_txid, session.final_txid);
    BOOST_CHECK(SerializePaymasterTestObject(tombstone) == tombstone_bytes);
}

BOOST_AUTO_TEST_CASE(session_status_requires_current_recipient_evidence)
{
    using namespace wallet::paymaster_rpc::internal;
    const SessionState states[]{SessionState::CREATED, SessionState::INPUTS_RESERVED,
        SessionState::AWAITING_WALLET_UNLOCK, SessionState::AWAITING_USER_SIGNATURE,
        SessionState::AUTHORIZED, SessionState::DGB_COMMITTING, SessionState::STEMPOOL,
        SessionState::MEMPOOL, SessionState::CONFIRMED, SessionState::PENDING_PROVIDER,
        SessionState::FAILED, SessionState::CANCELED_SAFE, SessionState::CONFLICTED};
    for (const auto state : states) {
        PaymentSession session;
        session.state = state;
        session.final_txid = uint256::ONE;
        const UniValue result = SessionToJSON(session);
        BOOST_CHECK(!result.find_value("payment_confirmed").get_bool());
        BOOST_CHECK_EQUAL(result.find_value("final").get_bool(), IsTerminal(state));
        const std::string expected = state == SessionState::FAILED ? "failed" :
            state == SessionState::CANCELED_SAFE ? "canceled" :
            state == SessionState::CONFLICTED ? "conflicted" : "pending";
        BOOST_CHECK_EQUAL(result.find_value("status").get_str(), expected);
        BOOST_CHECK(result.find_value("confirmation_state").get_str() != "payment_confirmed");
        // Without a requested chain observation only the stored failure or cancellation is known.
        const std::string outcome = state == SessionState::FAILED || state == SessionState::CONFLICTED ? "attention" :
            state == SessionState::CANCELED_SAFE ? "canceled" : "unknown";
        BOOST_CHECK_EQUAL(result.find_value("outcome").get_str(), outcome);
    }
    {
        // Core owns the outcome every frontend shows.
        PaymasterSessionObservation paid;
        paid.payment.txid = uint256::ONE;
        paid.payment.details_available = true;
        paid.payment.recipient_vout = 0;
        paid.payment.observation_available = true;
        paid.payment.confirmations = 1;
        for (const auto state : states) {
            const bool settled = state == SessionState::MEMPOOL || state == SessionState::CONFIRMED;
            const auto expected = state == SessionState::FAILED || state == SessionState::CONFLICTED
                ? ClientPaymentOutcome::ATTENTION
                : state == SessionState::CANCELED_SAFE ? ClientPaymentOutcome::CANCELED
                : settled ? ClientPaymentOutcome::PAID : ClientPaymentOutcome::PENDING;
            BOOST_CHECK(paid.Outcome(state, true) == expected);
            if (expected == ClientPaymentOutcome::PAID || expected == ClientPaymentOutcome::PENDING) {
                BOOST_CHECK(paid.Outcome(state, false) == ClientPaymentOutcome::UNKNOWN);
            } else {
                BOOST_CHECK(paid.Outcome(state, false) == expected);
            }
        }
        for (int missing{0}; missing < 5; ++missing) {
            auto partial{paid};
            if (missing == 0) partial.payment.txid.SetNull();
            if (missing == 1) partial.payment.details_available = false;
            if (missing == 2) partial.payment.recipient_vout.reset();
            if (missing == 3) partial.payment.confirmations = 0;
            if (missing == 4) partial.recovery.confirmations = 1;
            BOOST_CHECK(partial.Outcome(SessionState::CONFIRMED, true) == ClientPaymentOutcome::PENDING);
        }
        PaymasterSessionObservation recovered;
        recovered.recovery.txid = uint256::ONE;
        recovered.recovery.details_available = true;
        recovered.recovery.observation_available = true;
        recovered.recovery.confirmations = 1;
        BOOST_CHECK(recovered.Outcome(SessionState::CANCELED_SAFE, true) == ClientPaymentOutcome::RECOVERED);
        BOOST_CHECK(recovered.Outcome(SessionState::CANCELED_SAFE, false) == ClientPaymentOutcome::CANCELED);
        recovered.recovery.txid.SetNull();
        BOOST_CHECK(recovered.Outcome(SessionState::CANCELED_SAFE, true) == ClientPaymentOutcome::CANCELED);
        recovered.recovery.txid = uint256::ONE;
        recovered.recovery.observation_available = false;
        BOOST_CHECK(recovered.Outcome(SessionState::CANCELED_SAFE, true) == ClientPaymentOutcome::CANCELED);
        BOOST_CHECK_EQUAL(std::string{ClientPaymentOutcomeName(ClientPaymentOutcome::PAID)}, "paid");
        BOOST_CHECK_EQUAL(std::string{ClientPaymentOutcomeName(ClientPaymentOutcome::RECOVERED)}, "recovered");
    }
    BOOST_CHECK(!IsClientActiveSendExpired(std::chrono::milliseconds{119999}));
    BOOST_CHECK(IsClientActiveSendExpired(std::chrono::milliseconds{120000}));
    BOOST_CHECK(IsClientActiveSendExpired(std::chrono::milliseconds{120001}));
    // Core also owns when a return to the wallet may be suggested.
    for (const auto state : states) {
        const auto name = SessionStateName(state);
        BOOST_CHECK(ParseSessionStateName(name) == state);
        const auto suggested = ClientRecoverySuggestedAt(state, 1000);
        if (state == SessionState::FAILED || state == SessionState::CONFLICTED) {
            BOOST_CHECK(suggested == int64_t{0});
        } else if (state == SessionState::AUTHORIZED || state == SessionState::PENDING_PROVIDER) {
            BOOST_CHECK(suggested == 1000 + CLIENT_ACTIVE_SEND_SECONDS);
            BOOST_CHECK(!ClientRecoverySuggestedAt(state, 0));
        } else {
            BOOST_CHECK(!suggested);
        }
    }
    BOOST_CHECK(!ParseSessionStateName("confirmed"));
    BOOST_CHECK(!ParseSessionStateName("UNKNOWN"));
    PaymasterSessionObservation observation;
    observation.payment.details_available = true;
    observation.payment.recipient_vout = 0;
    observation.payment.observation_available = true;
    observation.payment.confirmations = 1;
    BOOST_CHECK(observation.PaymentConfirmed(SessionState::MEMPOOL));
    observation.recovery.confirmations = 1;
    observation.recovery.observation_available = true;
    BOOST_CHECK(!observation.PaymentConfirmed(SessionState::CONFIRMED));
    BOOST_CHECK_EQUAL(std::string{observation.Status(SessionState::CANCELED_SAFE)}, "canceled");
    observation.payment.confirmations = -1;
    BOOST_CHECK_EQUAL(std::string{observation.Status(SessionState::CANCELED_SAFE)}, "canceled");
}

BOOST_FIXTURE_TEST_CASE(session_payment_view_is_read_only_and_reorg_sensitive, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    using namespace wallet::paymaster_rpc::internal;
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440901";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER,
                                            100, session, error) == CreatePaymasterSessionResult::CREATED);
    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(m_wallet, session, request_id,
        uint256S("901"), 101, artifacts, error, nullptr, true, true), error);
    auto& attempt = artifacts.attempt;
    const auto transaction = MakeTransactionRef(artifacts.final_transaction);
    attempt.state = AttemptState::MEMPOOL;
    attempt.final_txid = transaction->GetHash();
    attempt.final_transaction = SerializePaymasterTestObject(artifacts.final_transaction);
    session.attempt_ids = {attempt.attempt_id};
    session.user_inputs = {artifacts.user_input};
    session.final_txid = attempt.final_txid;
    session.state = SessionState::CONFIRMED; // deliberately stale persisted state
    const auto* active_tip = WITH_LOCK(cs_main, return m_node.chainman->ActiveChain().Tip());
    BOOST_REQUIRE(active_tip);
    const auto block_hash = active_tip->GetBlockHash();
    const int block_height = active_tip->nHeight;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        m_wallet.SetLastBlockProcessed(block_height, block_hash);
    }
    auto& database = GetMockableDatabase(m_wallet);
    const MockableData records = database.m_records;
    database.FailWriteAt(0);
    PaymasterSessionObservation observation;
    BOOST_REQUIRE_MESSAGE(store.GetSessionObservation(session, observation, error), error);
    BOOST_CHECK(observation.payment.details_available);
    BOOST_CHECK(!observation.payment.observation_available);
    BOOST_CHECK(!observation.PaymentConfirmed(session.state));
    BOOST_REQUIRE(observation.payment.recipient_vout);
    BOOST_CHECK_EQUAL(*observation.payment.recipient_vout, 0U);
    BOOST_CHECK_EQUAL(observation.payment.recipient_amount.value, 1000);
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.mapWallet.try_emplace(transaction->GetHash(), transaction,
            TxStateConfirmed{block_hash, block_height, 0});
    }
    const UniValue confirmed = SessionToJSON(session, &store);
    BOOST_CHECK_EQUAL(confirmed.find_value("status").get_str(), "success");
    BOOST_CHECK(confirmed.find_value("payment_confirmed").get_bool());
    BOOST_CHECK(confirmed.find_value("observation_available").get_bool());
    const UniValue& payment = confirmed.find_value("payment_view").find_value("payment");
    BOOST_CHECK_EQUAL(payment.find_value("confirmations").getInt<int>(), 1);
    BOOST_CHECK_EQUAL(payment.find_value("block_hash").get_str(), block_hash.GetHex());
    BOOST_CHECK_EQUAL(payment.find_value("recipient").find_value("vout").getInt<int>(), 0);
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.mapWallet.at(transaction->GetHash()).m_state = TxStateInMempool{};
    }
    const UniValue reorged = SessionToJSON(session, &store);
    BOOST_CHECK(reorged.find_value("final").get_bool()); // terminal marker stays independent
    BOOST_CHECK(!reorged.find_value("payment_confirmed").get_bool());
    BOOST_CHECK_EQUAL(reorged.find_value("status").get_str(), "pending");
    BOOST_CHECK(reorged.find_value("payment_view").find_value("payment").find_value("block_hash").isNull());
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.mapWallet.at(transaction->GetHash()).m_state = TxStateConflicted{block_hash, block_height};
    }
    BOOST_CHECK_EQUAL(SessionToJSON(session, &store).find_value("status").get_str(), "conflicted");
    {
        LOCK(m_wallet.cs_wallet);
        auto altered = artifacts.final_transaction;
        altered.vin[0].scriptWitness.stack[0][0] ^= 1;
        m_wallet.mapWallet.at(transaction->GetHash()).tx = MakeTransactionRef(altered);
    }
    const UniValue invalid = SessionToJSON(session, &store);
    BOOST_CHECK(!invalid.find_value("payment_confirmed").get_bool());
    // A failed observation is unknown, never "pending" or "unconfirmed".
    BOOST_CHECK(!invalid.find_value("observation_available").get_bool());
    BOOST_CHECK_EQUAL(invalid.find_value("status").get_str(), "unknown");
    BOOST_CHECK_EQUAL(invalid.find_value("confirmation_state").get_str(), "unknown");
    BOOST_CHECK_EQUAL(invalid.find_value("broadcast_state").get_str(), "unknown");
    BOOST_CHECK_EQUAL(invalid.find_value("payment_view").find_value("error").get_str(),
                      "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH");
    // A tombstone retains identity and terminal state, never payment proof.
    session.attempt_ids.clear();
    const UniValue pruned = SessionToJSON(session, &store);
    BOOST_CHECK_EQUAL(pruned.find_value("status").get_str(), "unknown");
    BOOST_CHECK(!pruned.find_value("observation_available").get_bool());
    BOOST_CHECK(!pruned.find_value("payment_view").find_value("payment").find_value("details_available").get_bool());
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    BOOST_CHECK(database.m_records == records);
    database.ClearFailureInjection();
}

BOOST_AUTO_TEST_CASE(session_payment_snapshot_rejects_unknown_current_attempt)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts previous;
    ValidClientResultArtifacts current;
    SeedClientFallbackViewPayment(*this, session, previous, current);
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const auto valid_rows = database.m_records;
    const auto valid_session = session;
    BOOST_REQUIRE(previous.attempt.provider_id != current.attempt.provider_id);
    const auto snapshot = paymaster_app::CaptureSessionPayment(session, &store);
    BOOST_REQUIRE(snapshot.provider_id);
    BOOST_CHECK(*snapshot.provider_id == current.attempt.provider_id);
    BOOST_REQUIRE(snapshot.service_fee_cents);
    BOOST_CHECK_EQUAL(snapshot.service_fee_cents->value, 20);
    BOOST_REQUIRE(snapshot.user_total_cents);
    BOOST_CHECK_EQUAL(snapshot.user_total_cents->value, 1020);
    const auto resolved = paymaster_app::CaptureClientSession(store, session, "refresh");
    BOOST_CHECK(resolved.session.provider_id == snapshot.provider_id);
    BOOST_CHECK(database.m_records == valid_rows);

    for (int scenario = 0; scenario < 14; ++scenario) {
        BOOST_TEST_CONTEXT("current snapshot scenario " << scenario) {
            database.m_records = valid_rows;
            session = valid_session;
            const char* expected_error = "PAYMASTER_SESSION_ATTEMPT_DATABASE_READ";
            {
                LOCK(m_wallet.cs_wallet);
                auto batch = m_wallet.GetDatabase().MakeBatch();
                const auto key = std::make_pair(DBKeys::PAYMASTER_ATTEMPT, current.attempt.attempt_id);
                auto invalid = current.attempt;
                if (scenario == 0) {
                    BOOST_REQUIRE(batch->Erase(key));
                } else if (scenario == 1 || scenario == 2) {
                    const uint16_t version = ProviderAttempt::CURRENT_VERSION + (scenario == 2);
                    BOOST_REQUIRE(batch->Write(key, version));
                } else {
                    if (scenario == 3) invalid.attempt_id = uint256S("d9");
                    if (scenario == 4) invalid.session_id = uint256S("da");
                    if (scenario == 5) {
                        invalid.client_manifest.manifest_id = uint256S("db");
                        expected_error = "PAYMASTER_PERSISTED_MANIFEST_BINDING_MISMATCH";
                    }
                    if (scenario == 6) {
                        invalid.client_manifest.service_fee = DDCents{21};
                        invalid.client_manifest.manifest_id = GetClientAuthorizationManifestId(invalid.client_manifest);
                        expected_error = "PAYMASTER_CLIENT_AUTH_BINDING_MISMATCH";
                    }
                    if (scenario == 7) {
                        ++invalid.client_manifest.version;
                        expected_error = "PAYMASTER_PERSISTED_MANIFEST_BINDING_MISMATCH";
                    }
                    if (scenario == 8) {
                        invalid.client_manifest = {};
                        expected_error = "PAYMASTER_CLIENT_AUTH_MANIFEST_REQUIRED";
                    }
                    if (scenario == 9) {
                        // Never pair the current txid with another attempt's terms.
                        session.final_txid = previous.attempt.unsigned_txid;
                        expected_error = "PAYMASTER_FINAL_SESSION_BINDING_MISMATCH";
                    }
                    if (scenario == 10) {
                        invalid.client_manifest.provider_id = previous.attempt.provider_id;
                        invalid.client_manifest.manifest_id = GetClientAuthorizationManifestId(invalid.client_manifest);
                        expected_error = "PAYMASTER_PERSISTED_MANIFEST_BINDING_MISMATCH";
                    }
                    if (scenario == 11) {
                        invalid.unsigned_intent.clear();
                        expected_error = "PAYMASTER_PERSISTED_INTENT_CORRUPT";
                    }
                    if (scenario == 12) {
                        invalid.client_manifest.service_fee = DDCents{std::numeric_limits<int64_t>::max()};
                        invalid.client_manifest.manifest_id = GetClientAuthorizationManifestId(invalid.client_manifest);
                        expected_error = "PAYMASTER_CLIENT_AUTH_AMOUNT_INVALID";
                    }
                    if (scenario == 13) {
                        invalid.signed_quote.clear();
                        expected_error = "PAYMASTER_PROVIDER_AUTHORIZATION_ARTIFACT_ENCODING";
                    }
                    BOOST_REQUIRE(batch->Write(key, invalid));
                    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterSession(session));
                }
            }
            CheckUnreadableClientArtifact(*this, session, expected_error, /*check_payment_snapshot=*/true);
        }
    }
}

BOOST_AUTO_TEST_CASE(session_payment_snapshot_preserves_unquoted_current_attempt)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts previous;
    ValidClientResultArtifacts current;
    SeedClientFallbackViewPayment(*this, session, previous, current);
    PaymasterStore store{m_wallet};
    ProviderAttempt pending;
    pending.attempt_id = current.attempt.attempt_id;
    pending.session_id = session.session_id;
    pending.provider_id = current.attempt.provider_id;
    pending.provider_identity_key = current.attempt.provider_identity_key;
    pending.client_nonce = current.attempt.client_nonce;
    pending.privacy_profile = current.attempt.privacy_profile;
    pending.unsigned_intent = current.attempt.unsigned_intent;
    pending.created_at = pending.updated_at = 102;
    for (const auto state : {AttemptState::CANDIDATE, AttemptState::REJECTED, AttemptState::QUOTE_EXPIRED}) {
        pending.state = state;
        {
            LOCK(m_wallet.cs_wallet);
            BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(pending));
        }
        const auto before = GetMockableDatabase(m_wallet).m_records;
        const auto snapshot = paymaster_app::CaptureSessionPayment(session, &store);
        BOOST_CHECK(!snapshot.provider_id);
        BOOST_CHECK(!snapshot.service_fee_cents);
        BOOST_CHECK(!snapshot.payment_cents);
        BOOST_CHECK(!snapshot.user_total_cents);
        BOOST_REQUIRE(snapshot.requested_amount_cents);
        BOOST_CHECK_EQUAL(snapshot.requested_amount_cents->value, 1000);
        BOOST_CHECK(snapshot.subtract_paymaster_fee_from_amount == std::optional<bool>{false});
        const auto resolved = paymaster_app::CaptureClientSession(store, session, "refresh");
        BOOST_REQUIRE(resolved.view.attempt);
        BOOST_CHECK(resolved.view.attempt->attempt_id == pending.attempt_id);
        BOOST_CHECK(!resolved.session.service_fee_cents);
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    }
}

BOOST_AUTO_TEST_CASE(capacity_replay_readiness_requires_exact_stored_response)
{
    using namespace wallet::paymaster_rpc::internal;
    ProviderReadiness readiness;
    BOOST_CHECK(!CapacityRequestMayProceed(readiness, false));
    BOOST_CHECK(!CapacityRequestMayProceed(readiness, true));
    for (const auto* error : {"PAYMASTER_OPERATIONAL_SLOT_MISSING",
                             "PAYMASTER_SAFETY_LIMIT_EXHAUSTED"}) {
        readiness.errors = {error};
        BOOST_CHECK(!CapacityRequestMayProceed(readiness, false));
        BOOST_CHECK(CapacityRequestMayProceed(readiness, true));
    }
    readiness.errors = {"PAYMASTER_OPERATIONAL_SLOT_MISSING",
                        "PAYMASTER_SAFETY_LIMIT_EXHAUSTED"};
    BOOST_CHECK(CapacityRequestMayProceed(readiness, true));
    for (const auto* error : {"PAYMASTER_REQUIRES_READY_TXINDEX",
                             "PAYMASTER_POLICY_NOT_FOUND",
                             "PAYMASTER_POOL_RECONCILIATION_FAILED",
                             "UNKNOWN_READINESS_FAILURE"}) {
        readiness.errors = {"PAYMASTER_OPERATIONAL_SLOT_MISSING", error};
        BOOST_CHECK(!CapacityRequestMayProceed(readiness, true));
    }
    readiness.errors.clear();
    readiness.ready = true;
    BOOST_CHECK(CapacityRequestMayProceed(readiness, false));
    BOOST_CHECK(CapacityRequestMayProceed(readiness, true));
}

BOOST_AUTO_TEST_CASE(provider_attempt_serialization_is_current_only)
{
    ProviderAttempt current;
    current.session_id = uint256S("01");
    current.attempt_id = uint256S("02");
    current.accepted_client_manifest_id = uint256S("03");
    current.client_manifest_accepted_at = 100;
    current.capacity_proof_claim_candidate = {4, 5, 6};
    current.quote_response_claim_candidate = {7, 8, 9};
    CDataStream current_stream{SER_NETWORK, ::PROTOCOL_VERSION};
    current_stream << current;
    ProviderAttempt current_roundtrip;
    current_stream >> current_roundtrip;
    BOOST_CHECK_EQUAL(current_roundtrip.version,
                      ProviderAttempt::CURRENT_VERSION);
    BOOST_CHECK_EQUAL(current_roundtrip.accepted_client_manifest_id,
                      current.accepted_client_manifest_id);
    BOOST_CHECK_EQUAL(current_roundtrip.client_manifest_accepted_at,
                      current.client_manifest_accepted_at);
    BOOST_CHECK(current_roundtrip.capacity_proof_claim_candidate ==
                current.capacity_proof_claim_candidate);
    BOOST_CHECK(current_roundtrip.quote_response_claim_candidate ==
                current.quote_response_claim_candidate);

    for (const uint16_t outdated_version :
         {uint16_t{12},
          uint16_t{ProviderAttempt::CURRENT_VERSION - 1}}) {
        ProviderAttempt outdated{current};
        outdated.version = outdated_version;
        CDataStream outdated_stream{SER_NETWORK, ::PROTOCOL_VERSION};
        outdated_stream << outdated;
        ProviderAttempt decoded;
        outdated_stream >> decoded;
        BOOST_CHECK(outdated_stream.empty());
        BOOST_CHECK_EQUAL(decoded.version, outdated_version);
        BOOST_CHECK(decoded.accepted_client_manifest_id ==
                    current.accepted_client_manifest_id);
        BOOST_CHECK(decoded.capacity_proof_claim_candidate ==
                    current.capacity_proof_claim_candidate);
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(!WalletBatch{m_wallet.GetDatabase()}
                         .WritePaymasterAttempt(decoded));
    }
}

BOOST_AUTO_TEST_CASE(outdated_session_records_fail_without_mutation)
{
    constexpr auto request_id =
        "550e8400-e29b-41d4-a716-44665544f001";
    PaymentSession outdated;
    outdated.version = PaymentSession::CURRENT_VERSION - 1;
    outdated.request_id = request_id;
    outdated.session_id = uint256S("f001");
    outdated.canonical_request_hash = uint256S("f002");
    outdated.created_at = 100;
    outdated.updated_at = 100;

    DataStream key_stream;
    key_stream << std::make_pair(DBKeys::PAYMASTER_SESSION,
                                 std::string{request_id});
    const SerializeData key{key_stream.begin(), key_stream.end()};
    auto& database = GetMockableDatabase(m_wallet);
    PaymasterStore store{m_wallet};

    for (const bool shortened_layout : {false, true}) {
        CDataStream value_stream{SER_DISK, CLIENT_VERSION};
        value_stream << outdated;
        SerializeData value{value_stream.begin(), value_stream.end()};
        if (shortened_layout) {
            // PaymentSession v3 ended before the v4 amount and two flags.
            BOOST_REQUIRE_GE(value.size(), 10U);
            value.resize(value.size() - 10);
        }
        database.m_records[key] = std::move(value);
        const MockableData before{database.m_records};

        PaymentSession loaded;
        std::string error;
        {
            LOCK(m_wallet.cs_wallet);
            WalletBatch batch{m_wallet.GetDatabase()};
            BOOST_CHECK(batch.ReadPaymasterSessionWithStatus(
                            request_id, loaded) ==
                        DatabaseReadStatus::UNSUPPORTED_VERSION);
            BOOST_CHECK_EQUAL(loaded.version,
                              PaymentSession::CURRENT_VERSION - 1);
        }
        BOOST_CHECK(store.CreateOrJoinSession(
                        request_id, outdated.canonical_request_hash,
                        FeeMode::DGB, 101, loaded, error) ==
                    CreatePaymasterSessionResult::DATABASE_ERROR);
        BOOST_CHECK_EQUAL(
            error,
            "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=PaymentSession found=3 expected=4");
        BOOST_CHECK(database.m_records == before);
        BOOST_CHECK(!store.GetSessionByRequestId(request_id, loaded));
        BOOST_CHECK(database.m_records == before);
    }

    CDataStream current_but_truncated{SER_DISK, CLIENT_VERSION};
    current_but_truncated << PaymentSession::CURRENT_VERSION;
    database.m_records[key] = SerializeData{current_but_truncated.begin(),
                                            current_but_truncated.end()};
    const MockableData corrupt_before{database.m_records};
    PaymentSession corrupt;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_CHECK(batch.ReadPaymasterSessionWithStatus(
                        request_id, corrupt) ==
                    DatabaseReadStatus::READ_ERROR);
    }
    std::string error;
    BOOST_CHECK(store.CreateOrJoinSession(
                    request_id, outdated.canonical_request_hash,
                    FeeMode::DGB, 101, corrupt, error) ==
                CreatePaymasterSessionResult::DATABASE_ERROR);
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_PERSISTED_SESSION");
    BOOST_CHECK(database.m_records == corrupt_before);
}


BOOST_AUTO_TEST_CASE(session_lookup_distinguishes_absence_from_read_failure)
{
    constexpr auto request_id = "550e8400-e29b-41d4-a716-44665544f005";
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    PaymentSession session;
    UniValue by_request{UniValue::VOBJ};
    by_request.pushKV("request_id", request_id);
    BOOST_CHECK(!paymaster_rpc::internal::FindSession(by_request, store, session));
    std::string error;
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("f005"), FeeMode::PAYMASTER,
                                           100, session, error) == CreatePaymasterSessionResult::CREATED);
    UniValue by_session{UniValue::VOBJ};
    by_session.pushKV("session_id", session.session_id.GetHex());
    const std::vector<UniValue> lookups{by_request, by_session};
    const auto check_lookup = [&](const char* expected_error) {
        const auto before = database.m_records;
        for (const auto& lookup : lookups) {
            PaymentSession loaded;
            if (expected_error) {
                BOOST_CHECK_EXCEPTION(paymaster_rpc::internal::FindSession(lookup, store, loaded), ApplicationError,
                    [&](const ApplicationError& failure) {
                        return failure.kind == ErrorKind::WALLET && failure.code == expected_error &&
                               failure.what() == std::string{expected_error} &&
                               failure.disposition == ErrorDisposition::RECONCILE && !failure.session_absent;
                    });
                BOOST_CHECK_EXCEPTION(paymaster_rpc::internal::InvokePaymasterService([&]() -> UniValue {
                    return UniValue{paymaster_rpc::internal::FindSession(lookup, store, loaded)};
                }), UniValue,
                    [&](const UniValue& failure) {
                        const auto& data = failure.find_value("data");
                        return failure.find_value("code").getInt<int>() == RPC_WALLET_ERROR &&
                               failure.find_value("message").get_str() == expected_error &&
                               data.find_value("paymaster_code").get_str() == expected_error &&
                               data.find_value("disposition").get_str() == "reconcile" &&
                               !data.exists("session_absent");
                    });
            } else {
                BOOST_REQUIRE(paymaster_rpc::internal::FindSession(lookup, store, loaded));
                BOOST_CHECK_EQUAL(loaded.request_id, request_id);
                BOOST_CHECK(loaded.session_id == session.session_id);
            }
        }
        BOOST_CHECK(database.m_records == before);
    };
    check_lookup(nullptr);
    database.m_pass = false;
    check_lookup("PAYMASTER_SESSION_READ_FAILED");
    database.m_pass = true;

    const auto record_key = [&](const std::string& type) {
        DataStream stream;
        stream << std::make_pair(type, std::string{request_id});
        return SerializeData{stream.begin(), stream.end()};
    };
    const auto session_key = record_key(DBKeys::PAYMASTER_SESSION);
    const auto tombstone_key = record_key(DBKeys::PAYMASTER_TOMBSTONE);
    const auto saved_session = database.m_records.at(session_key);
    IdempotencyTombstone tombstone;
    tombstone.request_id = request_id;
    tombstone.session_id = session.session_id;
    tombstone.canonical_request_hash = session.canonical_request_hash;
    tombstone.final_state = SessionState::FAILED;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterTombstone(tombstone));
    }
    const auto saved_tombstone = database.m_records.at(tombstone_key);
    // Unreadable live state must not fall back to a readable completion record.
    for (const bool corrupt_tombstone : {false, true}) {
        if (corrupt_tombstone) database.m_records.erase(session_key);
        const auto& key = corrupt_tombstone ? tombstone_key : session_key;
        const uint16_t version = corrupt_tombstone ? IdempotencyTombstone::CURRENT_VERSION : PaymentSession::CURRENT_VERSION;
        for (const bool future_version : {false, true}) {
            CDataStream value{SER_DISK, CLIENT_VERSION};
            value << static_cast<uint16_t>(version + (future_version ? 1 : 0));
            database.m_records[key] = SerializeData{value.begin(), value.end()};
            check_lookup(future_version ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_SESSION_READ_FAILED");
        }
        database.m_records[key] = corrupt_tombstone ? saved_tombstone : saved_session;
    }
    // A retained completion remains a found session through either identifier.
    check_lookup(nullptr);
    database.m_records.erase(tombstone_key);
    BOOST_CHECK(!paymaster_rpc::internal::FindSession(by_request, store, session));
    const auto orphaned = database.m_records;
    BOOST_CHECK_EXCEPTION(paymaster_rpc::internal::FindSession(by_session, store, session), ApplicationError,
        [](const ApplicationError& failure) {
            return failure.kind == ErrorKind::WALLET && failure.code == "PAYMASTER_SESSION_READ_FAILED" &&
                   failure.disposition == ErrorDisposition::RECONCILE && !failure.session_absent;
        });
    BOOST_CHECK(database.m_records == orphaned);
}

BOOST_AUTO_TEST_CASE(result_processing_distinguishes_session_absence_damage_and_ineligibility)
{
    constexpr auto request_id = "550e8400-e29b-41d4-a716-44665544f006";
    Manager manager{true};
    WalletContext context;
    context.paymaster = &manager;
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const auto expect_error = [&](const char* expected) {
        const auto before = database.m_records;
        BOOST_CHECK_EXCEPTION(paymaster_rpc::internal::InvokePaymasterService([&]() -> UniValue {
            paymaster_app::ProcessPaymasterResult(context, m_wallet, request_id);
            return {};
        }), UniValue, [&](const UniValue& failure) {
            const auto& data = failure.find_value("data");
            return failure.find_value("code").getInt<int>() == RPC_WALLET_ERROR &&
                   data.find_value("paymaster_code").get_str() == expected &&
                   data.find_value("disposition").get_str() == "reconcile" &&
                   data.find_value("session_absent").isNull();
        });
        BOOST_CHECK(database.m_records == before);
        BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
    };
    expect_error("PAYMASTER_SESSION_NOT_FOUND");
    PaymentSession session;
    std::string error;
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("f006"), FeeMode::PAYMASTER,
                                           100, session, error) == CreatePaymasterSessionResult::CREATED);
    expect_error("PAYMASTER_SESSION_RESULT_INELIGIBLE");
    database.m_pass = false;
    expect_error("PAYMASTER_SESSION_READ_FAILED");
    database.m_pass = true;

    const auto record_key = [&](const std::string& type) {
        DataStream stream;
        stream << std::make_pair(type, std::string{request_id});
        return SerializeData{stream.begin(), stream.end()};
    };
    const auto session_key = record_key(DBKeys::PAYMASTER_SESSION);
    const auto tombstone_key = record_key(DBKeys::PAYMASTER_TOMBSTONE);
    const auto saved_session = database.m_records.at(session_key);
    IdempotencyTombstone tombstone;
    tombstone.request_id = request_id;
    tombstone.session_id = session.session_id;
    tombstone.canonical_request_hash = session.canonical_request_hash;
    tombstone.final_state = SessionState::FAILED;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterTombstone(tombstone));
    }
    const auto saved_tombstone = database.m_records.at(tombstone_key);
    for (const bool use_tombstone : {false, true}) {
        if (use_tombstone) database.m_records.erase(session_key);
        const auto& key = use_tombstone ? tombstone_key : session_key;
        const uint16_t version = use_tombstone ? IdempotencyTombstone::CURRENT_VERSION : PaymentSession::CURRENT_VERSION;
        for (const bool future : {false, true}) {
            CDataStream value{SER_DISK, CLIENT_VERSION};
            value << static_cast<uint16_t>(version + (future ? 1 : 0));
            database.m_records[key] = SerializeData{value.begin(), value.end()};
            expect_error(future ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_SESSION_READ_FAILED");
        }
        database.m_records[key] = use_tombstone ? saved_tombstone : saved_session;
    }
    // Retained completion data is present but has no live provider attempt.
    expect_error("PAYMASTER_SESSION_RESULT_INELIGIBLE");
}

BOOST_AUTO_TEST_CASE(auto_dispatch_rejects_unreadable_session_before_funding_or_signing)
{
    constexpr auto request_id = "550e8400-e29b-41d4-a716-44665544f003";
    m_wallet.EnsureDDWallet();
    auto& dd_wallet = *m_wallet.GetDDWallet();
    dd_wallet.AddDDUTXO(COutPoint{uint256S("f004"), 0}, 10000);
    PaymasterSendOptions options;
    options.fee_mode = FeeMode::AUTO;
    options.send_options.pushKV("request_id", request_id);
    options.send_options.pushKV("maximum_paymaster_fee_cents", 100);
    JSONRPCRequest request;
    std::vector<COutPoint> inputs;
    const std::vector<COutPoint>* preset{nullptr};
    auto& database = GetMockableDatabase(m_wallet);
    PaymasterStore store{m_wallet};
    const auto tx_count = m_wallet.mapWallet.size();
    const auto dispatch = [&] {
        return PrepareDigiDollarFeeFunding(request, m_wallet, dd_wallet, {},
            1, options, preset);
    };
    const auto expect_error = [&](const char* message) {
        const auto before = database.m_records;
        BOOST_CHECK_EXCEPTION(dispatch(), UniValue, [&](const UniValue& error) {
            return error.find_value("code").getInt<int>() == RPC_WALLET_ERROR &&
                   error.find_value("message").get_str() == message;
        });
        BOOST_CHECK(database.m_records == before);
        BOOST_CHECK_EQUAL(m_wallet.mapWallet.size(), tx_count);
        BOOST_CHECK(inputs.empty());
        BOOST_CHECK(preset == nullptr);
    };
    PaymentSession session;
    BOOST_CHECK(store.GetSessionByRequestIdWithStatus(request_id, session) == DatabaseReadStatus::NOT_FOUND);
    for (const bool tombstone : {false, true}) {
        DataStream key_stream;
        key_stream << std::make_pair(tombstone ? DBKeys::PAYMASTER_TOMBSTONE : DBKeys::PAYMASTER_SESSION,
                                    std::string{request_id});
        const SerializeData key{key_stream.begin(), key_stream.end()};
        for (const bool unknown_version : {false, true}) {
            CDataStream value{SER_DISK, CLIENT_VERSION};
            const uint16_t version = tombstone ? IdempotencyTombstone::CURRENT_VERSION : PaymentSession::CURRENT_VERSION;
            // A readable future version and a truncated current record must
            // both stop AUTO before it can choose the ordinary payment path.
            value << static_cast<uint16_t>(version + (unknown_version ? 1 : 0));
            database.m_records[key] = SerializeData{value.begin(), value.end()};
            expect_error(unknown_version ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_SESSION_READ_FAILED");
        }
        database.m_records.erase(key);
    }
    database.m_pass = false;
    expect_error("PAYMASTER_SESSION_READ_FAILED");
    database.m_pass = true;
    BOOST_CHECK(store.GetSessionByRequestIdWithStatus(request_id, session) == DatabaseReadStatus::NOT_FOUND);
    BOOST_CHECK_EQUAL(dd_wallet.GetTotalDDBalance(), 10000);
}

BOOST_AUTO_TEST_CASE(prune_rejects_unreadable_attempt_without_mutation)
{
    constexpr auto request_id =
        "550e8400-e29b-41d4-a716-44665544f002";
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    BOOST_REQUIRE(store.CreateOrJoinSession(
                      request_id, uint256S("f010"), FeeMode::DGB, 100,
                      session, error) ==
                  CreatePaymasterSessionResult::CREATED);

    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("f011");
    attempt.provider_id = uint256S("f012");
    attempt.created_at = attempt.updated_at = 101;
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::AddAttempt(store, request_id, attempt, error));
    BOOST_REQUIRE(store.TransitionSession(
        request_id, SessionState::FAILED, PendingPhase::NONE, {}, 102,
        error));
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, attempt));

    DataStream attempt_key_stream;
    attempt_key_stream << std::make_pair(DBKeys::PAYMASTER_ATTEMPT,
                                         attempt.attempt_id);
    const SerializeData attempt_key{attempt_key_stream.begin(),
                                    attempt_key_stream.end()};
    auto& database = GetMockableDatabase(m_wallet);
    const MockableData valid_state{database.m_records};

    ProviderAttempt outdated{attempt};
    outdated.version = ProviderAttempt::CURRENT_VERSION - 1;
    CDataStream outdated_stream{SER_DISK, CLIENT_VERSION};
    outdated_stream << outdated;
    database.m_records[attempt_key] = SerializeData{outdated_stream.begin(),
                                                    outdated_stream.end()};
    const MockableData outdated_state{database.m_records};
    BOOST_CHECK(!store.PruneFinalSession(request_id, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=ProviderAttempt found=14 expected=15");
    BOOST_CHECK(database.m_records == outdated_state);

    database.m_records = valid_state;
    CDataStream current_but_truncated{SER_DISK, CLIENT_VERSION};
    current_but_truncated << ProviderAttempt::CURRENT_VERSION;
    database.m_records[attempt_key] =
        SerializeData{current_but_truncated.begin(),
                      current_but_truncated.end()};
    const MockableData corrupt_state{database.m_records};
    BOOST_CHECK(!store.PruneFinalSession(request_id, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PRUNE_ATTEMPT_READ_FAILED");
    BOOST_CHECK(database.m_records == corrupt_state);
}

BOOST_AUTO_TEST_CASE(announcement_sequence_is_durable_and_nonzero)
{
    WalletBatch batch{m_wallet.GetDatabase()};
    uint64_t sequence{0};
    BOOST_CHECK(!batch.ReadPaymasterAnnouncementSequence(sequence));
    BOOST_CHECK(!batch.WritePaymasterAnnouncementSequence(0));
    BOOST_REQUIRE(batch.WritePaymasterAnnouncementSequence(1));
    sequence = 0;
    BOOST_REQUIRE(batch.ReadPaymasterAnnouncementSequence(sequence));
    BOOST_CHECK_EQUAL(sequence, 1U);
    BOOST_REQUIRE(batch.WritePaymasterAnnouncementSequence(sequence + 1));
    BOOST_REQUIRE(batch.ReadPaymasterAnnouncementSequence(sequence));
    BOOST_CHECK_EQUAL(sequence, 2U);
}

BOOST_AUTO_TEST_CASE(create_or_join_is_idempotent_and_indexed)
{
    PaymasterStore store{m_wallet};
    PaymentSession created;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440000";

    BOOST_CHECK(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::AUTO, 100,
                                          created, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_CHECK(!created.session_id.IsNull());

    PaymentSession joined;
    BOOST_CHECK(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::AUTO, 101,
                                          joined, error) == CreatePaymasterSessionResult::JOINED);
    BOOST_CHECK_EQUAL(joined.session_id, created.session_id);

    PaymentSession by_session_id;
    BOOST_CHECK(store.GetSessionBySessionId(created.session_id, by_session_id));
    BOOST_CHECK_EQUAL(by_session_id.request_id, request_id);

    PaymentSession conflict;
    BOOST_CHECK(store.CreateOrJoinSession(request_id, uint256S("02"), FeeMode::AUTO, 102,
                                          conflict, error) == CreatePaymasterSessionResult::CONFLICT);
    BOOST_CHECK_EQUAL(error, "PAYMASTER_REQUEST_ID_CONFLICT");
}

BOOST_AUTO_TEST_CASE(client_gross_payment_order_is_durable_and_conflict_checked)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440090";

    BOOST_REQUIRE(store.CreateOrJoinSession(
                      request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                      session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(store.BindClientPaymentOrder(
        request_id, DDCents{5000},
        /*subtract_paymaster_fee_from_amount=*/true,
        /*send_all_spendable_dd=*/true, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK_EQUAL(session.requested_amount.value, 5000);
    BOOST_CHECK(session.subtract_paymaster_fee_from_amount);
    BOOST_CHECK(session.send_all_spendable_dd);

    BOOST_CHECK(store.BindClientPaymentOrder(
        request_id, DDCents{5000}, true, true, error));
    BOOST_CHECK(!store.BindClientPaymentOrder(
        request_id, DDCents{4999}, true, true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PERSISTED_CLIENT_ORDER_CONFLICT");
}

BOOST_AUTO_TEST_CASE(reservations_share_standard_wallet_locks)
{
    PaymasterStore store{m_wallet};
    PaymentSession first;
    std::string error;
    constexpr auto first_id = "550e8400-e29b-41d4-a716-446655440001";
    constexpr auto second_id = "550e8400-e29b-41d4-a716-446655440002";
    const COutPoint input{uint256::ONE, 7};

    BOOST_REQUIRE(store.CreateOrJoinSession(first_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                                            first, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_CHECK(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, first_id, {{input, ReservationRole::USER_DD}},
                                    FeeMode::PAYMASTER, 101, error));
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(m_wallet.IsLockedCoin(input));
    }
    BOOST_CHECK(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, first_id, {{input, ReservationRole::USER_DD}},
                                    FeeMode::PAYMASTER, 102, error));
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));

    PaymentSession second;
    BOOST_REQUIRE(store.CreateOrJoinSession(second_id, uint256S("02"), FeeMode::PAYMASTER, 100,
                                            second, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, second_id, {{input, ReservationRole::USER_DD}},
                                     FeeMode::PAYMASTER, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INPUT_ALREADY_RESERVED");
}

BOOST_AUTO_TEST_CASE(generic_resubmission_excludes_unmarked_payments_and_signed_alternatives)
{
    LOCK(m_wallet.cs_wallet);
    const auto dedicated = [&](const CTransaction& payment) {
        return PaymasterInputReservations{&m_wallet}.RequiresPaymasterResubmission(payment);
    };
    WalletBatch batch{m_wallet.GetDatabase()};
    CMutableTransaction tx;
    tx.vin.emplace_back(COutPoint{uint256::ONE, 1});
    tx.vout.emplace_back(0, CScript{} << OP_TRUE);
    const CTransaction dgb{tx};
    tx.SetDigiDollarType(::DD_TX_TRANSFER);
    const CTransaction original{tx};
    BOOST_CHECK(!dedicated(original));
    BOOST_REQUIRE(batch.WritePaymasterUnsignedTx(original.GetHash(), uint256S("02"), false));
    BOOST_CHECK(dedicated(original));

    tx.vout.front().scriptPubKey << OP_TRUE;
    const CTransaction other{tx};
    BOOST_CHECK(!dedicated(other));
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request = "550e8400-e29b-41d4-a716-446655440001";
    BOOST_REQUIRE(store.CreateOrJoinSession(request, uint256::ONE, FeeMode::PAYMASTER, 100,
                                            session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request,
        {{tx.vin.front().prevout, ReservationRole::USER_DD}}, FeeMode::PAYMASTER, 101, error));
    BOOST_CHECK(dedicated(other));
    BOOST_CHECK(!dedicated(dgb));
    tx.vin.front().prevout.n = 2;
    BOOST_CHECK(!dedicated(CTransaction{tx}));

    // A replacement may first reach the provider through the network.
    tx.vin.front().nSequence = MAX_BIP125_RBF_SEQUENCE;
    BOOST_CHECK(!dedicated(CTransaction{tx}));
    CKey key;
    key.MakeNewKey(true);
    TaprootBuilder builder;
    builder.Finalize(XOnlyPubKey{key.GetPubKey()});
    ProviderPoolEntry source;
    source.outpoint = tx.vin.front().prevout;
    source.purpose = PoolPurpose::OPERATIONAL;
    source.state = PoolEntryState::COMMITTED;
    source.script_pub_key = GetScriptForDestination(builder.GetOutput());
    source.dgb_value = DGBSatoshis{1000};
    source.confirmation_height = 1;
    source.reservation_id = uint256::ONE;
    source.updated_at = 102;
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({source}));
    BOOST_CHECK(dedicated(CTransaction{tx}));
    tx.vin.front().prevout.n = 3;
    BOOST_CHECK(!dedicated(CTransaction{tx}));
}

BOOST_AUTO_TEST_CASE(capacity_gated_quote_request_and_user_reservations_are_committed_atomically)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440020";
    constexpr int64_t now = 100;
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("20"), FeeMode::PAYMASTER,
                                            now, session, error) ==
                  CreatePaymasterSessionResult::CREATED);

    CKey provider_key, recipient_key;
    provider_key.MakeNewKey(true);
    recipient_key.MakeNewKey(true);
    TaprootBuilder recipient_builder;
    recipient_builder.Finalize(XOnlyPubKey{recipient_key.GetPubKey()});
    const COutPoint user_input{uint256S("21"), 1};
    PaymentIntent draft;
    draft.genesis_hash = uint256S("22");
    draft.provider_id = GetPaymasterId(XOnlyPubKey{provider_key.GetPubKey()});
    draft.request_id = request_id;
    draft.session_id = session.session_id;
    draft.client_nonce = uint256S("23");
    draft.canonical_request_hash = session.canonical_request_hash;
    draft.requested_fee_mode = session.fee_mode_requested;
    draft.user_dd_inputs = {user_input};
    draft.recipient_script = GetScriptForDestination(recipient_builder.GetOutput());
    draft.recipient_amount = DDCents{1000};
    draft.offer_id = uint256S("24");
    draft.funding_model = FundingModel::SPONSORED;
    draft.sponsorship_scope = SponsorshipScope::PUBLIC;
    draft.policy_hash = uint256S("25");
    draft.expires_at = now + 30;

    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("26");
    attempt.provider_id = draft.provider_id;
    attempt.provider_identity_key = XOnlyPubKey{provider_key.GetPubKey()};
    attempt.client_nonce = draft.client_nonce;
    attempt.unsigned_intent = SerializePaymasterTestObject(draft);
    attempt.created_at = attempt.updated_at = now;
    BOOST_REQUIRE_MESSAGE(store.PreparePaymentIntent(request_id, attempt, now, error), error);

    PaymasterCapacityRequest mismatched_capacity_request;
    mismatched_capacity_request.genesis_hash = draft.genesis_hash;
    mismatched_capacity_request.provider_id = draft.provider_id;
    mismatched_capacity_request.request_id = draft.request_id;
    mismatched_capacity_request.session_id = draft.session_id;
    mismatched_capacity_request.client_nonce = draft.client_nonce;
    mismatched_capacity_request.funding_model = FundingModel::USER_PAID;
    mismatched_capacity_request.requires_carrier = false;
    mismatched_capacity_request.created_at = now;
    mismatched_capacity_request.expires_at = now + 20;
    BOOST_CHECK(!store.PrepareCapacityRequest(
        request_id, attempt.attempt_id,
        SerializePaymasterTestObject(mismatched_capacity_request), now,
        error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_REQUEST_BINDING_MISMATCH");

    BOOST_REQUIRE_MESSAGE(CommitTestCapacitySnapshot(
                              store, request_id, attempt.attempt_id, draft, provider_key, now + 1,
                              error),
                          error);
    PaymasterQuoteRequest request;
    request.intent = draft;
    request.intent.user_input_proofs = {
        {user_input, std::vector<unsigned char>(64, 1)}};
    const auto request_bytes = SerializePaymasterTestObject(request);
    BOOST_REQUIRE_MESSAGE(store.FinalizePaymentIntent(
                              request_id, attempt.attempt_id, request_bytes, now + 3, error),
                          error);
    BOOST_CHECK(store.FinalizePaymentIntent(
        request_id, attempt.attempt_id, request_bytes, now + 4, error));

    PaymentSession stored_session;
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, stored_session));
    BOOST_CHECK(stored_session.state == SessionState::INPUTS_RESERVED);
    BOOST_CHECK(stored_session.user_inputs == std::vector<COutPoint>{user_input});
    BOOST_REQUIRE_EQUAL(stored_session.attempt_ids.size(), 1U);
    BOOST_CHECK(stored_session.attempt_ids.front() == attempt.attempt_id);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, user_input));
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(m_wallet.IsLockedCoin(user_input));
    }
    ProviderAttempt stored_attempt;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, stored_attempt));
    BOOST_CHECK(stored_attempt.quote_request == request_bytes);
    BOOST_CHECK(stored_attempt.intent_hash == GetPaymentIntentHash(request.intent));

    // Sequential fallback is safe only before a user PSBT exists. Closing the
    // first attempt retains the exact USER_DD reservation for the next one.
    BOOST_REQUIRE_MESSAGE(store.AbandonClientAttemptForFallback(
                              request_id, attempt.attempt_id, now + 1, error),
                          error);
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, stored_attempt));
    BOOST_CHECK(stored_attempt.state == AttemptState::REJECTED);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, stored_session));
    BOOST_CHECK(stored_session.state == SessionState::INPUTS_RESERVED);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, user_input));

    // Explicitly abandoning the whole unsigned session is distinct from
    // fallback: it atomically releases the USER_DD reservation and leaves a
    // durable terminal failure record. This covers a UI cancel or a provider
    // directory becoming empty after the last candidate was rejected.
    auto abandon_database = DuplicateMockDatabase(m_wallet.GetDatabase());
    wallet::CWallet abandon_wallet{m_node.chain.get(),
                                   "client-abandon-unsigned",
                                   std::move(abandon_database)};
    PaymasterStore abandon_store{abandon_wallet};
    BOOST_REQUIRE_MESSAGE(abandon_store.AbandonUnsignedClientSession(
                              request_id, now + 2, error),
                          error);
    PaymentSession abandoned_session;
    ProviderAttempt abandoned_attempt;
    BOOST_REQUIRE(abandon_store.GetSessionByRequestId(request_id,
                                                       abandoned_session));
    BOOST_REQUIRE(abandon_store.GetAttempt(attempt.attempt_id,
                                            abandoned_attempt));
    BOOST_CHECK(abandoned_session.state == SessionState::FAILED);
    BOOST_CHECK(abandoned_attempt.state == AttemptState::REJECTED);
    BOOST_CHECK(!IsPaymasterInputReserved(abandon_wallet, user_input));
    {
        LOCK(abandon_wallet.cs_wallet);
        BOOST_CHECK(!abandon_wallet.IsLockedCoin(user_input));
    }
    BOOST_CHECK(abandon_store.AbandonUnsignedClientSession(
        request_id, now + 3, error));

    CKey fallback_provider_key;
    fallback_provider_key.MakeNewKey(true);
    draft.provider_id = GetPaymasterId(XOnlyPubKey{fallback_provider_key.GetPubKey()});
    draft.client_nonce = uint256S("27");
    ProviderAttempt fallback;
    fallback.attempt_id = uint256S("28");
    fallback.provider_id = draft.provider_id;
    fallback.provider_identity_key = XOnlyPubKey{fallback_provider_key.GetPubKey()};
    fallback.client_nonce = draft.client_nonce;
    fallback.unsigned_intent = SerializePaymasterTestObject(draft);
    fallback.created_at = fallback.updated_at = now + 2;
    BOOST_REQUIRE_MESSAGE(store.PreparePaymentIntent(
                              request_id, fallback, now + 2, error),
                          error);
    BOOST_REQUIRE_MESSAGE(CommitTestCapacitySnapshot(
                              store, request_id, fallback.attempt_id, draft, fallback_provider_key,
                              now + 3, error),
                          error);
    request.intent = draft;
    request.intent.user_input_proofs = {
        {user_input, std::vector<unsigned char>(64, 1)}};
    const auto fallback_request_bytes = SerializePaymasterTestObject(request);
    BOOST_REQUIRE_MESSAGE(store.FinalizePaymentIntent(
                              request_id, fallback.attempt_id, fallback_request_bytes, now + 5,
                              error),
                          error);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, stored_session));
    BOOST_REQUIRE_EQUAL(stored_session.attempt_ids.size(), 2U);
    BOOST_CHECK(stored_session.user_inputs == std::vector<COutPoint>{user_input});
}

BOOST_AUTO_TEST_CASE(unsigned_intent_survives_wallet_unlock_boundary_without_reselection)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440029";
    constexpr int64_t now = 200;
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("30"), FeeMode::PAYMASTER,
                                            now, session, error) ==
                  CreatePaymasterSessionResult::CREATED);

    CKey provider_key, recipient_key;
    provider_key.MakeNewKey(true);
    recipient_key.MakeNewKey(true);
    TaprootBuilder recipient_builder;
    recipient_builder.Finalize(XOnlyPubKey{recipient_key.GetPubKey()});
    const COutPoint user_input{uint256S("31"), 0};
    PaymentIntent draft;
    draft.genesis_hash = uint256S("32");
    draft.provider_id = GetPaymasterId(XOnlyPubKey{provider_key.GetPubKey()});
    draft.request_id = request_id;
    draft.session_id = session.session_id;
    draft.client_nonce = uint256S("33");
    draft.canonical_request_hash = session.canonical_request_hash;
    draft.requested_fee_mode = session.fee_mode_requested;
    draft.user_dd_inputs = {user_input};
    draft.recipient_script = GetScriptForDestination(recipient_builder.GetOutput());
    draft.recipient_amount = DDCents{1000};
    draft.offer_id = uint256S("34");
    draft.funding_model = FundingModel::SPONSORED;
    draft.sponsorship_scope = SponsorshipScope::PUBLIC;
    draft.policy_hash = uint256S("35");
    draft.expires_at = now + 30;
    CDataStream encoded_draft{SER_NETWORK, ::PROTOCOL_VERSION};
    encoded_draft << draft;

    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("36");
    attempt.provider_id = draft.provider_id;
    attempt.provider_identity_key = XOnlyPubKey{provider_key.GetPubKey()};
    attempt.client_nonce = draft.client_nonce;
    const auto draft_bytes = MakeUCharSpan(encoded_draft);
    attempt.unsigned_intent.assign(draft_bytes.begin(), draft_bytes.end());
    attempt.created_at = attempt.updated_at = now;
    BOOST_REQUIRE_MESSAGE(store.PreparePaymentIntent(request_id, attempt, now, error), error);
    BOOST_REQUIRE_MESSAGE(CommitTestCapacitySnapshot(
                              store, request_id, attempt.attempt_id, draft, provider_key, now + 1,
                              error),
                          error);
    BOOST_REQUIRE(store.TransitionSession(request_id, SessionState::AWAITING_WALLET_UNLOCK,
                                          PendingPhase::NONE, {}, now + 3, error));

    PaymasterQuoteRequest signed_request;
    signed_request.intent = draft;
    signed_request.intent.user_input_proofs = {
        {user_input, std::vector<unsigned char>(64, 1)}};
    CDataStream encoded_request{SER_NETWORK, ::PROTOCOL_VERSION};
    encoded_request << signed_request;
    const auto request_bytes_span = MakeUCharSpan(encoded_request);
    const std::vector<unsigned char> request_bytes{
        request_bytes_span.begin(), request_bytes_span.end()};
    BOOST_REQUIRE_MESSAGE(store.FinalizePaymentIntent(
                              request_id, attempt.attempt_id, request_bytes, now + 4, error),
                          error);
    BOOST_CHECK(store.FinalizePaymentIntent(
        request_id, attempt.attempt_id, request_bytes, now + 5, error));

    ProviderAttempt stored;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, stored));
    BOOST_CHECK(stored.unsigned_intent == attempt.unsigned_intent);
    BOOST_CHECK(stored.quote_request == request_bytes);
    BOOST_CHECK(stored.intent_hash == GetPaymentIntentHash(signed_request.intent));
    PaymentSession stored_session;
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, stored_session));
    BOOST_CHECK(stored_session.state == SessionState::AWAITING_WALLET_UNLOCK);
    BOOST_CHECK(stored_session.user_inputs == std::vector<COutPoint>{user_input});
}

BOOST_FIXTURE_TEST_CASE(ambiguous_authorization_is_protected_and_prunes_to_tombstone, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440003";
    const COutPoint input{uint256::ONE, 8};

    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                                            session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id, {{input, ReservationRole::USER_DD}},
                                      FeeMode::PAYMASTER, 101, error));
    BOOST_REQUIRE(store.TransitionSession(request_id, SessionState::AUTHORIZED, PendingPhase::NONE,
                                          {}, 102, error));
    auto& database = GetMockableDatabase(m_wallet);
    // Session, wallet flag, and reservation are the only durable writes. Keep
    // the next failure armed to prove RAM flag publication does not perform a
    // second database mutation after commit.
    database.FailWriteAt(3);
    BOOST_REQUIRE(store.TransitionSession(request_id, SessionState::PENDING_PROVIDER,
                                          PendingPhase::USER_SIGNATURE_SENT, {}, 103, error));

    BOOST_CHECK_EQUAL(database.m_write_count, 3U);
    database.ClearFailureInjection();
    BOOST_CHECK(m_wallet.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION));
    BOOST_CHECK(!store.PruneFinalSession(request_id, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_SESSION_NOT_FINAL");

    CMutableTransaction transaction;
    transaction.vin.emplace_back(input);
    transaction.vout.emplace_back(0, CScript{} << OP_TRUE);
    const uint256 txid{CTransaction{transaction}.GetHash()};
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    ProviderAttempt attempt;
    attempt.session_id = session.session_id;
    attempt.attempt_id = uint256S("0301");
    attempt.final_txid = txid;
    attempt.final_transaction = SerializePaymasterTestObject(transaction);
    session.attempt_ids = {attempt.attempt_id};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
    }
    SetFinalWalletObservation(m_wallet, transaction, DEFAULT_REORG_SAFETY_DEPTH);
    BOOST_REQUIRE(store.TransitionSession(request_id, SessionState::CONFIRMED,
                                          PendingPhase::NONE, txid, 104, error));
    CheckPaymasterWriteFailures(m_wallet, 1,
        [&](std::string& failure) { return store.PruneFinalSession(request_id, failure); },
        [&] {
            PaymentSession preserved;
            BOOST_REQUIRE(store.GetSessionByRequestId(request_id, preserved));
            BOOST_CHECK(preserved.state == SessionState::CONFIRMED);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
            LOCK(m_wallet.cs_wallet);
            BOOST_CHECK(m_wallet.IsLockedCoin(input));
        });
    BOOST_REQUIRE(store.PruneFinalSession(request_id, error));
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(!m_wallet.IsLockedCoin(input));
    }

    PaymentSession tombstoned;
    BOOST_CHECK(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER, 200,
                                          tombstoned, error) == CreatePaymasterSessionResult::FINAL_TOMBSTONE);
    BOOST_CHECK(tombstoned.state == SessionState::CONFIRMED);
    BOOST_CHECK_EQUAL(tombstoned.final_txid, txid);
    BOOST_CHECK(tombstoned.fee_mode_used == FeeMode::PAYMASTER);
    PaymentSession tombstoned_by_session_id;
    BOOST_CHECK(store.GetSessionBySessionId(session.session_id, tombstoned_by_session_id));
    BOOST_CHECK_EQUAL(tombstoned_by_session_id.request_id, request_id);
}

BOOST_FIXTURE_TEST_CASE(final_transaction_observations_handle_mempool_reorg_and_retention, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440039";
    const COutPoint input{uint256S("39"), 1};
    CMutableTransaction transaction;
    transaction.SetDigiDollarType(::DD_TX_TRANSFER);
    transaction.vin.emplace_back(input);
    transaction.vout.emplace_back(0, CScript{} << OP_TRUE);
    const uint256 txid{CTransaction{transaction}.GetHash()};

    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("39"),
                                            FeeMode::PAYMASTER, 100, session, error) ==
                  CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id, {{input, ReservationRole::USER_DD}},
                                      FeeMode::PAYMASTER, 101, error));
    BOOST_REQUIRE(store.TransitionSession(request_id, SessionState::AUTHORIZED,
                                          PendingPhase::NONE, {}, 102, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    ProviderAttempt attempt;
    attempt.session_id = session.session_id;
    attempt.attempt_id = uint256S("40");
    // Even an original final without replacements needs a history lookup key.
    attempt.commit_key = uint256S("41");
    attempt.state = AttemptState::FINAL_COMMITTED;
    attempt.final_txid = txid;
    CDataStream encoded{SER_NETWORK, ::PROTOCOL_VERSION};
    encoded << transaction;
    const auto encoded_span = MakeUCharSpan(encoded);
    attempt.final_transaction.assign(encoded_span.begin(), encoded_span.end());
    session.attempt_ids = {attempt.attempt_id};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
    }
    BOOST_REQUIRE(store.TransitionSession(request_id, SessionState::PENDING_PROVIDER,
                                          PendingPhase::PROVIDER_SIGNED_KNOWN,
                                          txid, 103, error));

    CMutableTransaction wrong_witness{transaction};
    wrong_witness.vin.front().scriptWitness.stack = {{0x01}};
    BOOST_REQUIRE_EQUAL(CTransaction{wrong_witness}.GetHash(), txid);
    BOOST_CHECK(!store.ReconcileFinalTransaction(
        CTransaction{wrong_witness}, 0, true, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH");
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::PENDING_PROVIDER);

    SetFinalWalletObservation(m_wallet, transaction, 0, true);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{transaction}, 0, true, 104, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::MEMPOOL);

    SetFinalWalletObservation(m_wallet, transaction, 1);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{transaction}, 1, false, 105, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::CONFIRMED);

    SetFinalWalletObservation(m_wallet, transaction, 0);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{transaction}, 0, false, 106, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(session.pending_phase == PendingPhase::PENDING_NETWORK);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));

    SetFinalWalletObservation(m_wallet, transaction, DEFAULT_REORG_SAFETY_DEPTH);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(
        CTransaction{transaction}, DEFAULT_REORG_SAFETY_DEPTH, false, 107, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::CONFIRMED);
    BOOST_CHECK_EQUAL(session.final_txid, txid);
    BOOST_CHECK(session.user_inputs.empty());
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));

    PaymentSession tombstone;
    BOOST_CHECK(store.CreateOrJoinSession(request_id, uint256S("39"),
                                          FeeMode::PAYMASTER, 108,
                                          tombstone, error) ==
                CreatePaymasterSessionResult::FINAL_TOMBSTONE);
    BOOST_CHECK(tombstone.state == SessionState::CONFIRMED);
    BOOST_CHECK_EQUAL(tombstone.final_txid, txid);
}

BOOST_FIXTURE_TEST_CASE(current_wallet_observation_vetoes_stale_payment_pruning, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    std::string error;
    PaymasterResult result{MakeClientViewResult(artifacts)};
    result.status = PaymasterResultStatus::FINAL_COMMITTED;
    result.txid = CTransaction{artifacts.final_transaction}.GetHash();
    result.raw_transaction_hash = CTransaction{artifacts.final_transaction}.GetWitnessHash();
    result.final_transaction = artifacts.final_transaction;
    result.updated_at = 103;
    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(GetPaymasterResultSignatureHash(result),
        result.identity_signature, nullptr, uint256{}));
    BOOST_REQUIRE_MESSAGE(store.StoreClientResult(result, artifacts.genesis_hash,
        artifacts.attempt.attempt_id, 103, error), error);
    ProviderAttempt accepted;
    CMutableTransaction validated;
    BOOST_REQUIRE(store.GetAttempt(artifacts.attempt.attempt_id, accepted));
    BOOST_REQUIRE_MESSAGE(ValidateClientFinalForExecution(accepted,
        CTransaction{artifacts.final_transaction}.GetWitnessHash(), validated, error), error);

    // Isolate pool observation from admission: these exact signed bytes have
    // already passed the client firewall. Populate the test pool explicitly
    // to exercise a stem entry before wallet mempool callbacks have run.
    SetFinalWalletObservation(m_wallet, validated, 0);
    TestMemPoolEntryHelper entry;
    const auto exact_final = MakeTransactionRef(validated);
    {
        LOCK(m_node.stempool->cs);
        m_node.stempool->addUnchecked(entry.FromTx(exact_final));
    }
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(*exact_final, 0, false, 104, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::MEMPOOL);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    CMutableTransaction altered_witness{validated};
    altered_witness.vin.front().scriptWitness.stack.front().back() ^= 1;
    {
        LOCK(m_node.stempool->cs);
        m_node.stempool->removeRecursive(*exact_final, MemPoolRemovalReason::EXPIRY);
    }
    // Removal notifications update the wallet's accepted-pool cache. Finish
    // that real callback before inserting a different witness for the txid.
    SyncWithValidationInterfaceQueue();
    {
        LOCK(m_node.stempool->cs);
        m_node.stempool->addUnchecked(entry.FromTx(MakeTransactionRef(altered_witness)));
    }
    // As above, the explicit insertion stands for pool admission. A pooled
    // witness variant of the same template is the same accepted payment, not a
    // conflict, while the exact signed bytes remain the local authority.
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(*exact_final, 0, false, 104, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::MEMPOOL);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    // The caller-supplied variant matches the pooled copy; another witness
    // that no pool or block holds is never accepted as an observation.
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{altered_witness}, 0, false, 104, error), error);
    CMutableTransaction unpooled_witness{validated};
    unpooled_witness.vin.front().scriptWitness.stack.front().front() ^= 1;
    const auto before_witness_conflict = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!store.ReconcileFinalTransaction(CTransaction{unpooled_witness}, 0, false, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_OBSERVED_FINAL_WITNESS_MISMATCH");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before_witness_conflict);
    {
        LOCK(m_node.stempool->cs);
        m_node.stempool->removeRecursive(*exact_final, MemPoolRemovalReason::EXPIRY);
    }
    SyncWithValidationInterfaceQueue();
    BOOST_CHECK(!WITH_LOCK(m_wallet.cs_wallet, return m_wallet.GetWalletTx(exact_final->GetHash())->InMempool()));
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(*exact_final, 0, true, 104, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::PENDING_PROVIDER);

    SetFinalWalletObservation(m_wallet, validated, DEFAULT_REORG_SAFETY_DEPTH);
    const int captured_depth = WITH_LOCK(m_wallet.cs_wallet,
        return m_wallet.GetTxDepthInMainChain(*m_wallet.GetWalletTx(*result.txid)));
    BOOST_REQUIRE_EQUAL(captured_depth, DEFAULT_REORG_SAFETY_DEPTH);
    // Even a mature conflict locator cannot free a signed input. The
    // indicated active block contains no transaction spending this prevout.
    for (const int current_depth : {DEFAULT_REORG_SAFETY_DEPTH - 1, 0, -1, -DEFAULT_REORG_SAFETY_DEPTH}) {
        BOOST_TEST_CONTEXT("current depth " << current_depth << ", stale depth " << captured_depth) {
            SetFinalWalletObservation(m_wallet, validated, current_depth);
            BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{validated}, captured_depth,
                false, 104, error), error);
            BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
            const auto expected = current_depth > 0 ? SessionState::CONFIRMED :
                current_depth < 0 ? SessionState::CONFLICTED : SessionState::PENDING_PROVIDER;
            BOOST_CHECK(session.state == expected);
            BOOST_CHECK(!session.user_inputs.empty());
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
            BOOST_CHECK(store.GetAttempt(artifacts.attempt.attempt_id, accepted));
        }
    }
    // Direct durable replay deliberately supplies depth one even when the
    // wallet has reached the threshold; it must not erase authority.
    SetFinalWalletObservation(m_wallet, validated, DEFAULT_REORG_SAFETY_DEPTH);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{validated}, 1, false, 105, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(!session.user_inputs.empty());
    // Simulate a disconnect between the state mutation and the later prune.
    SetFinalWalletObservation(m_wallet, validated, DEFAULT_REORG_SAFETY_DEPTH - 1);
    const auto before = GetMockableDatabase(m_wallet).m_records;
    BOOST_REQUIRE_MESSAGE(store.PruneFinalSession(session.request_id, error), error);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    CheckLaggingPruneObservation(*this, store, session.request_id, validated, [&] {
        BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
        BOOST_CHECK(store.GetAttempt(artifacts.attempt.attempt_id, accepted));
    });
    SetFinalWalletObservation(m_wallet, validated, DEFAULT_REORG_SAFETY_DEPTH);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalSessionsAtTip(106, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.user_inputs.empty());
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    BOOST_CHECK(!store.GetAttempt(artifacts.attempt.attempt_id, accepted));
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalSessionsAtTip(107, error), error);
}

BOOST_FIXTURE_TEST_CASE(recovery_receipt_survives_conflicted_original, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    const auto recovery = SeedLegacyClientRecovery(m_wallet, session, artifacts);
    auto& attempt = artifacts.attempt;
    attempt.state = AttemptState::BROADCAST;
    attempt.final_transaction = SerializePaymasterTestObject(artifacts.final_transaction);
    attempt.final_txid = CTransaction{artifacts.final_transaction}.GetHash();
    session.final_txid = attempt.final_txid;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
    }
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, -1);
    SetFinalWalletObservation(m_wallet, recovery, 1);
    std::string error;
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{recovery}, 1, false, 105, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_REQUIRE(session.state == SessionState::CANCELED_SAFE);
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, attempt));
    BOOST_REQUIRE(attempt.state == AttemptState::CONFLICTED);

    const auto receipt = wallet::paymaster_rpc::internal::SessionToJSON(session, &store);
    BOOST_CHECK_EQUAL(receipt.find_value("confirmation_state").get_str(), "recovery_confirmed");
    BOOST_CHECK(!receipt.find_value("payment_confirmed").get_bool());
    BOOST_CHECK(receipt.find_value("observation_available").get_bool());
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    CMutableTransaction decoded;
    const auto witness = CTransaction{artifacts.final_transaction}.GetWitnessHash();
    BOOST_CHECK(!ValidateClientFinalForExecution(attempt, witness, decoded, error));
    BOOST_CHECK(decoded.vin.empty());
    BOOST_CHECK(!ValidateClientFinalForObservation(attempt, uint256::ONE, decoded, error));
    BOOST_REQUIRE_MESSAGE(ValidateClientFinalForObservation(attempt, witness, decoded, error), error);
}

BOOST_FIXTURE_TEST_CASE(current_recovery_observation_keeps_fee_and_authority_atomic, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    const CMutableTransaction recovery_tx{SeedLegacyClientRecovery(m_wallet, session, artifacts)};
    std::string error;
    const auto check_retained = [&] {
        BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
        BOOST_CHECK(!session.user_inputs.empty());
        BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
        ProviderAttempt attempt;
        SelfRecoveryRecord recovery;
        BOOST_CHECK(store.GetAttempt(artifacts.attempt.attempt_id, attempt));
        BOOST_CHECK(store.GetSelfRecovery(session.request_id, recovery));
        ClientFeeLedger ledger;
        BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, ledger));
        BOOST_REQUIRE_EQUAL(ledger.reservations.size(), 1U);
        BOOST_CHECK(ledger.reservations.front().state == BudgetReservationState::RESERVED);
    };
    for (const int current_depth : {DEFAULT_REORG_SAFETY_DEPTH - 1, 0, -1}) {
        SetFinalWalletObservation(m_wallet, recovery_tx, current_depth);
        BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{recovery_tx},
            DEFAULT_REORG_SAFETY_DEPTH, false, 105, error), error);
        check_retained();
    }
    SetFinalWalletObservation(m_wallet, recovery_tx, DEFAULT_REORG_SAFETY_DEPTH);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{recovery_tx}, 1, false, 106, error), error);
    check_retained();
    SetFinalWalletObservation(m_wallet, recovery_tx, DEFAULT_REORG_SAFETY_DEPTH - 1);
    const auto before = GetMockableDatabase(m_wallet).m_records;
    BOOST_REQUIRE_MESSAGE(store.PruneFinalSession(session.request_id, error), error);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    check_retained();
    CheckLaggingPruneObservation(*this, store, session.request_id, recovery_tx, check_retained);
    SetFinalWalletObservation(m_wallet, recovery_tx, DEFAULT_REORG_SAFETY_DEPTH);
    CheckPaymasterWriteFailures(m_wallet, 2,
        [&](std::string& failure) { return store.PruneFinalSession(session.request_id, failure); }, check_retained);
    auto& database = GetMockableDatabase(m_wallet);
    size_t chain_locked_writes{0};
    const auto previous_write_hook = std::move(database.m_on_write);
    database.m_on_write = [&](Span<const std::byte> key) {
        bool acquired{true};
        std::thread observer{[&] { TRY_LOCK(cs_main, chain_lock); acquired = bool(chain_lock); }};
        observer.join();
        BOOST_CHECK(!acquired);
        ++chain_locked_writes;
        if (previous_write_hook) previous_write_hook(key);
    };
    const bool pruned = store.PruneFinalSession(session.request_id, error);
    database.m_on_write = previous_write_hook;
    BOOST_REQUIRE_MESSAGE(pruned, error);
    BOOST_CHECK_EQUAL(chain_locked_writes, 2U);
    ClientFeeLedger ledger;
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, ledger));
    BOOST_CHECK(ledger.reservations.front().state == BudgetReservationState::RELEASED);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::CANCELED_SAFE);
    BOOST_CHECK(session.user_inputs.empty());
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, artifacts.user_input));
}

BOOST_FIXTURE_TEST_CASE(historical_self_recovery_reconciliation_is_idempotent_and_reorg_safe, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime mock_time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440040";
    const COutPoint input{uint256S("41"), 2};

    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("42"),
                                            FeeMode::PAYMASTER, 100, session, error) ==
                  CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id, {{input, ReservationRole::USER_DD}},
                                      FeeMode::PAYMASTER, 101, error));
    BOOST_REQUIRE(store.TransitionSession(request_id, SessionState::AUTHORIZED,
                                          PendingPhase::NONE, {}, 102, error));
    BOOST_REQUIRE(store.TransitionSession(request_id, SessionState::PENDING_PROVIDER,
                                          PendingPhase::USER_SIGNATURE_SENT, {}, 103, error));

    ClientSafetyPolicy client_policy;
    client_policy.maximum_service_fee_per_transaction = DDCents{10};
    client_policy.maximum_service_fee_per_day = DDCents{20};
    client_policy.updated_at = 100;
    ClientFeeLedger client_ledger;
    client_ledger.accounting_time_high_water = 100;
    const uint256 reserved_commit_key{uint256S("43")};
    const uint256 spent_commit_key{uint256S("44")};
    BOOST_REQUIRE(ReserveClientFee(client_ledger, client_policy,
                                   reserved_commit_key, DDCents{3}, 103,
                                   error));
    BOOST_REQUIRE(ReserveClientFee(client_ledger, client_policy,
                                   spent_commit_key, DDCents{4}, 103,
                                   error));
    BOOST_REQUIRE(SpendClientFee(client_ledger, spent_commit_key, 103, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    ProviderAttempt reserved_attempt;
    reserved_attempt.session_id = session.session_id;
    reserved_attempt.attempt_id = uint256S("45");
    reserved_attempt.commit_key = reserved_commit_key;
    ProviderAttempt spent_attempt;
    spent_attempt.session_id = session.session_id;
    spent_attempt.attempt_id = uint256S("46");
    spent_attempt.commit_key = spent_commit_key;
    session.attempt_ids = {reserved_attempt.attempt_id, spent_attempt.attempt_id};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(reserved_attempt));
        BOOST_REQUIRE(batch.WritePaymasterAttempt(spent_attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        BOOST_REQUIRE(batch.WritePaymasterClientSafetyPolicy(client_policy));
        BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(client_ledger));
    }

    CKey recovery_key;
    recovery_key.MakeNewKey(true);
    {
        LegacyScriptPubKeyMan* spk_man = m_wallet.GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(m_wallet.cs_wallet, spk_man->cs_KeyStore);
        BOOST_REQUIRE(spk_man->AddKeyPubKey(recovery_key, recovery_key.GetPubKey()));
    }
    const CScript recovery_script = GetScriptForDestination(
        WitnessV0KeyHash{recovery_key.GetPubKey().GetID()});
    CMutableTransaction transaction;
    transaction.SetDigiDollarType(::DD_TX_TRANSFER);
    transaction.vin.emplace_back(input);
    transaction.vout.emplace_back(0, recovery_script);
    CDataStream encoded{SER_NETWORK, ::PROTOCOL_VERSION};
    encoded << transaction;
    const auto encoded_span = MakeUCharSpan(encoded);

    SelfRecoveryRecord recovery;
    recovery.request_id = request_id;
    recovery.session_id = session.session_id;
    recovery.user_inputs = {input};
    recovery.recovery_txid = CTransaction{transaction}.GetHash();
    recovery.final_transaction.assign(encoded_span.begin(), encoded_span.end());
    recovery.raw_transaction_hash = Hash(recovery.final_transaction);
    recovery.created_at = 104;
    // Seed historical bytes; reconciliation below still exercises the live
    // atomic release, confirmation, replay and reorg contract.
    SeedHistoricalSelfRecovery(m_wallet, recovery);

    SelfRecoveryRecord persisted;
    BOOST_REQUIRE(store.GetSelfRecovery(request_id, persisted));
    BOOST_CHECK_EQUAL(persisted.recovery_txid, recovery.recovery_txid);
    BOOST_CHECK(persisted.final_transaction == recovery.final_transaction);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK_EQUAL(session.recovery_txid, recovery.recovery_txid);
    BOOST_CHECK(session.pending_phase == PendingPhase::PENDING_NETWORK);

    SetFinalWalletObservation(m_wallet, transaction, 0, true);
    BOOST_REQUIRE(store.ReconcileFinalTransaction(CTransaction{transaction}, 0, true,
                                                  106, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(session.pending_phase == PendingPhase::CANCEL_MEMPOOL);

    auto& database = GetMockableDatabase(m_wallet);
    SetFinalWalletObservation(m_wallet, transaction, 1);
    const MockableData before_confirmed_recovery = database.m_records;
    for (size_t failing_write = 0; failing_write < 1; ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!store.ReconcileFinalTransaction(
            CTransaction{transaction}, 1, false, 107, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before_confirmed_recovery);
    }
    database.FailCommit();
    BOOST_CHECK(!store.ReconcileFinalTransaction(
        CTransaction{transaction}, 1, false, 107, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_confirmed_recovery);

    BOOST_REQUIRE(store.ReconcileFinalTransaction(CTransaction{transaction}, 1,
                                                  false, 107, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::CANCELED_SAFE);
    {
        LOCK(m_wallet.cs_wallet);
        ClientFeeLedger persisted_ledger;
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .ReadPaymasterClientFeeLedger(persisted_ledger));
        const auto reserved_entry = std::find_if(
            persisted_ledger.reservations.begin(),
            persisted_ledger.reservations.end(),
            [&](const ClientFeeReservation& reservation) {
                return reservation.commit_key == reserved_commit_key;
            });
        const auto spent_entry = std::find_if(
            persisted_ledger.reservations.begin(),
            persisted_ledger.reservations.end(),
            [&](const ClientFeeReservation& reservation) {
                return reservation.commit_key == spent_commit_key;
            });
        BOOST_REQUIRE(reserved_entry != persisted_ledger.reservations.end());
        BOOST_REQUIRE(spent_entry != persisted_ledger.reservations.end());
        BOOST_CHECK(reserved_entry->state == BudgetReservationState::RESERVED);
        BOOST_CHECK(spent_entry->state == BudgetReservationState::SPENT);
    }
    const MockableData after_confirmed_recovery = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(store.ReconcileFinalTransaction(
        CTransaction{transaction}, 1, false, 108, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == after_confirmed_recovery);

    // Losing a confirmation must not leave a partially updated session when
    // persistence fails. The existing signed-input reservation still protects
    // the wallet while the observation is retried.
    SetFinalWalletObservation(m_wallet, transaction, 0);
    CheckPaymasterWriteFailures(m_wallet, 1,
        [&](std::string& failure) {
            return store.ReconcileFinalTransaction(CTransaction{transaction}, 0, false, 109, failure);
        },
        [&] {
            PaymentSession persisted_session;
            BOOST_REQUIRE(store.GetSessionByRequestId(request_id, persisted_session));
            BOOST_CHECK(persisted_session.state == SessionState::CANCELED_SAFE);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
            BOOST_CHECK(store.GetSelfRecovery(request_id, persisted));
        });
    BOOST_REQUIRE(store.ReconcileFinalTransaction(CTransaction{transaction}, 0, false,
                                                  109, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(session.pending_phase == PendingPhase::PENDING_NETWORK);
    BOOST_CHECK(store.GetSelfRecovery(request_id, persisted));
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));

    {
        LOCK(m_wallet.cs_wallet);
        ClientFeeLedger after_reorg;
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterClientFeeLedger(after_reorg));
        // 4 spent + 3 still authorized + 10 + 6 must not pass a 20-cent cap.
        BOOST_REQUIRE(ReserveClientFee(after_reorg, client_policy, uint256S("47"), DDCents{10}, 109, error));
        BOOST_CHECK(!ReserveClientFee(after_reorg, client_policy, uint256S("48"), DDCents{6}, 109, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_DAILY_FEE_LIMIT_EXCEEDED");
    }
    SetFinalWalletObservation(m_wallet, transaction, DEFAULT_REORG_SAFETY_DEPTH - 1);
    BOOST_REQUIRE(store.ReconcileFinalTransaction(
        CTransaction{transaction}, DEFAULT_REORG_SAFETY_DEPTH - 1, false, 109, error));
    {
        LOCK(m_wallet.cs_wallet);
        ClientFeeLedger before_depth;
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterClientFeeLedger(before_depth));
        BOOST_CHECK(before_depth.reservations.front().state == BudgetReservationState::RESERVED);
    }
    // Failure to persist the release at the safety depth keeps the old liability.
    SetFinalWalletObservation(m_wallet, transaction, DEFAULT_REORG_SAFETY_DEPTH);
    CheckPaymasterWriteFailures(m_wallet, 2,
        [&](std::string& failure) {
            return store.ReconcileFinalTransaction(CTransaction{transaction}, DEFAULT_REORG_SAFETY_DEPTH,
                                                   false, 110, failure);
        }, [&] { BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input)); });
    BOOST_REQUIRE(store.ReconcileFinalTransaction(
        CTransaction{transaction}, DEFAULT_REORG_SAFETY_DEPTH, false, 110, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::CANCELED_SAFE);
    BOOST_CHECK_EQUAL(session.recovery_txid, recovery.recovery_txid);
    BOOST_CHECK(session.user_inputs.empty());
    BOOST_CHECK(!store.GetSelfRecovery(request_id, persisted));
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));
    {
        LOCK(m_wallet.cs_wallet);
        ClientFeeLedger final_ledger;
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterClientFeeLedger(final_ledger));
        BOOST_CHECK(final_ledger.reservations.front().state == BudgetReservationState::RELEASED);
        BOOST_CHECK(final_ledger.reservations.back().state == BudgetReservationState::SPENT);
    }

    PaymentSession tombstone;
    BOOST_CHECK(store.CreateOrJoinSession(request_id, uint256S("42"),
                                          FeeMode::PAYMASTER, 111,
                                          tombstone, error) ==
                CreatePaymasterSessionResult::FINAL_TOMBSTONE);
    BOOST_CHECK(tombstone.state == SessionState::CANCELED_SAFE);
    BOOST_CHECK_EQUAL(tombstone.recovery_txid, recovery.recovery_txid);
}

BOOST_AUTO_TEST_CASE(client_attempt_artifacts_and_authorization_are_append_only_and_atomic)
{
    // Drain pending genesis/tip callbacks and keep their expiry clock in the
    // same synthetic time domain as this test's records. Otherwise tip
    // reconciliation can compact the snapshot before the cloned DB is tested.
    ScopedRecoveryMockTime mock_time{100};
    const auto* observation_tip = WITH_LOCK(::cs_main, return m_node.chainman->ActiveChain().Tip());
    BOOST_REQUIRE(observation_tip);
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.SetLastBlockProcessed(observation_tip->nHeight, observation_tip->GetBlockHash()));
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440004";
    CMutableTransaction user_prev;
    user_prev.vin.emplace_back(COutPoint{uint256::ONE, 0});
    user_prev.vout.emplace_back(10, CScript{} << OP_TRUE);
    const COutPoint user_input{CTransaction{user_prev}.GetHash(), 0};

    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                                            session, error) == CreatePaymasterSessionResult::CREATED);

    ProviderAttempt candidate;
    candidate.attempt_id = uint256S("10");
    CKey provider_identity_key;
    provider_identity_key.MakeNewKey(true);
    ProviderIdentityRecord provider_identity;
    provider_identity.identity_key = XOnlyPubKey{provider_identity_key.GetPubKey()};
    provider_identity.provider_id = GetPaymasterId(provider_identity.identity_key);
    TaprootBuilder identity_builder;
    identity_builder.Finalize(provider_identity.identity_key);
    provider_identity.identity_script = GetScriptForDestination(identity_builder.GetOutput());
    provider_identity.display_name = "Provider";
    provider_identity.created_at = 100;
    // This key belongs to the remote provider. A client wallet must not enroll
    // that identity as its own provider or share its rollback checkpoint.
    candidate.provider_id = provider_identity.provider_id;
    candidate.provider_identity_key = provider_identity.identity_key;
    candidate.client_nonce = uint256S("13");
    candidate.privacy_profile = PrivacyProfile::HIGH;
    candidate.created_at = candidate.updated_at = 103;

    CMutableTransaction provider_prev;
    provider_prev.vin.emplace_back(COutPoint{uint256S("02"), 0});
    CKey provider_pool_key;
    provider_pool_key.MakeNewKey(true);
    TaprootBuilder provider_pool_builder;
    provider_pool_builder.Finalize(XOnlyPubKey{provider_pool_key.GetPubKey()});
    provider_prev.vout.emplace_back(
        20, GetScriptForDestination(provider_pool_builder.GetOutput()));
    const VerifiedDGBInput provider_capacity_input{
        COutPoint{CTransaction{provider_prev}.GetHash(), 0}, provider_prev,
        DGBSatoshis{20}};

    CKey recipient_key;
    recipient_key.MakeNewKey(true);
    TaprootBuilder recipient_builder;
    recipient_builder.Finalize(XOnlyPubKey{recipient_key.GetPubKey()});
    PaymentIntent draft;
    draft.genesis_hash = Params().GenesisBlock().GetHash();
    draft.provider_id = provider_identity.provider_id;
    draft.request_id = request_id;
    draft.session_id = session.session_id;
    draft.client_nonce = candidate.client_nonce;
    draft.canonical_request_hash = session.canonical_request_hash;
    draft.requested_fee_mode = session.fee_mode_requested;
    draft.privacy_profile = candidate.privacy_profile;
    draft.user_dd_inputs = {user_input};
    draft.recipient_script = GetScriptForDestination(recipient_builder.GetOutput());
    draft.recipient_amount = DDCents{100};
    draft.offer_id = uint256S("12");
    draft.funding_model = FundingModel::SPONSORED;
    draft.sponsorship_scope = SponsorshipScope::PUBLIC;
    draft.policy_hash = uint256S("14");
    draft.expires_at = 150;
    candidate.unsigned_intent = SerializePaymasterTestObject(draft);
    BOOST_REQUIRE_MESSAGE(store.PreparePaymentIntent(
                              request_id, candidate, 103, error),
                          error);
    BOOST_REQUIRE_MESSAGE(CommitTestCapacitySnapshot(
                              store, request_id, candidate.attempt_id, draft,
                              provider_identity_key, 104, error, &provider_capacity_input),
                          error);

    PaymasterQuoteRequest signed_request;
    signed_request.intent = draft;
    signed_request.intent.user_input_proofs = {
        {user_input, std::vector<unsigned char>(64, 1)}};
    const auto signed_request_bytes = SerializePaymasterTestObject(signed_request);
    BOOST_REQUIRE_MESSAGE(store.FinalizePaymentIntent(
                              request_id, candidate.attempt_id, signed_request_bytes, 106, error),
                          error);

    ProviderAttempt quoted;
    BOOST_REQUIRE(store.GetAttempt(candidate.attempt_id, quoted));
    BOOST_CHECK(quoted.privacy_profile == PrivacyProfile::HIGH);

    CMutableTransaction transaction;
    transaction.vin.emplace_back(COutPoint{CTransaction{user_prev}.GetHash(), 0});
    transaction.vin.emplace_back(COutPoint{CTransaction{provider_prev}.GetHash(), 0});
    transaction.vout.emplace_back(29, CScript{} << OP_TRUE);
    const std::vector<CollaborativeInput> inputs{
        {transaction.vin[0].prevout, MakeTransactionRef(user_prev), InputRole::USER_DD},
        {transaction.vin[1].prevout, MakeTransactionRef(provider_prev), InputRole::PROVIDER_DGB},
    };
    CollaborativePSBTTemplate trusted_template;
    BOOST_REQUIRE(CreateCollaborativePSBTTemplate(transaction, inputs, trusted_template, error));
    CDataStream serialized_transaction{SER_NETWORK, ::PROTOCOL_VERSION};
    serialized_transaction << transaction;
    const auto transaction_bytes = MakeUCharSpan(serialized_transaction);
    CDataStream serialized_psbt{SER_NETWORK, ::PROTOCOL_VERSION};
    serialized_psbt << trusted_template.psbt;
    const auto psbt_bytes = MakeUCharSpan(serialized_psbt);

    quoted.state = AttemptState::QUOTED;
    quoted.quote_id = uint256S("15");
    quoted.unsigned_txid = CTransaction{transaction}.GetHash();
    PaymasterQuoteResponse fee_quote;
    fee_quote.version = DigiDollar::Paymaster::PROTOCOL_VERSION;
    fee_quote.request_id = request_id;
    fee_quote.session_id = session.session_id;
    fee_quote.quote.genesis_hash = signed_request.intent.genesis_hash;
    fee_quote.quote.provider_id = quoted.provider_id;
    fee_quote.quote.quote_id = quoted.quote_id;
    fee_quote.quote.intent_hash = GetPaymentIntentHash(signed_request.intent);
    fee_quote.quote.offer_id = signed_request.intent.offer_id;
    fee_quote.quote.policy_hash = signed_request.intent.policy_hash;
    fee_quote.quote.funding_model = signed_request.intent.funding_model;
    fee_quote.quote.sponsorship_scope = signed_request.intent.sponsorship_scope;
    fee_quote.quote.service_fee = DDCents{0};
    fee_quote.quote.reserved_dgb_inputs = {provider_capacity_input};
    fee_quote.quote.network_fee = DGBSatoshis{1};
    fee_quote.quote.created_at = 106;
    fee_quote.quote.expires_at = 120;
    fee_quote.quote.retry_until = 86460;
    fee_quote.quote.unsigned_transaction = transaction;
    fee_quote.quote.unsigned_txid = quoted.unsigned_txid;
    fee_quote.quote.template_commitment = GetCollaborativeTemplateCommitment(
        signed_request.intent, fee_quote.quote, trusted_template);
    fee_quote.quote.identity_signature.resize(64);
    BOOST_REQUIRE(provider_identity_key.SignSchnorr(
        GetPaymasterQuoteSignatureHash(fee_quote.quote),
        fee_quote.quote.identity_signature, nullptr, uint256{}));
    quoted.intent_hash = fee_quote.quote.intent_hash;
    quoted.template_commitment = fee_quote.quote.template_commitment;
    quoted.commit_key = GetPaymasterCommitKey(quoted.provider_id, quoted.client_nonce,
                                              quoted.intent_hash, quoted.quote_id,
                                              quoted.template_commitment);
    quoted.signed_quote = SerializePaymasterTestObject(fee_quote);
    quoted.unsigned_transaction.assign(transaction_bytes.begin(), transaction_bytes.end());
    quoted.unsigned_psbt.assign(psbt_bytes.begin(), psbt_bytes.end());
    quoted.input_roles = {ReservationRole::USER_DD, ReservationRole::PROVIDER_DGB};
    quoted.quote_expires_at = fee_quote.quote.expires_at;
    quoted.retry_until = fee_quote.quote.retry_until;
    quoted.updated_at = 106;
    BOOST_REQUIRE_MESSAGE(BuildClientAuthorizationManifest(
                              signed_request.intent, fee_quote.quote, quoted.capacity_snapshot,
                              trusted_template, DDCents{0}, quoted.client_manifest, error),
                          error);
    bool quote_equivocation{false};
    BOOST_REQUIRE_MESSAGE(store.StageQuoteResponseClaimCandidate(
                              quoted.attempt_id, quoted.signed_quote, 106,
                              quote_equivocation, error),
                          error);
    BOOST_CHECK(!quote_equivocation);
    quoted.quote_response_claim_candidate = quoted.signed_quote;
    ProviderAttempt invalid_roles = quoted;
    invalid_roles.input_roles = {ReservationRole::USER_DD, ReservationRole::USER_DGB};
    BOOST_CHECK(!store.UpdateAttempt(request_id, invalid_roles, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_TEMPLATE_INPUT_ROLE");
    ProviderAttempt invalid_commit_key = quoted;
    invalid_commit_key.commit_key = uint256S("12");
    BOOST_CHECK(!store.UpdateAttempt(request_id, invalid_commit_key, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_COMMIT_KEY");
    ProviderAttempt invalid_privacy = quoted;
    invalid_privacy.privacy_profile = PrivacyProfile::STANDARD;
    BOOST_CHECK(!store.UpdateAttempt(request_id, invalid_privacy, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_ATTEMPT_TRANSITION");
    BOOST_REQUIRE(store.UpdateAttempt(request_id, quoted, error));
    BOOST_REQUIRE(store.TransitionSession(
        request_id, SessionState::AUTHORIZED, PendingPhase::NONE, {}, 106,
        error));

    const auto quote_snapshot = paymaster_app::CaptureClientPaymentOutcome(m_wallet, request_id);
    BOOST_REQUIRE(quote_snapshot.authorization_required.value_or(false));
    BOOST_REQUIRE(quote_snapshot.service_fee_cents);
    BOOST_CHECK_EQUAL(quote_snapshot.service_fee_cents->value, 0);
    BOOST_REQUIRE(quote_snapshot.psbt);
    BOOST_CHECK(*quote_snapshot.psbt == quoted.unsigned_psbt);
    {
        ScopedRecoveryMockTime expired_time{quoted.quote_expires_at};
        const auto expired = paymaster_app::CaptureClientPaymentOutcome(m_wallet, request_id, quote_snapshot);
        BOOST_CHECK(!expired.authorization_required.value_or(true));
        BOOST_CHECK(!expired.psbt);
        BOOST_CHECK(!expired.authorization_commitment);
    }

    // Explicit client approval and the corresponding fee budget must be one
    // durable pre-signature operation. A zero-fee quote is still recorded so
    // retries, expiry, and fallback exercise the same accounting path as a
    // non-zero service fee without weakening this transaction fixture.
    ClientSafetyPolicy quote_client_policy;
    quote_client_policy.maximum_service_fee_per_transaction = DDCents{0};
    quote_client_policy.maximum_service_fee_per_day = DDCents{0};
    quote_client_policy.updated_at = 106;
    ClientFeeLedger quote_client_ledger;
    quote_client_ledger.accounting_time_high_water = 106;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterClientSafetyPolicy(
            quote_client_policy));
        BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(
            quote_client_ledger));
    }

    ProviderAttempt unapproved_signature = quoted;
    unapproved_signature.state = AttemptState::USER_SIGNED;
    unapproved_signature.user_signed_psbt = {7, 8};
    unapproved_signature.updated_at = 107;
    BOOST_CHECK(!store.UpdateAttempt(
        request_id, unapproved_signature, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED");

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_client_acceptance = database.m_records;
    BOOST_CHECK(!store.AcceptClientAuthorization(
        request_id, quoted.attempt_id, uint256S("16"), 106, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_AUTHORIZATION_COMMITMENT_MISMATCH");
    BOOST_CHECK(database.m_records == before_client_acceptance);
    for (const int64_t expired_at : {int64_t{120}, int64_t{121}}) {
        BOOST_CHECK(!store.AcceptClientAuthorization(
            request_id, quoted.attempt_id, quoted.client_manifest.manifest_id,
            expired_at, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_AUTHORIZATION_EXPIRED");
        BOOST_CHECK(database.m_records == before_client_acceptance);
    }

    ClientFeeLedger orphan_fee_ledger{quote_client_ledger};
    orphan_fee_ledger.reservations.push_back(
        {ClientFeeReservation::CURRENT_VERSION, quoted.commit_key,
         fee_quote.quote.service_fee, BudgetReservationState::RESERVED,
         106, 106});
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterClientFeeLedger(
                              orphan_fee_ledger));
    }
    const MockableData with_orphan_fee = database.m_records;
    BOOST_CHECK(!store.AcceptClientAuthorization(
        request_id, quoted.attempt_id,
        quoted.client_manifest.manifest_id, 106, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_CLIENT_FEE_PREAUTHORIZATION_ORPHAN");
    BOOST_CHECK(database.m_records == with_orphan_fee);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterClientFeeLedger(
                              quote_client_ledger));
    }
    BOOST_CHECK(database.m_records == before_client_acceptance);

    for (size_t failing_write = 0; failing_write < 3; ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!store.AcceptClientAuthorization(
            request_id, quoted.attempt_id,
            quoted.client_manifest.manifest_id, 106, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before_client_acceptance);
    }
    database.FailCommit();
    BOOST_CHECK(!store.AcceptClientAuthorization(
        request_id, quoted.attempt_id,
        quoted.client_manifest.manifest_id, 106, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_client_acceptance);

    BOOST_REQUIRE_MESSAGE(store.AcceptClientAuthorization(
                              request_id, quoted.attempt_id,
                              quoted.client_manifest.manifest_id, 106, error),
                          error);
    const MockableData after_client_acceptance = database.m_records;
    BOOST_CHECK(store.AcceptClientAuthorization(
        request_id, quoted.attempt_id, quoted.client_manifest.manifest_id,
        105, error));
    BOOST_CHECK(database.m_records == after_client_acceptance);

    ProviderAttempt accepted_quote;
    BOOST_REQUIRE(store.GetAttempt(quoted.attempt_id, accepted_quote));
    BOOST_CHECK_EQUAL(accepted_quote.accepted_client_manifest_id,
                      quoted.client_manifest.manifest_id);
    BOOST_CHECK_EQUAL(accepted_quote.client_manifest_accepted_at, 106);

    ClientFeeLedger accepted_fee_ledger;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .ReadPaymasterClientFeeLedger(
                              accepted_fee_ledger));
    }
    const auto accepted_fee = std::find_if(
        accepted_fee_ledger.reservations.begin(),
        accepted_fee_ledger.reservations.end(),
        [&](const ClientFeeReservation& reservation) {
            return reservation.commit_key == quoted.commit_key;
        });
    BOOST_REQUIRE(accepted_fee != accepted_fee_ledger.reservations.end());
    BOOST_CHECK(accepted_fee->state == BudgetReservationState::RESERVED);

    // Independent records outrank unsigned labels, including unsupported and
    // malformed values. Every denied release must preserve all wallet bytes.
    for (int evidence = 0; evidence < 12; ++evidence) {
        wallet::CWallet guarded{m_node.chain.get(), "unsigned-independent-authority",
                        DuplicateMockDatabase(m_wallet.GetDatabase())};
        PaymasterStore guarded_store{guarded};
        {
            LOCK(guarded.cs_wallet);
            guarded.LockPaymasterCoin(user_input);
            auto raw = guarded.GetDatabase().MakeBatch();
            if (evidence < 3) {
                UserAuthorizationRecord record{UserAuthorizationRecord::CURRENT_VERSION,
                    quoted.commit_key, quoted.attempt_id, uint256::ONE, 107, quoted.retry_until};
                if (evidence == 1) ++record.version;
                if (evidence == 2) record.canonical_psbt_hash.SetNull();
                BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_USER_AUTH, quoted.commit_key), record));
            } else if (evidence < 6) {
                ProviderCommitRecord record;
                record.commit_key = quoted.commit_key;
                record.provider_id = quoted.provider_id;
                record.quote_id = quoted.quote_id;
                record.template_commitment = quoted.template_commitment;
                record.final_txid = quoted.unsigned_txid;
                record.final_transaction = quoted.unsigned_transaction;
                record.raw_transaction_hash = Hash(record.final_transaction);
                record.provider_inputs = {transaction.vin[1].prevout};
                record.committed_at = 107;
                record.retry_until = quoted.retry_until;
                if (evidence == 4) ++record.version;
                if (evidence == 5) {
                    BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_PROVIDER_COMMIT, quoted.commit_key), std::vector<unsigned char>{0xff}));
                } else {
                    BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_PROVIDER_COMMIT, quoted.commit_key), record));
                }
            } else if (evidence < 9) {
                PaymasterResult record;
                record.genesis_hash = Params().GenesisBlock().GetHash();
                record.provider_id = quoted.provider_id;
                record.commit_key = quoted.commit_key;
                record.result_sequence = 1;
                record.status = PaymasterResultStatus::USER_PSBT_ACCEPTED;
                record.updated_at = 107;
                record.identity_signature.resize(64);
                BOOST_REQUIRE(provider_identity_key.SignSchnorr(GetPaymasterResultSignatureHash(record),
                    record.identity_signature, nullptr, uint256{}));
                if (evidence == 7) ++record.version;
                if (evidence == 8) record.identity_signature.front() ^= 1;
                BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_RESULT, quoted.commit_key), record));
            } else if (evidence == 9) {
                SelfRecoveryRecord record;
                ++record.version;
                BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_RECOVERY, std::string{request_id}), record));
            } else if (evidence == 10) {
                BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_ALT_RECOVERY_REQUEST, std::string{request_id}), uint256::ONE));
            } else {
                AlternativeRecoveryRecord record;
                ++record.version;
                BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_ALT_RECOVERY, uint256::ONE), record));
            }
        }
        const auto before = GetMockableDatabase(guarded).m_records;
        size_t expired{0};
        BOOST_CHECK(!guarded_store.ExpireProviderQuotes(121, expired, error));
        BOOST_CHECK_EQUAL(expired, 0U);
        BOOST_CHECK(!guarded_store.AbandonUnsignedClientSession(request_id, 121, error));
        BOOST_CHECK(!guarded_store.AbandonClientAttemptForFallback(request_id, quoted.attempt_id, 121, error));
        BOOST_CHECK(GetMockableDatabase(guarded).m_records == before);
        BOOST_CHECK(IsPaymasterInputReserved(guarded, user_input));
        LOCK(guarded.cs_wallet);
        BOOST_CHECK(guarded.IsLockedCoin(user_input));
    }
    {
        wallet::CWallet negative{m_node.chain.get(), "unsigned-authentic-negative-result",
                         DuplicateMockDatabase(m_wallet.GetDatabase())};
        PaymasterResult result;
        result.genesis_hash = Params().GenesisBlock().GetHash();
        result.provider_id = quoted.provider_id;
        result.commit_key = quoted.commit_key;
        result.result_sequence = 1;
        result.status = PaymasterResultStatus::REJECTED;
        result.updated_at = 107;
        result.identity_signature.resize(64);
        BOOST_REQUIRE(provider_identity_key.SignSchnorr(GetPaymasterResultSignatureHash(result),
            result.identity_signature, nullptr, uint256{}));
        BOOST_REQUIRE(negative.GetDatabase().MakeBatch()->Write(
            std::make_pair(DBKeys::PAYMASTER_RESULT, quoted.commit_key), result));
        BOOST_REQUIRE_MESSAGE(PaymasterStore{negative}.AbandonUnsignedClientSession(request_id, 107, error), error);
        BOOST_CHECK(!IsPaymasterInputReserved(negative, user_input));
        UserAuthorizationRecord unknown;
        ++unknown.version;
        BOOST_REQUIRE(negative.GetDatabase().MakeBatch()->Write(
            std::make_pair(DBKeys::PAYMASTER_USER_AUTH, quoted.commit_key), unknown));
        const auto closed_before = GetMockableDatabase(negative).m_records;
        BOOST_CHECK(!PaymasterStore{negative}.AbandonUnsignedClientSession(request_id, 108, error));
        BOOST_CHECK(GetMockableDatabase(negative).m_records == closed_before);
    }

    // An unsigned accepted quote may be abandoned for another provider. The
    // attempt/session/fee update is atomic and deliberately retains the user
    // input reservation for the next candidate.
    auto fallback_database = DuplicateMockDatabase(m_wallet.GetDatabase());
    wallet::CWallet fallback_wallet{m_node.chain.get(),
                                    "client-fallback-preauthorization",
                                    std::move(fallback_database)};
    WITH_LOCK(fallback_wallet.cs_wallet, fallback_wallet.SetLastBlockProcessed(
        observation_tip->nHeight, observation_tip->GetBlockHash()));
    PaymasterStore fallback_store{fallback_wallet};
    CheckPaymasterWriteFailures(fallback_wallet, 3,
        [&](std::string& failure) {
            return fallback_store.AbandonClientAttemptForFallback(request_id, quoted.attempt_id, 107, failure);
        },
        [&] {
            BOOST_CHECK(IsPaymasterInputReserved(fallback_wallet, user_input));
            ClientFeeLedger ledger;
            BOOST_REQUIRE(GetPaymasterClientFeeLedger(fallback_wallet, ledger));
            BOOST_CHECK(SerializePaymasterTestObject(ledger) == SerializePaymasterTestObject(accepted_fee_ledger));
        });
    auto concurrent_quote = paymaster_app::CaptureClientPaymentOutcome(fallback_wallet, request_id);
    concurrent_quote.queued = true;
    concurrent_quote.connection_pending = true;
    BOOST_REQUIRE_MESSAGE(fallback_store.AbandonClientAttemptForFallback(
                              request_id, quoted.attempt_id, 107, error),
                          error);
    ProviderAttempt fallback_attempt;
    PaymentSession fallback_session;
    BOOST_REQUIRE(fallback_store.GetAttempt(quoted.attempt_id,
                                            fallback_attempt));
    BOOST_REQUIRE(fallback_store.GetSessionByRequestId(request_id,
                                                       fallback_session));
    BOOST_CHECK(fallback_attempt.state == AttemptState::REJECTED);
    BOOST_CHECK(fallback_session.state == SessionState::INPUTS_RESERVED);
    // Deterministic interleaving: A captured the quote, B abandoned it, then
    // A reaches the common return boundary. Never revive A's review/effects.
    const auto after_fallback = paymaster_app::CaptureClientPaymentOutcome(
        fallback_wallet, request_id, concurrent_quote);
    BOOST_CHECK(after_fallback.attempt_state == AttemptState::REJECTED);
    BOOST_CHECK(!after_fallback.authorization_required.value_or(true));
    BOOST_CHECK(!after_fallback.psbt);
    BOOST_CHECK(!after_fallback.authorization_commitment);
    BOOST_CHECK(!after_fallback.queued.has_value());
    BOOST_CHECK(!after_fallback.connection_pending.has_value());
    const auto fallback_records = GetMockableDatabase(fallback_wallet).m_records;
    BOOST_CHECK(!paymaster_rpc::internal::ToJSON(after_fallback).exists("psbt"));
    BOOST_CHECK(GetMockableDatabase(fallback_wallet).m_records == fallback_records);
    {
        wallet::CWallet next_wallet{m_node.chain.get(), "current-candidate-result",
            DuplicateMockDatabase(fallback_wallet.GetDatabase())};
        WITH_LOCK(next_wallet.cs_wallet, next_wallet.SetLastBlockProcessed(
            observation_tip->nHeight, observation_tip->GetBlockHash()));
        auto next = candidate;
        next.attempt_id = uint256S("20");
        next.client_nonce = uint256S("23");
        next.created_at = next.updated_at = 108;
        auto next_intent = draft;
        next_intent.client_nonce = next.client_nonce;
        next.unsigned_intent = SerializePaymasterTestObject(next_intent);
        BOOST_REQUIRE_MESSAGE(PaymasterStore{next_wallet}.PreparePaymentIntent(
            request_id, next, 108, error), error);
        const auto current = paymaster_app::CaptureClientPaymentOutcome(next_wallet, request_id, concurrent_quote);
        BOOST_CHECK(current.attempt_id == next.attempt_id);
        BOOST_CHECK(current.attempt_state == AttemptState::CANDIDATE);
        BOOST_CHECK(!current.service_fee_cents);
        BOOST_CHECK(!current.authorization_commitment);
        BOOST_CHECK(!current.psbt);
        BOOST_CHECK(!current.queued.has_value());
        ++next.version;
        BOOST_REQUIRE(next_wallet.GetDatabase().MakeBatch()->Write(
            std::make_pair(DBKeys::PAYMASTER_ATTEMPT, next.attempt_id), next));
        const auto unknown_rows = GetMockableDatabase(next_wallet).m_records;
        BOOST_CHECK_THROW(paymaster_app::CaptureClientPaymentOutcome(
            next_wallet, request_id, concurrent_quote), ApplicationError);
        BOOST_CHECK(GetMockableDatabase(next_wallet).m_records == unknown_rows);
    }


    BOOST_CHECK(fallback_attempt.accepted_client_manifest_id == accepted_quote.accepted_client_manifest_id);
    BOOST_CHECK_EQUAL(fallback_attempt.client_manifest_accepted_at, accepted_quote.client_manifest_accepted_at);
    {
        wallet::CWallet expired{m_node.chain.get(), "accepted-unsigned-expired-replay",
                                DuplicateMockDatabase(m_wallet.GetDatabase())};
        PaymasterStore reopened{expired};
        PaymentSession restored;
        BOOST_REQUIRE(reopened.GetSessionByRequestId(request_id, restored));
        ProviderAttempt active;
        PaymentIntent active_intent;
        PaymasterQuote active_quote;
        LOCK(expired.cs_wallet);
        // The deadline itself is no longer current (IsPaymasterAuthorizationCurrent).
        BOOST_CHECK(!wallet::paymaster_app::FindDurableClientAuthorizationAttempt(expired, reopened,
            restored, accepted_quote.client_manifest.expires_at, active, active_intent, active_quote, error));
        BOOST_CHECK(error.empty());
        BOOST_REQUIRE(reopened.GetAttempt(quoted.attempt_id, active));
        BOOST_CHECK(active.state == AttemptState::REJECTED);
        BOOST_CHECK(active.accepted_client_manifest_id == accepted_quote.accepted_client_manifest_id);
        ClientFeeLedger fees;
        BOOST_REQUIRE(WalletBatch{expired.GetDatabase()}.ReadPaymasterClientFeeLedger(fees));
        const auto released = std::find_if(fees.reservations.begin(), fees.reservations.end(),
            [&](const auto& fee) { return fee.commit_key == active.commit_key; });
        BOOST_REQUIRE(released != fees.reservations.end());
        BOOST_CHECK(released->state == BudgetReservationState::RELEASED);
        BOOST_CHECK(IsPaymasterInputReserved(expired, user_input));
    }
    {
        wallet::ClientAuthorizationState state;
        BOOST_REQUIRE_MESSAGE(fallback_store.GetClientAuthorizationState(fallback_session, fallback_attempt, 108, state, error), error);
        BOOST_CHECK(state == wallet::ClientAuthorizationState::CLOSED_UNSIGNED);
        ProviderAttempt active;
        PaymentIntent active_intent;
        PaymasterQuote active_quote;
        LOCK(fallback_wallet.cs_wallet);
        BOOST_CHECK(!wallet::paymaster_app::FindDurableClientAuthorizationAttempt(fallback_wallet,
            fallback_store, fallback_session, 108, active, active_intent, active_quote, error));
        BOOST_CHECK(error.empty());
        auto altered = fallback_attempt;
        altered.accepted_client_manifest_id = GetRandHash();
        BOOST_REQUIRE(WalletBatch{fallback_wallet.GetDatabase()}.WritePaymasterAttempt(altered));
        BOOST_CHECK(!fallback_store.GetClientAuthorizationState(fallback_session, altered, 108, state, error));
        BOOST_REQUIRE(WalletBatch{fallback_wallet.GetDatabase()}.WritePaymasterAttempt(fallback_attempt));
    }
    {
        wallet::CWallet repeated{m_node.chain.get(), "fallback-repeat-independent-authority",
                                 DuplicateMockDatabase(fallback_wallet.GetDatabase())};
        UserAuthorizationRecord unknown;
        ++unknown.version;
        BOOST_REQUIRE(repeated.GetDatabase().MakeBatch()->Write(
            std::make_pair(DBKeys::PAYMASTER_USER_AUTH, quoted.commit_key), unknown));
        const auto before = GetMockableDatabase(repeated).m_records;
        BOOST_CHECK(!PaymasterStore{repeated}.AbandonClientAttemptForFallback(request_id, quoted.attempt_id, 108, error));
        BOOST_CHECK(GetMockableDatabase(repeated).m_records == before);
    }
    BOOST_CHECK(IsPaymasterInputReserved(fallback_wallet, user_input));
    ClientFeeLedger fallback_fee_ledger;
    {
        LOCK(fallback_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{fallback_wallet.GetDatabase()}
                          .ReadPaymasterClientFeeLedger(
                              fallback_fee_ledger));
    }
    const auto fallback_fee = std::find_if(
        fallback_fee_ledger.reservations.begin(),
        fallback_fee_ledger.reservations.end(),
        [&](const ClientFeeReservation& reservation) {
            return reservation.commit_key == quoted.commit_key;
        });
    BOOST_REQUIRE(fallback_fee != fallback_fee_ledger.reservations.end());
    BOOST_CHECK(fallback_fee->state == BudgetReservationState::RELEASED);

    // Expiry has the same all-or-nothing guarantee and, when no other live
    // attempt remains, releases the still-unsigned DD inputs as well.
    auto expiry_database = DuplicateMockDatabase(m_wallet.GetDatabase());
    wallet::CWallet expiry_wallet{m_node.chain.get(),
                                  "client-quote-expiry",
                                  std::move(expiry_database)};
    PaymasterStore expiry_store{expiry_wallet};
    {
        LOCK(expiry_wallet.cs_wallet);
        // Copying the database does not recreate the running wallet's locks.
        expiry_wallet.LockPaymasterCoin(user_input);
        BOOST_REQUIRE(expiry_wallet.IsLockedCoin(user_input));
    }
    auto& expiry_mock = GetMockableDatabase(expiry_wallet);
    const MockableData before_expiry = expiry_mock.m_records;
    {
        // Expiring the same unsigned quote must retain an ordinary persistent
        // lock added while its reservation was still active, including reload.
        wallet::CWallet manual_wallet{m_node.chain.get(), "manual-lock-quote-expiry",
                                      DuplicateMockDatabase(expiry_wallet.GetDatabase())};
        BOOST_REQUIRE(manual_wallet.LoadWallet() == DBErrors::LOAD_OK);
        {
            LOCK(manual_wallet.cs_wallet);
            WalletBatch batch{manual_wallet.GetDatabase()};
            BOOST_REQUIRE(manual_wallet.LockCoin(user_input, &batch));
        }
        size_t expired{0};
        BOOST_REQUIRE_MESSAGE(PaymasterStore{manual_wallet}.ExpireProviderQuotes(121, expired, error), error);
        BOOST_CHECK_EQUAL(expired, 1U);
        BOOST_CHECK(!IsPaymasterInputReserved(manual_wallet, user_input));
        {
            LOCK(manual_wallet.cs_wallet);
            BOOST_CHECK(manual_wallet.IsLockedCoin(user_input));
        }
        wallet::CWallet reloaded{m_node.chain.get(), "manual-lock-after-quote-expiry",
                                DuplicateMockDatabase(manual_wallet.GetDatabase())};
        BOOST_REQUIRE(reloaded.LoadWallet() == DBErrors::LOAD_OK);
        LOCK(reloaded.cs_wallet);
        BOOST_CHECK(reloaded.IsLockedCoin(user_input));
    }
    size_t expired_quotes{0};
    expiry_mock.FailWriteAt(2);
    BOOST_CHECK(!expiry_store.ExpireProviderQuotes(
        121, expired_quotes, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    expiry_mock.ClearFailureInjection();
    BOOST_CHECK(expiry_mock.m_records == before_expiry);
    BOOST_CHECK_EQUAL(expired_quotes, 0U);
    {
        LOCK(expiry_wallet.cs_wallet);
        BOOST_CHECK(expiry_wallet.IsLockedCoin(user_input));
    }
    expiry_mock.FailCommit();
    BOOST_CHECK(!expiry_store.ExpireProviderQuotes(121, expired_quotes, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    expiry_mock.ClearFailureInjection();
    BOOST_CHECK(expiry_mock.m_records == before_expiry);
    {
        LOCK(expiry_wallet.cs_wallet);
        BOOST_CHECK(expiry_wallet.IsLockedCoin(user_input));
    }
    BOOST_REQUIRE_MESSAGE(expiry_store.ExpireProviderQuotes(
                              121, expired_quotes, error),
                          error);
    BOOST_CHECK_EQUAL(expired_quotes, 1U);
    ProviderAttempt expired_attempt;
    PaymentSession expired_session;
    BOOST_REQUIRE(expiry_store.GetAttempt(quoted.attempt_id,
                                          expired_attempt));
    BOOST_REQUIRE(expiry_store.GetSessionByRequestId(request_id,
                                                     expired_session));
    BOOST_CHECK(expired_attempt.state == AttemptState::QUOTE_EXPIRED);
    BOOST_CHECK(expired_session.state == SessionState::FAILED);
    BOOST_CHECK(!IsPaymasterInputReserved(expiry_wallet, user_input));
    {
        LOCK(expiry_wallet.cs_wallet);
        BOOST_CHECK(!expiry_wallet.IsLockedCoin(user_input));
    }
    PaymentSession next_session;
    constexpr auto next_request = "550e8400-e29b-41d4-a716-446655440005";
    BOOST_REQUIRE(expiry_store.CreateOrJoinSession(next_request, uint256S("1234"), FeeMode::PAYMASTER,
        122, next_session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(expiry_store, next_request, {{user_input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 122, error), error);
    ClientFeeLedger expired_fee_ledger;
    {
        LOCK(expiry_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{expiry_wallet.GetDatabase()}
                          .ReadPaymasterClientFeeLedger(
                              expired_fee_ledger));
    }
    const auto expired_fee = std::find_if(
        expired_fee_ledger.reservations.begin(),
        expired_fee_ledger.reservations.end(),
        [&](const ClientFeeReservation& reservation) {
            return reservation.commit_key == quoted.commit_key;
        });
    BOOST_REQUIRE(expired_fee != expired_fee_ledger.reservations.end());
    BOOST_CHECK(expired_fee->state == BudgetReservationState::RELEASED);
    BOOST_REQUIRE(expiry_store.ExpireProviderQuotes(
        122, expired_quotes, error));
    BOOST_CHECK_EQUAL(expired_quotes, 0U);

    // The attempt keeps its embedded proof for forensic/recovery purposes,
    // while the global snapshot and outpoint indexes are bounded after the
    // replay/evidence horizon. A failed compaction must not leave half-erased
    // indexes behind.
    {
        LOCK(expiry_wallet.cs_wallet);
        WalletBatch batch{expiry_wallet.GetDatabase()};
        ValidatedCapacitySnapshot snapshot;
        uint256 indexed_snapshot;
        CapacityResourceBinding resource;
        BOOST_REQUIRE(batch.ReadPaymasterCapacitySnapshot(
            quoted.capacity_snapshot.snapshot_id, snapshot));
        BOOST_REQUIRE(batch.ReadPaymasterCapacitySlot(
            quoted.capacity_snapshot.resource_commitment, indexed_snapshot));
        BOOST_REQUIRE(indexed_snapshot == snapshot.snapshot_id);
        BOOST_REQUIRE(batch.ReadPaymasterCapacityResource(
            quoted.provider_id, provider_capacity_input.outpoint, resource));
        BOOST_REQUIRE(resource.snapshot_id == snapshot.snapshot_id);
    }
    const MockableData before_capacity_compaction = expiry_mock.m_records;
    size_t compacted_snapshots{0};
    // Compaction is erase-only, so inject the fallible transaction commit
    // rather than a write that this path intentionally never performs.
    expiry_mock.FailCommit();
    BOOST_CHECK(!expiry_store.CompactClientCapacitySnapshots(
        86525, compacted_snapshots, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    expiry_mock.ClearFailureInjection();
    BOOST_CHECK(expiry_mock.m_records == before_capacity_compaction);
    BOOST_CHECK_EQUAL(compacted_snapshots, 0U);
    BOOST_REQUIRE_MESSAGE(expiry_store.CompactClientCapacitySnapshots(
                              86525, compacted_snapshots, error),
                          error);
    BOOST_CHECK_EQUAL(compacted_snapshots, 1U);
    {
        LOCK(expiry_wallet.cs_wallet);
        WalletBatch batch{expiry_wallet.GetDatabase()};
        ValidatedCapacitySnapshot removed_snapshot;
        uint256 removed_slot;
        CapacityResourceBinding removed_resource;
        BOOST_CHECK(!batch.ReadPaymasterCapacitySnapshot(
            quoted.capacity_snapshot.snapshot_id, removed_snapshot));
        BOOST_CHECK(!batch.ReadPaymasterCapacitySlot(
            quoted.capacity_snapshot.resource_commitment, removed_slot));
        BOOST_CHECK(!batch.ReadPaymasterCapacityResource(
            quoted.provider_id, provider_capacity_input.outpoint,
            removed_resource));
    }

    // A stale generic update cannot clear the dedicated approval fields.
    ProviderAttempt stale_quote = quoted;
    stale_quote.updated_at = 107;
    BOOST_CHECK(!store.UpdateAttempt(request_id, stale_quote, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_CLIENT_AUTHORIZATION_ACCEPTANCE_CONFLICT");
    BOOST_CHECK(database.m_records == after_client_acceptance);

    auto approval_restart = DuplicateMockDatabase(m_wallet.GetDatabase());
    WalletBatch approval_batch{*approval_restart};
    ProviderAttempt restarted_approved_quote;
    BOOST_REQUIRE(approval_batch.ReadPaymasterAttempt(
        quoted.attempt_id, restarted_approved_quote));
    BOOST_CHECK_EQUAL(restarted_approved_quote.accepted_client_manifest_id,
                      quoted.client_manifest.manifest_id);
    BOOST_CHECK_EQUAL(restarted_approved_quote.client_manifest_accepted_at,
                      106);
    quoted = std::move(accepted_quote);

    ProviderAttempt by_template;
    BOOST_REQUIRE(store.GetAttemptByTemplateCommitment(quoted.template_commitment, by_template));
    BOOST_CHECK_EQUAL(by_template.attempt_id, quoted.attempt_id);
    ProviderAttempt by_unsigned_txid;
    BOOST_REQUIRE(store.GetAttemptByUnsignedTxid(quoted.unsigned_txid, by_unsigned_txid));
    BOOST_CHECK_EQUAL(by_unsigned_txid.attempt_id, quoted.attempt_id);

    ProviderAttempt tampered = quoted;
    tampered.state = AttemptState::USER_SIGNED;
    tampered.signed_quote = {9};
    tampered.user_signed_psbt = {7, 8};
    tampered.updated_at = 107;
    BOOST_CHECK(!store.UpdateAttempt(request_id, tampered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_QUOTE_CONFLICT");

    ProviderAttempt user_signed = quoted;
    user_signed.state = AttemptState::USER_SIGNED;
    user_signed.user_signed_psbt = {7, 8};
    user_signed.updated_at = 107;
    CheckPaymasterWriteFailures(m_wallet, 4,
        [&](std::string& failure) { return store.UpdateAttempt(request_id, user_signed, failure); },
        [&] {
            wallet::CWallet reopened{m_node.chain.get(), "client-signature-write-failure",
                             DuplicateMockDatabase(m_wallet.GetDatabase())};
            PaymasterStore reopened_store{reopened};
            ProviderAttempt persisted;
            BOOST_REQUIRE(reopened_store.GetAttempt(quoted.attempt_id, persisted));
            BOOST_CHECK(persisted.user_signed_psbt.empty());
            BOOST_CHECK_EQUAL(persisted.accepted_client_manifest_id, quoted.client_manifest.manifest_id);
            BOOST_CHECK(IsPaymasterInputReserved(reopened, user_input));
            ClientFeeLedger ledger;
            BOOST_REQUIRE(GetPaymasterClientFeeLedger(reopened, ledger));
            BOOST_CHECK(SerializePaymasterTestObject(ledger) == SerializePaymasterTestObject(accepted_fee_ledger));
            LOCK(m_wallet.cs_wallet);
            BOOST_CHECK(m_wallet.IsLockedCoin(user_input));
        });
    // Fork the accepted quote to check both outcomes from the same private signature.
    {
        wallet::CWallet signing_wallet{m_node.chain.get(), "client-private-signature",
            DuplicateMockDatabase(m_wallet.GetDatabase())};
        BOOST_REQUIRE(signing_wallet.LoadWallet() == DBErrors::LOAD_OK);
        PaymasterStore signing_store{signing_wallet};
        BOOST_REQUIRE_MESSAGE(signing_store.StoreLocalClientSignature(request_id, user_signed, error), error);

        wallet::CWallet reopened{m_node.chain.get(), "client-private-signature-reopen",
            DuplicateMockDatabase(signing_wallet.GetDatabase())};
        BOOST_REQUIRE(reopened.LoadWallet() == DBErrors::LOAD_OK);
        PaymasterStore reopened_store{reopened};
        PaymentSession local;
        BOOST_REQUIRE(reopened_store.GetSessionByRequestId(request_id, local));
        BOOST_CHECK(local.pending_phase == PendingPhase::CLIENT_SIGNATURE_LOCAL);
        BOOST_CHECK(reopened_store.CanAbandonLocalClientSignature(request_id));
        BOOST_CHECK(!reopened_store.GetExposedClientSignature(request_id, user_signed));
        BOOST_CHECK(!paymaster_app::CaptureClientPaymentOutcome(reopened, request_id).psbt);
        BOOST_CHECK(IsPaymasterInputReserved(reopened, user_input));

        auto& reopened_db = GetMockableDatabase(reopened);
        reopened_db.FailCommit();
        BOOST_CHECK(!reopened_store.MarkClientSignatureExposed(request_id, user_signed, error));
        reopened_db.ClearFailureInjection();
        BOOST_CHECK(reopened_store.CanAbandonLocalClientSignature(request_id));
        BOOST_CHECK(!reopened_store.GetExposedClientSignature(request_id, user_signed));

        wallet::CWallet backup{m_node.chain.get(), "client-private-signature-backup",
            DuplicateMockDatabase(reopened.GetDatabase())};
        bool restore_marked{false};
        BOOST_REQUIRE_MESSAGE(MarkPaymasterClientRestored(backup.GetDatabase(), local.created_at - 1,
                                                         restore_marked, error), error);
        PaymasterStore backup_store{backup};
        BOOST_CHECK(!backup_store.CanAbandonLocalClientSignature(request_id));
        BOOST_CHECK(!backup_store.AbandonUnsignedClientSession(request_id, 108, error));
        BOOST_CHECK(IsPaymasterInputReserved(backup, user_input));

        BOOST_REQUIRE_MESSAGE(signing_store.MarkClientSignatureExposed(request_id, user_signed, error), error);
        BOOST_CHECK(signing_store.GetExposedClientSignature(request_id, user_signed) == user_signed.user_signed_psbt);
        BOOST_CHECK(!signing_store.CanAbandonLocalClientSignature(request_id));
        BOOST_CHECK(!signing_store.AbandonUnsignedClientSession(request_id, 108, error));
        BOOST_CHECK(IsPaymasterInputReserved(signing_wallet, user_input));

        reopened_db.FailCommit();
        BOOST_CHECK(!reopened_store.AbandonUnsignedClientSession(request_id, 108, error));
        reopened_db.ClearFailureInjection();
        BOOST_CHECK(IsPaymasterInputReserved(reopened, user_input));
        BOOST_REQUIRE_MESSAGE(reopened_store.AbandonUnsignedClientSession(request_id, 108, error), error);
        BOOST_REQUIRE_MESSAGE(reopened_store.AbandonUnsignedClientSession(request_id, 109, error), error);
        BOOST_CHECK(!reopened_store.MarkClientSignatureExposed(request_id, user_signed, error));
        BOOST_CHECK(!reopened_store.GetExposedClientSignature(request_id, user_signed));
        BOOST_CHECK(!IsPaymasterInputReserved(reopened, user_input));
        BOOST_REQUIRE(reopened_store.GetSessionByRequestId(request_id, local));
        const auto closed = paymaster_app::CaptureClientSession(reopened_store, local, "refresh");
        BOOST_CHECK(closed.view.unsigned_closed);
        ClientFeeLedger released;
        BOOST_REQUIRE(GetPaymasterClientFeeLedger(reopened, released));
        BOOST_REQUIRE_EQUAL(released.reservations.size(), 1U);
        BOOST_CHECK(released.reservations.front().state == BudgetReservationState::RELEASED);
    }

    // Attempt, reservation, wallet flag, and session are committed together.
    // A fifth write would be the forbidden post-commit SetWalletFlag path.
    database.FailWriteAt(4);
    BOOST_REQUIRE(store.UpdateAttempt(request_id, user_signed, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 4U);
    database.ClearFailureInjection();
    BOOST_CHECK(m_wallet.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION));
    BOOST_CHECK(!store.AbandonClientAttemptForFallback(
        request_id, candidate.attempt_id, 107, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_FALLBACK_AUTHORIZATION_MAY_EXIST");
    BOOST_CHECK(!store.AbandonUnsignedClientSession(request_id, 107, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_UNSIGNED_ABANDON_AUTHORIZATION_MAY_EXIST");
    PaymentSession pending;
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, pending));
    BOOST_CHECK(pending.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(pending.pending_phase == PendingPhase::USER_SIGNATURE_SENT);

    {
        ScopedRecoveryMockTime expired_time{quoted.retry_until + 1};
        const auto signed_snapshot = paymaster_app::CaptureClientPaymentOutcome(m_wallet, request_id);
        BOOST_CHECK(!signed_snapshot.authorization_required.value_or(true));
        BOOST_CHECK(signed_snapshot.authorization_accepted.value_or(false));
        BOOST_REQUIRE(signed_snapshot.psbt);
        BOOST_CHECK(*signed_snapshot.psbt == user_signed.user_signed_psbt);
        BOOST_CHECK(signed_snapshot.authorization_commitment == quoted.client_manifest.manifest_id);
        const auto quote_retry = paymaster_app::CaptureClientPaymentOutcome(m_wallet, request_id,
            signed_snapshot, paymaster_app::ClientPaymentArtifact::UNSIGNED_TEMPLATE);
        BOOST_REQUIRE(quote_retry.psbt);
        BOOST_CHECK(*quote_retry.psbt == quoted.unsigned_psbt);
        BOOST_CHECK(quote_retry.attempt_state == signed_snapshot.attempt_state);
        BOOST_CHECK(!quote_retry.authorization_required.value_or(true));
    }

    // A committed signature with a lost reply must remain exactly replayable
    // from persisted state. Neither quote expiry nor another cancellation
    // attempt may turn that signed state back into spendable inputs.
    wallet::CWallet reopened{m_node.chain.get(), "client-signed-lost-reply",
                     DuplicateMockDatabase(m_wallet.GetDatabase())};
    PaymasterStore reopened_store{reopened};
    auto& reopened_database = GetMockableDatabase(reopened);
    const MockableData signed_rows{reopened_database.m_records};
    reopened_database.FailCommit();
    const bool failed_retry = reopened_store.UpdateAttempt(request_id, user_signed, error);
    reopened_database.ClearFailureInjection();
    BOOST_CHECK(!failed_retry);
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    BOOST_CHECK(reopened_database.m_records == signed_rows);
    BOOST_REQUIRE_MESSAGE(reopened_store.UpdateAttempt(request_id, user_signed, error), error);
    BOOST_CHECK(reopened_database.m_records == signed_rows);
    size_t reopened_expired_quotes{0};
    BOOST_REQUIRE_MESSAGE(reopened_store.ExpireProviderQuotes(200000, reopened_expired_quotes, error), error);
    BOOST_CHECK_EQUAL(reopened_expired_quotes, 0U);
    BOOST_CHECK(!reopened_store.AbandonClientAttemptForFallback(request_id, quoted.attempt_id, 200001, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_FALLBACK_AUTHORIZATION_MAY_EXIST");
    BOOST_CHECK(!reopened_store.AbandonUnsignedClientSession(request_id, 200001, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_UNSIGNED_ABANDON_AUTHORIZATION_MAY_EXIST");
    BOOST_CHECK(reopened_database.m_records == signed_rows);
    BOOST_CHECK(IsPaymasterInputReserved(reopened, user_input));
}

BOOST_AUTO_TEST_CASE(provider_quote_cancellation_rejects_client_session_without_releasing_pool)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440005";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                                            session, error) == CreatePaymasterSessionResult::CREATED);
    ProviderAttempt candidate;
    candidate.attempt_id = uint256S("31");
    candidate.provider_id = uint256S("32");
    candidate.created_at = candidate.updated_at = 101;
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::AddAttempt(store, request_id, candidate, error));

    ProviderAttempt quoted = candidate;
    quoted.session_id = session.session_id;
    quoted.state = AttemptState::QUOTED;
    quoted.commit_key = uint256S("33");
    quoted.updated_at = 102;
    CKey pool_key;
    pool_key.MakeNewKey(true);
    TaprootBuilder pool_builder;
    pool_builder.Finalize(XOnlyPubKey{pool_key.GetPubKey()});
    ProviderPoolEntry pool_entry;
    pool_entry.outpoint = COutPoint{uint256S("34"), 0};
    pool_entry.purpose = PoolPurpose::OPERATIONAL;
    pool_entry.asset = PoolAsset::DGB;
    pool_entry.state = PoolEntryState::RESERVED;
    pool_entry.script_pub_key = GetScriptForDestination(pool_builder.GetOutput());
    pool_entry.dgb_value = DGBSatoshis{1000};
    pool_entry.confirmation_height = 1;
    pool_entry.reservation_id = quoted.commit_key;
    pool_entry.updated_at = 102;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(quoted));
        BOOST_REQUIRE(batch.WritePaymasterProviderPool({pool_entry}));
    }

    ProviderAttempt canceled;
    auto& database = GetMockableDatabase(m_wallet);
    const auto unsigned_rows = database.m_records;
    for (const auto* record_type : {&DBKeys::PAYMASTER_PROVIDER_COMMIT,
                                   &DBKeys::PAYMASTER_RESULT,
                                   &DBKeys::PAYMASTER_USER_AUTH}) {
        BOOST_REQUIRE(database.MakeBatch()->Write(
            std::make_pair(*record_type, quoted.commit_key), uint16_t{65535}));
        const auto unknown = database.m_records;
        BOOST_CHECK(!store.CancelProviderQuote(quoted.attempt_id, 103, canceled, error));
        BOOST_CHECK(database.m_records == unknown);
        database.m_records = unsigned_rows;
    }
    // CreateOrJoinSession made a client session. A matching-looking pool row
    // does not turn it into authenticated provider authority. Successful
    // release/rollback is covered with signed provider fixtures in the security suite.
    BOOST_CHECK(!store.CancelProviderQuote(quoted.attempt_id, 103, canceled, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST");
    BOOST_CHECK(!store.CancelProviderQuote(quoted.attempt_id, 104, canceled, error));
    BOOST_CHECK(database.m_records == unsigned_rows);
    std::vector<ProviderPoolEntry> pool;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterProviderPool(pool));
    }
    BOOST_REQUIRE_EQUAL(pool.size(), 1U);
    BOOST_CHECK(pool.front().state == PoolEntryState::RESERVED);
    BOOST_CHECK(pool.front().reservation_id == quoted.commit_key);
    BOOST_CHECK_EQUAL(pool.front().updated_at, 102);

    ProviderAttempt signed_attempt = candidate;
    signed_attempt.attempt_id = uint256S("35");
    signed_attempt.created_at = signed_attempt.updated_at = 105;
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::AddAttempt(store, request_id, signed_attempt, error));
    signed_attempt.session_id = session.session_id;
    signed_attempt.state = AttemptState::USER_SIGNED;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(signed_attempt));
    }
    BOOST_CHECK(!store.CancelProviderQuote(signed_attempt.attempt_id, 106, canceled, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST");
}

BOOST_AUTO_TEST_CASE(provider_quote_expiry_requires_authenticated_provider_evidence)
{
    PaymasterStore store{m_wallet};
    std::string error;

    ProviderPolicy advertised;
    advertised.funding_models = FUNDING_MODEL_USER_PAID;
    advertised.sponsorship_scope = SponsorshipScope::PUBLIC;
    advertised.fee_rate_bps = 10;
    advertised.min_payment = DDCents{100};
    advertised.max_payment = DDCents{10000};
    advertised.quote_ttl = 30;
    advertised.maximum_network_fee = DGBSatoshis{100};

    ProviderSafetyPolicy safety;
    safety.user_paid.maximum_network_fee_per_transaction = DGBSatoshis{100};
    safety.user_paid.maximum_reserved_network_fee = DGBSatoshis{1000};
    safety.user_paid.maximum_network_fee_per_hour = DGBSatoshis{1000};
    safety.user_paid.maximum_network_fee_per_day = DGBSatoshis{10000};
    safety.user_paid.maximum_completed_per_hour = 10;
    safety.user_paid.maximum_completed_per_day = 100;
    safety.maximum_active_quotes_total = 10;
    safety.maximum_active_quotes_per_netgroup = 5;
    safety.maximum_active_quotes_per_recipient = 5;
    safety.maximum_quote_requests_per_netgroup_per_minute = 10;
    safety.updated_at = 100;

    ProviderBudgetLedger ledger;
    ledger.recipient_bucket_secret = uint256S("70");
    ledger.accounting_time_high_water = 100;

    CKey pool_key;
    pool_key.MakeNewKey(true);
    TaprootBuilder pool_builder;
    pool_builder.Finalize(XOnlyPubKey{pool_key.GetPubKey()});
    const CScript pool_script = GetScriptForDestination(pool_builder.GetOutput());

    struct QuoteFixture {
        PaymentSession session;
        ProviderAttempt attempt;
        ProviderPoolEntry pool_entry;
    };
    const auto make_quote = [&](const std::string& request_id,
                                const uint256& session_id,
                                const uint256& attempt_id,
                                const uint256& commit_key,
                                const uint256& pool_txid) {
        QuoteFixture fixture;
        fixture.session.request_id = request_id;
        fixture.session.session_id = session_id;
        fixture.session.canonical_request_hash = Hash(request_id);
        fixture.session.fee_mode_requested = FeeMode::PAYMASTER;
        fixture.session.fee_mode_used = FeeMode::PAYMASTER;
        fixture.session.state = SessionState::INPUTS_RESERVED;
        fixture.session.pending_phase = PendingPhase::NONE;
        fixture.session.attempt_ids = {attempt_id};
        fixture.session.created_at = 100;
        fixture.session.updated_at = 101;
        fixture.session.provider_side = true;

        fixture.attempt.session_id = session_id;
        fixture.attempt.attempt_id = attempt_id;
        fixture.attempt.provider_id = uint256S("71");
        fixture.attempt.state = AttemptState::QUOTED;
        fixture.attempt.commit_key = commit_key;
        fixture.attempt.quote_expires_at = 110;
        fixture.attempt.retry_until = 200;
        fixture.attempt.created_at = fixture.attempt.updated_at = 101;

        fixture.pool_entry.outpoint = COutPoint{pool_txid, 0};
        fixture.pool_entry.purpose = PoolPurpose::OPERATIONAL;
        fixture.pool_entry.asset = PoolAsset::DGB;
        fixture.pool_entry.state = PoolEntryState::RESERVED;
        fixture.pool_entry.script_pub_key = pool_script;
        fixture.pool_entry.dgb_value = DGBSatoshis{1000};
        fixture.pool_entry.confirmation_height = 1;
        fixture.pool_entry.reservation_id = commit_key;
        fixture.pool_entry.updated_at = 101;
        return fixture;
    };

    const QuoteFixture expired = make_quote(
        "550e8400-e29b-41d4-a716-446655440101", uint256S("72"),
        uint256S("73"), uint256S("74"), uint256S("75"));
    QuoteFixture authorized = make_quote(
        "550e8400-e29b-41d4-a716-446655440102", uint256S("76"),
        uint256S("77"), uint256S("78"), uint256S("79"));
    QuoteFixture state_protected = make_quote(
        "550e8400-e29b-41d4-a716-446655440103", uint256S("7a"),
        uint256S("7b"), uint256S("7c"), uint256S("7d"));
    state_protected.session.state = SessionState::AUTHORIZED;

    const uint256 recipient_bucket = uint256S("7e");
    const uint256 netgroup_bucket = uint256S("7f");
    for (const uint256& commit_key : {expired.attempt.commit_key,
                                      authorized.attempt.commit_key,
                                      state_protected.attempt.commit_key}) {
        BOOST_REQUIRE_MESSAGE(
            ReserveProviderBudget(ledger, safety, FundingModel::USER_PAID,
                                  SponsorshipScope::PUBLIC, commit_key,
                                  DGBSatoshis{50}, recipient_bucket, 101, error,
                                  netgroup_bucket),
            error);
    }

    UserAuthorizationRecord durable_authorization;
    durable_authorization.commit_key = authorized.attempt.commit_key;
    durable_authorization.attempt_id = authorized.attempt.attempt_id;
    durable_authorization.canonical_psbt_hash = uint256S("80");
    durable_authorization.accepted_at = 102;
    durable_authorization.retry_until = 200;

    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterPolicy(advertised));
        BOOST_REQUIRE(batch.WritePaymasterProviderSafetyPolicy(safety));
        BOOST_REQUIRE(batch.WritePaymasterProviderBudgetLedger(ledger));
        const QuoteFixture* fixtures[]{&expired, &authorized, &state_protected};
        for (const QuoteFixture* fixture : fixtures) {
            BOOST_REQUIRE(batch.WritePaymasterSession(fixture->session));
            BOOST_REQUIRE(batch.WritePaymasterSessionId(
                fixture->session.session_id, fixture->session.request_id));
            BOOST_REQUIRE(batch.WritePaymasterAttempt(fixture->attempt));
        }
        BOOST_REQUIRE(batch.WritePaymasterUserAuthorization(durable_authorization));
        BOOST_REQUIRE(batch.WritePaymasterProviderPool(
            {expired.pool_entry, authorized.pool_entry, state_protected.pool_entry}));
    }

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_expiry = database.m_records;
    size_t expired_count{0};
    // These records deliberately lack the identity, signed quote and provider
    // manifest. Expired labels, reserved pool rows and a ledger alone cannot
    // authorize release. Real signed fixtures retain the successful expiry,
    // every write/commit failure, receipt, independent-evidence and replay
    // assertions in provider_unsigned_close_preserves_bindings_and_is_atomic
    // and provider_user_only_deadlines_close_and_prune in the security suite.
    for (const int64_t now : {111, 112}) {
        BOOST_CHECK(!store.ExpireProviderQuotes(now, expired_count, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST");
        BOOST_CHECK(database.m_records == before_expiry);
        BOOST_CHECK_EQUAL(expired_count, 0U);
    }
    const QuoteFixture* const checked_fixtures[]{&expired, &authorized, &state_protected};
    for (const QuoteFixture* fixture : checked_fixtures) {
        ProviderAttempt persisted_attempt;
        BOOST_REQUIRE(store.GetAttempt(fixture->attempt.attempt_id, persisted_attempt));
        BOOST_CHECK(persisted_attempt.state == fixture->attempt.state);
        PaymentSession persisted_session;
        BOOST_REQUIRE(store.GetSessionByRequestId(fixture->session.request_id, persisted_session));
        BOOST_CHECK(persisted_session.state == fixture->session.state);
    }

    std::vector<ProviderPoolEntry> pool;
    ProviderBudgetLedger persisted_ledger;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
        BOOST_REQUIRE(batch.ReadPaymasterProviderBudgetLedger(persisted_ledger));
    }
    BOOST_REQUIRE_EQUAL(pool.size(), 3U);
    for (const QuoteFixture* fixture : checked_fixtures) {
        const auto entry = std::find_if(pool.begin(), pool.end(), [&](const ProviderPoolEntry& candidate) {
            return candidate.outpoint == fixture->pool_entry.outpoint;
        });
        BOOST_REQUIRE(entry != pool.end());
        BOOST_CHECK(entry->state == PoolEntryState::RESERVED);
        BOOST_CHECK(entry->reservation_id == fixture->attempt.commit_key);
    }
    BOOST_REQUIRE_EQUAL(persisted_ledger.reservations.size(), 3U);
    for (const ProviderBudgetReservation& reservation : persisted_ledger.reservations) {
        BOOST_CHECK(reservation.state == BudgetReservationState::RESERVED);
    }
}

static void CheckProviderQuoteCommit(WalletTestingSetup& fixture, bool fail_commit)
{
    auto& m_wallet = fixture.m_wallet;
    auto& m_node = fixture.m_node;
    constexpr int64_t now{1000};
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440201";
    PaymasterStore store{m_wallet};
    std::string error;

    ProviderPolicy advertised;
    advertised.funding_models = FUNDING_MODEL_SPONSORED;
    advertised.sponsorship_scope = SponsorshipScope::PUBLIC;
    advertised.fee_rate_bps = 0;
    advertised.min_payment = DDCents{100};
    advertised.max_payment = DDCents{10000};
    advertised.quote_ttl = 60;
    advertised.maximum_network_fee = DGBSatoshis{500};

    ProviderSafetyPolicy safety;
    safety.public_sponsored.maximum_network_fee_per_transaction =
        DGBSatoshis{500};
    safety.public_sponsored.maximum_reserved_network_fee = DGBSatoshis{5000};
    safety.public_sponsored.maximum_network_fee_per_hour = DGBSatoshis{5000};
    safety.public_sponsored.maximum_network_fee_per_day = DGBSatoshis{50000};
    safety.public_sponsored.maximum_completed_per_hour = 10;
    safety.public_sponsored.maximum_completed_per_day = 100;
    safety.maximum_active_quotes_total = 10;
    safety.maximum_active_quotes_per_netgroup = 5;
    safety.maximum_active_quotes_per_recipient = 5;
    safety.maximum_quote_requests_per_netgroup_per_minute = 2;
    safety.updated_at = now - 10;

    PaymentSession session;
    session.request_id = request_id;
    session.session_id = uint256S("91");
    session.canonical_request_hash = uint256S("92");
    session.fee_mode_requested = FeeMode::PAYMASTER;
    session.fee_mode_used = FeeMode::PAYMASTER;
    session.created_at = now;
    session.updated_at = now;

    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(
        BuildValidClientResultArtifacts(
            m_wallet, session, request_id, uint256S("93"), now, artifacts,
            error, &advertised),
        error);

    PaymasterQuoteRequest request;
    PaymasterQuoteResponse response;
    PaymasterCapacityRequest capacity_request;
    PaymasterCapacityProof capacity_proof;
    CollaborativePSBTTemplate trusted;
    {
        CDataStream request_stream{artifacts.attempt.quote_request,
                                   SER_NETWORK, ::PROTOCOL_VERSION};
        request_stream >> request;
        BOOST_REQUIRE(request_stream.empty());
        SpanReader response_stream{::PROTOCOL_VERSION,
                                   artifacts.attempt.signed_quote};
        response_stream >> response;
        BOOST_REQUIRE(response_stream.empty());
        SpanReader capacity_request_stream{
            ::PROTOCOL_VERSION, artifacts.attempt.capacity_request};
        capacity_request_stream >> capacity_request;
        BOOST_REQUIRE(capacity_request_stream.empty());
        SpanReader capacity_proof_stream{
            ::PROTOCOL_VERSION,
            artifacts.attempt.capacity_snapshot.capacity_proof};
        capacity_proof_stream >> capacity_proof;
        BOOST_REQUIRE(capacity_proof_stream.empty());
        SpanReader psbt_stream{::PROTOCOL_VERSION,
                               artifacts.attempt.unsigned_psbt};
        psbt_stream >> trusted.psbt;
        BOOST_REQUIRE(psbt_stream.empty());
        trusted.input_roles = {
            InputRole::USER_DD, InputRole::PROVIDER_DGB};
    }

    ProviderIdentityRecord identity;
    identity.identity_key =
        XOnlyPubKey{artifacts.provider_identity_key.GetPubKey()};
    identity.provider_id = GetPaymasterId(identity.identity_key);
    TaprootBuilder identity_builder;
    identity_builder.Finalize(identity.identity_key);
    identity.identity_script =
        GetScriptForDestination(identity_builder.GetOutput());
    identity.display_name = "Atomic quote provider";
    identity.created_at = now - 20;
    BOOST_REQUIRE_EQUAL(identity.provider_id, request.intent.provider_id);

    ProviderSettings settings;
    settings.enabled = true;
    settings.policy_hash = GetProviderPolicyHash(advertised);
    settings.updated_at = now - 10;

    ProviderBudgetLedger ledger;
    ledger.recipient_bucket_secret = uint256S("94");
    ledger.accounting_time_high_water = now - 10;
    const std::vector<unsigned char> canonical_netgroup{
        5, 0x13, 0x37, 0x42, 0x56, 0x68, 0x79, 0x8a, 0x9b, 0xac, 0xbd};
    const uint256 expected_netgroup_bucket =
        GetNetgroupBudgetBucket(ledger, canonical_netgroup);
    const uint256 capacity_request_hash{Hash(
        SerializePaymasterTestObject(capacity_request))};
    const uint256 request_key = GetProviderRequestSlotKey(
        identity.provider_id, request_id, session.session_id);
    BOOST_REQUIRE(!expected_netgroup_bucket.IsNull());
    BOOST_REQUIRE_EQUAL(capacity_request_hash,
                        artifacts.attempt.capacity_snapshot.request_hash);
    BOOST_REQUIRE_MESSAGE(
        ReserveProviderCapacityAdmission(
            ledger, safety, request_key, capacity_request_hash,
            expected_netgroup_bucket, request.intent.funding_model,
            /*requires_carrier=*/false, capacity_request.expires_at, now,
            error),
        error);

    BOOST_REQUIRE_EQUAL(response.quote.reserved_dgb_inputs.size(), 1U);
    const VerifiedDGBInput& provider_input =
        response.quote.reserved_dgb_inputs.front();
    const CTransaction provider_transaction{provider_input.creating_tx};
    BOOST_REQUIRE(provider_input.outpoint.n < provider_transaction.vout.size());
    ProviderPoolEntry pool_entry;
    pool_entry.outpoint = provider_input.outpoint;
    pool_entry.purpose = PoolPurpose::OPERATIONAL;
    pool_entry.asset = PoolAsset::DGB;
    pool_entry.state = PoolEntryState::RESERVED;
    pool_entry.script_pub_key =
        provider_transaction.vout[provider_input.outpoint.n].scriptPubKey;
    pool_entry.dgb_value = provider_input.value;
    pool_entry.confirmation_height = 1;
    pool_entry.reservation_id = request.intent.client_nonce;
    pool_entry.updated_at = now;

    ProviderAttempt attempt{artifacts.attempt};
    attempt.state = AttemptState::QUOTED;
    attempt.provider_netgroup_bucket = expected_netgroup_bucket;
    attempt.client_manifest = {};
    attempt.accepted_client_manifest_id.SetNull();
    attempt.client_manifest_accepted_at = 0;
    attempt.user_signed_psbt.clear();
    BOOST_REQUIRE_MESSAGE(
        BuildProviderAuthorizationManifest(
            request.intent, response.quote, trusted,
            GetProviderSafetyPolicyHash(safety), attempt.provider_manifest,
            error),
        error);

    HashWriter capacity_session_hasher =
        TaggedHash("DigiByte Paymaster Capacity Session v1");
    capacity_session_hasher << capacity_proof.provider_id
                            << capacity_proof.request_id
                            << capacity_proof.session_id;
    const uint256 capacity_session_key{capacity_session_hasher.GetSHA256()};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterIdentity(identity));
        BOOST_REQUIRE(batch.WritePaymasterPolicy(advertised));
        BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
        BOOST_REQUIRE(batch.WritePaymasterProviderSafetyPolicy(safety));
        BOOST_REQUIRE(batch.WritePaymasterProviderBudgetLedger(ledger));
        BOOST_REQUIRE(batch.WritePaymasterProviderPool({pool_entry}));
        BOOST_REQUIRE(batch.WritePaymasterCapacityNonce(
            capacity_request.client_nonce, capacity_request_hash));
        BOOST_REQUIRE(batch.WritePaymasterCapacitySession(
            capacity_session_key, capacity_request_hash));
        BOOST_REQUIRE(batch.WritePaymasterCapacityResponse(
            capacity_request_hash,
            SerializePaymasterTestObject(capacity_proof)));
    }

    const uint256 quote_request_hash{Hash(attempt.quote_request)};
    uint256 netgroup_bucket;
    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_preflight = database.m_records;

    database.FailWriteAt(0);
    BOOST_CHECK(store.CheckProviderQuoteAdmission(
        request, quote_request_hash, canonical_netgroup,
        /*requires_carrier=*/false, response.quote.network_fee, now,
        netgroup_bucket, error));
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_preflight);
    BOOST_CHECK_EQUAL(netgroup_bucket, expected_netgroup_bucket);

    database.FailCommit();
    BOOST_CHECK(store.CheckProviderQuoteAdmission(
        request, quote_request_hash, canonical_netgroup,
        /*requires_carrier=*/false, response.quote.network_fee, now,
        netgroup_bucket, error));
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_preflight);

    BOOST_CHECK(!store.CheckProviderQuoteAdmission(
        request, uint256S("95"), canonical_netgroup,
        /*requires_carrier=*/false, response.quote.network_fee, now,
        netgroup_bucket, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_CONTINUATION_MISMATCH");
    BOOST_CHECK(database.m_records == before_preflight);

    PaymasterQuoteRequest alternate_request{request};
    alternate_request.intent.offer_id = uint256S("96");
    const uint256 alternate_request_hash{
        Hash(SerializePaymasterTestObject(alternate_request))};
    BOOST_REQUIRE_NE(alternate_request_hash, quote_request_hash);
    BOOST_CHECK(store.CheckProviderQuoteAdmission(
        alternate_request, alternate_request_hash, canonical_netgroup,
        /*requires_carrier=*/false, response.quote.network_fee, now,
        netgroup_bucket, error));
    BOOST_CHECK(database.m_records == before_preflight);
    BOOST_CHECK(store.CheckProviderQuoteAdmission(
        request, quote_request_hash, canonical_netgroup,
        /*requires_carrier=*/false, response.quote.network_fee, now,
        netgroup_bucket, error));
    BOOST_CHECK(database.m_records == before_preflight);

    const auto check_uncommitted = [&] {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        ProviderBudgetLedger persisted_ledger;
        std::vector<ProviderPoolEntry> persisted_pool;
        ProviderAttempt persisted_attempt;
        BOOST_REQUIRE(batch.ReadPaymasterProviderBudgetLedger(
            persisted_ledger));
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(persisted_pool));
        const auto admission = std::find_if(
            persisted_ledger.capacity_admissions.begin(),
            persisted_ledger.capacity_admissions.end(),
            [&](const ProviderCapacityAdmission& candidate) {
                return candidate.request_key == request_key;
            });
        BOOST_REQUIRE(admission !=
                      persisted_ledger.capacity_admissions.end());
        BOOST_CHECK(admission->state == CapacityAdmissionState::RESERVED);
        BOOST_CHECK(admission->quote_request_hash.IsNull());
        BOOST_CHECK(admission->commit_key.IsNull());
        BOOST_CHECK(persisted_ledger.reservations.empty());
        BOOST_REQUIRE_EQUAL(persisted_pool.size(), 1U);
        BOOST_CHECK(persisted_pool.front().state == PoolEntryState::RESERVED);
        BOOST_CHECK_EQUAL(persisted_pool.front().reservation_id,
                          request.intent.client_nonce);
        BOOST_CHECK(!batch.ReadPaymasterAttempt(attempt.attempt_id,
                                                persisted_attempt));
    };

    const MockableData before_commit = database.m_records;
    ProviderAttempt poisoned_attempt{attempt};
    poisoned_attempt.capacity_proof_claim_candidate = {1, 2, 3};
    BOOST_CHECK(!store.CommitProviderQuote(
        poisoned_attempt, request.intent.genesis_hash, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_PROVIDER_QUOTE");
    BOOST_CHECK(database.m_records == before_commit);
    BOOST_CHECK(!store.CommitProviderQuote(
        attempt, uint256S("ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"),
        now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_WRONG_PROTOCOL_OR_CHAIN");
    BOOST_CHECK(database.m_records == before_commit);
    for (size_t failing_write = 0; failing_write < 7; ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!store.CommitProviderQuote(
            attempt, request.intent.genesis_hash, now, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before_commit);
        check_uncommitted();
    }
    if (fail_commit) {
        {
            PaymasterFinalCommitFailure failure{database};
            BOOST_CHECK(!store.CommitProviderQuote(
                attempt, request.intent.genesis_hash, now, error));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
            BOOST_REQUIRE(failure.Armed());
        }
        BOOST_REQUIRE(database.m_records.count(PaymasterCheckpointIntentKey()));
        BOOST_CHECK(WithoutPaymasterCheckpointIntent(database.m_records) == before_commit);
        check_uncommitted();
        BOOST_CHECK(!CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
        BOOST_CHECK(!store.CommitProviderQuote(
            attempt, request.intent.genesis_hash, now, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
        BOOST_CHECK(WithoutPaymasterCheckpointIntent(database.m_records) == before_commit);
        check_uncommitted();
        wallet::CWallet recovered_wallet{m_node.chain.get(), "quote-exact-intent-restart", DuplicateMockDatabase(database)};
        BOOST_REQUIRE(recovered_wallet.LoadWallet() == DBErrors::LOAD_OK);
        BOOST_REQUIRE(CheckPaymasterCheckpoint(recovered_wallet.GetDatabase(), error));
        PaymasterStore recovered_store{recovered_wallet};
        ProviderAttempt recovered_attempt;
        BOOST_REQUIRE(recovered_store.GetAttempt(attempt.attempt_id, recovered_attempt));
        BOOST_CHECK(recovered_attempt.state == AttemptState::QUOTED);
        BOOST_CHECK(recovered_attempt.signed_quote == attempt.signed_quote);
        ProviderBudgetLedger recovered_budget;
        std::vector<ProviderPoolEntry> recovered_pool;
        WalletBatch recovered_batch{recovered_wallet.GetDatabase()};
        BOOST_REQUIRE(recovered_batch.ReadPaymasterProviderBudgetLedger(recovered_budget));
        BOOST_REQUIRE_EQUAL(recovered_budget.reservations.size(), 1U);
        BOOST_CHECK(recovered_budget.reservations.front().state == BudgetReservationState::RESERVED);
        BOOST_REQUIRE(recovered_batch.ReadPaymasterProviderPool(recovered_pool));
        BOOST_REQUIRE_EQUAL(recovered_pool.size(), 1U);
        BOOST_CHECK(recovered_pool.front().reservation_id == attempt.commit_key);
        const auto recovered_image = GetMockableDatabase(recovered_wallet).m_records;
        BOOST_REQUIRE_MESSAGE(recovered_store.CommitProviderQuote(attempt, request.intent.genesis_hash, now, error), error);
        BOOST_CHECK(GetMockableDatabase(recovered_wallet).m_records == recovered_image);
        return;
    }

    BOOST_REQUIRE_MESSAGE(
        store.CommitProviderQuote(
            attempt, request.intent.genesis_hash, now, error),
        error);
    ProviderBudgetLedger committed_ledger;
    std::vector<ProviderPoolEntry> committed_pool;
    ProviderAttempt committed_attempt;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ReadPaymasterProviderBudgetLedger(
            committed_ledger));
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(committed_pool));
        BOOST_REQUIRE(batch.ReadPaymasterAttempt(attempt.attempt_id,
                                                 committed_attempt));
    }
    const auto committed_admission = std::find_if(
        committed_ledger.capacity_admissions.begin(),
        committed_ledger.capacity_admissions.end(),
        [&](const ProviderCapacityAdmission& candidate) {
            return candidate.request_key == request_key;
        });
    BOOST_REQUIRE(committed_admission !=
                  committed_ledger.capacity_admissions.end());
    BOOST_CHECK(committed_admission->state ==
                CapacityAdmissionState::PROMOTED);
    BOOST_CHECK_EQUAL(committed_admission->quote_request_hash,
                      quote_request_hash);
    BOOST_CHECK_EQUAL(committed_admission->commit_key, attempt.commit_key);
    BOOST_REQUIRE_EQUAL(committed_ledger.reservations.size(), 1U);
    BOOST_CHECK_EQUAL(committed_ledger.reservations.front().commit_key,
                      attempt.commit_key);
    BOOST_CHECK(committed_ledger.reservations.front().state ==
                BudgetReservationState::RESERVED);
    BOOST_REQUIRE_EQUAL(committed_pool.size(), 1U);
    BOOST_CHECK_EQUAL(committed_pool.front().reservation_id,
                      attempt.commit_key);
    BOOST_CHECK_EQUAL(committed_attempt.commit_key, attempt.commit_key);

    const MockableData before_exact_replay = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(store.CommitProviderQuote(
        attempt, request.intent.genesis_hash, now, error));
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_exact_replay);

    auto restarted_database = DuplicateMockDatabase(m_wallet.GetDatabase());
    wallet::CWallet restarted_wallet{m_node.chain.get(), "quote-atomic-restart",
                                     std::move(restarted_database)};
    PaymasterStore restarted_store{restarted_wallet};
    auto& restarted_mock = GetMockableDatabase(restarted_wallet);
    const MockableData before_conflict = restarted_mock.m_records;
    BOOST_CHECK(!restarted_store.CheckProviderQuoteAdmission(
        alternate_request, alternate_request_hash, canonical_netgroup,
        /*requires_carrier=*/false, response.quote.network_fee, now,
        netgroup_bucket, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_ADMISSION_CONFLICT");
    BOOST_CHECK(restarted_mock.m_records == before_conflict);
}

BOOST_AUTO_TEST_CASE(provider_quote_preflight_is_read_only_and_commit_is_atomic)
{
    CheckProviderQuoteCommit(*this, false);
}

BOOST_AUTO_TEST_CASE(provider_quote_failed_commit_requires_checkpoint_review)
{
    CheckProviderQuoteCommit(*this, true);
}

BOOST_AUTO_TEST_CASE(send_preferred_public_offer_is_an_explicit_pair)
{
    JSONRPCRequest request;
    const auto set_options = [&](const UniValue& value) {
        request.params = UniValue{UniValue::VARR};
        for (int i = 0; i < 6; ++i) request.params.push_back(UniValue{});
        request.params.push_back(value);
    };
    UniValue options{UniValue::VOBJ};
    options.pushKV("fee_mode", "paymaster");
    options.pushKV("request_id", "550e8400-e29b-41d4-a716-446655440048");
    options.pushKV("maximum_paymaster_fee_cents", 100);
    options.pushKV("preferred_provider_id", std::string(64, 'a'));
    set_options(options);
    BOOST_CHECK_THROW(ParsePaymasterSendOptions(request.params[6]), UniValue);
    options.pushKV("preferred_offer_id", std::string(64, 'b'));
    set_options(options);
    auto parsed = ParsePaymasterSendOptions(request.params[6]);
    BOOST_CHECK_EQUAL(parsed.send_options.find_value("preferred_provider_id").get_str(), std::string(64, 'a'));
    BOOST_CHECK_EQUAL(parsed.send_options.find_value("preferred_offer_id").get_str(), std::string(64, 'b'));
    options.pushKV("preferred_offer_id", std::string(64, '0'));
    set_options(options);
    BOOST_CHECK_THROW(ParsePaymasterSendOptions(request.params[6]), UniValue);
    options.pushKV("preferred_offer_id", std::string(64, 'b'));
    options.pushKV("fee_mode", "dgb");
    set_options(options);
    BOOST_CHECK_THROW(ParsePaymasterSendOptions(request.params[6]), UniValue);
}

BOOST_AUTO_TEST_CASE(unavailable_unsigned_provider_observation_is_idempotent)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440047";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                                             session, error) == CreatePaymasterSessionResult::CREATED);
    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("471");
    attempt.provider_id = uint256S("472");
    attempt.created_at = attempt.updated_at = 101;
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::AddAttempt(store, request_id, attempt, error));
    attempt.session_id = session.session_id;
    attempt.state = AttemptState::REJECTED;
    attempt.updated_at = 102;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(attempt));
    }
    BOOST_REQUIRE(store.RecordProviderOutcome(attempt.attempt_id, ReliabilityOutcome::AVAILABILITY_TIMEOUT, 103, std::nullopt, error));
    BOOST_REQUIRE(store.RecordProviderOutcome(attempt.attempt_id, ReliabilityOutcome::AVAILABILITY_TIMEOUT, 104, std::nullopt, error));
    PaymasterReliabilityRecord record;
    BOOST_REQUIRE(store.GetProviderReliability(attempt.provider_id, record));
    BOOST_CHECK_EQUAL(SummarizeReliability(record, 104).availability_timeouts, 1U);
    BOOST_CHECK_EQUAL(SummarizeReliability(record, 104).provider_failures, 0U);
    // A prior measured EWMA can outlive its daily buckets. This completion
    // has no exchange timing sample and must preserve that estimate.
    record.latency_ewma_ms = 64;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterReliability(record));
    }
    attempt.state = AttemptState::MEMPOOL;
    attempt.updated_at = 105;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(attempt));
    }
    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_success = database.m_records;
    for (size_t fail_at : {0U, 1U}) {
        database.FailWriteAt(fail_at);
        BOOST_CHECK(!store.RecordProviderOutcome(attempt.attempt_id, ReliabilityOutcome::SUCCESS, 105, std::nullopt, error));
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before_success);
    }
    database.FailCommit();
    BOOST_CHECK(!store.RecordProviderOutcome(attempt.attempt_id, ReliabilityOutcome::SUCCESS, 105, std::nullopt, error));
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_success);
    BOOST_REQUIRE(store.RecordProviderOutcome(attempt.attempt_id, ReliabilityOutcome::SUCCESS, 105, std::nullopt, error));
    BOOST_REQUIRE(store.RecordProviderOutcome(attempt.attempt_id, ReliabilityOutcome::SUCCESS, 106, std::nullopt, error));
    BOOST_REQUIRE(store.GetProviderReliability(attempt.provider_id, record));
    BOOST_CHECK_EQUAL(SummarizeReliability(record, 106).availability_timeouts, 0U);
    BOOST_CHECK_EQUAL(SummarizeReliability(record, 106).successful_attempts, 1U);
    BOOST_CHECK_EQUAL(record.latency_ewma_ms, 64);
}

BOOST_AUTO_TEST_CASE(provider_outcome_is_recorded_once_without_payment_details)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440006";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                                            session, error) == CreatePaymasterSessionResult::CREATED);
    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("41");
    attempt.provider_id = uint256S("42");
    attempt.created_at = attempt.updated_at = 101;
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::AddAttempt(store, request_id, attempt, error));
    attempt.session_id = session.session_id;
    attempt.state = AttemptState::REJECTED;
    attempt.updated_at = 102;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(attempt));
    }
    BOOST_REQUIRE(store.RecordProviderOutcome(attempt.attempt_id,
                                              ReliabilityOutcome::PROVIDER_FAILURE,
                                              103, std::nullopt, error));
    BOOST_CHECK(store.RecordProviderOutcome(attempt.attempt_id,
                                            ReliabilityOutcome::PROVIDER_FAILURE,
                                            104, std::nullopt, error));
    BOOST_CHECK(!store.RecordProviderOutcome(attempt.attempt_id,
                                             ReliabilityOutcome::NEUTRAL_FAILURE,
                                             104, std::nullopt, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_OUTCOME_ALREADY_RECORDED");
    PaymasterReliabilityRecord record;
    BOOST_REQUIRE(store.GetProviderReliability(attempt.provider_id, record));
    const ReliabilitySummary summary = SummarizeReliability(record, 105);
    BOOST_CHECK_EQUAL(summary.provider_failures, 1U);
    BOOST_REQUIRE(store.ClearProviderReliability(attempt.provider_id, error));
    BOOST_CHECK(!store.GetProviderReliability(attempt.provider_id, record));
    BOOST_CHECK(store.RecordProviderOutcome(attempt.attempt_id,
                                            ReliabilityOutcome::PROVIDER_FAILURE,
                                            106, std::nullopt, error));
    BOOST_CHECK(!store.GetProviderReliability(attempt.provider_id, record));

    PaymasterOutcomeMarker outdated_outcome;
    outdated_outcome.version = 0;
    outdated_outcome.attempt_id = attempt.attempt_id;
    outdated_outcome.provider_id = attempt.provider_id;
    outdated_outcome.outcome = ReliabilityOutcome::PROVIDER_FAILURE;
    outdated_outcome.observed_at = 103;
    {
        auto batch = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(batch->Write(
            std::make_pair(DBKeys::PAYMASTER_OUTCOME, attempt.attempt_id),
            outdated_outcome));
    }
    const auto before_outdated_outcome =
        GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!store.RecordProviderOutcome(
        attempt.attempt_id, ReliabilityOutcome::PROVIDER_FAILURE, 107, std::nullopt, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=PaymasterOutcomeMarker found=0 expected=1");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records ==
                before_outdated_outcome);

    PaymasterReliabilityRecord outdated_reliability;
    outdated_reliability.version = 0;
    outdated_reliability.provider_id = attempt.provider_id;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ErasePaymasterOutcomeMarker(attempt.attempt_id));
    }
    {
        auto raw_batch = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(raw_batch->Write(
            std::make_pair(DBKeys::PAYMASTER_RELIABILITY,
                           attempt.provider_id),
            outdated_reliability));
    }
    const auto before_outdated_reliability =
        GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!store.RecordProviderOutcome(
        attempt.attempt_id, ReliabilityOutcome::PROVIDER_FAILURE, 108, std::nullopt, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=PaymasterReliabilityRecord found=0 expected=1");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records ==
                before_outdated_reliability);
    BOOST_CHECK(!store.ClearProviderReliability(attempt.provider_id, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=PaymasterReliabilityRecord found=0 expected=1");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records ==
                before_outdated_reliability);
}

BOOST_AUTO_TEST_CASE(provider_reputation_rpc_preserves_missing_and_unreadable_history)
{
    PaymasterStore store{m_wallet};
    const PaymasterId provider_id{uint256S("7d01")};
    PaymasterReliabilityRecord record;
    std::string error;
    WalletContext context;
    context.wallets.emplace_back(&m_wallet, [](wallet::CWallet*) {});
    JSONRPCRequest request;
    request.context = &context;
    request.params = UniValue{UniValue::VARR};
    request.params.push_back(provider_id.GetHex());

    BOOST_CHECK(store.GetProviderReliabilityWithStatus(provider_id, record, error) ==
                DatabaseReadStatus::NOT_FOUND);
    BOOST_CHECK(error.empty());
    BOOST_CHECK(getpaymasterreputation().HandleRequest(request).empty());
    BOOST_CHECK_EQUAL(clearpaymasterreputation().HandleRequest(request)
                          .find_value("cleared").getInt<int64_t>(), 0);

    record.provider_id = provider_id;
    record.last_observation_at = 100;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterReliability(record));
    }
    BOOST_CHECK(store.GetProviderReliabilityWithStatus(provider_id, record, error) ==
                DatabaseReadStatus::FOUND);
    BOOST_CHECK_EQUAL(getpaymasterreputation().HandleRequest(request).size(), 1U);
    BOOST_CHECK(!getpaymasterreputation().HandleRequest(request)[0].exists("latency_ewma_ms"));
    record.latency_ewma_ms = 64;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterReliability(record));
    }
    BOOST_CHECK_EQUAL(getpaymasterreputation().HandleRequest(request)[0]
        .find_value("latency_ewma_ms").getInt<int64_t>(), 64);

    auto& database = GetMockableDatabase(m_wallet);
    const auto check_failure = [&](DatabaseReadStatus expected) {
        const auto before = database.m_records;
        BOOST_CHECK(store.GetProviderReliabilityWithStatus(provider_id, record, error) == expected);
        BOOST_CHECK(!error.empty());
        BOOST_CHECK(!store.GetProviderReliability(provider_id, record));
        for (const bool selected_provider : {true, false}) {
            JSONRPCRequest lookup{request};
            if (!selected_provider) lookup.params = UniValue{UniValue::VARR};
            const auto is_wallet_error = [](const UniValue& failure) {
                return failure.find_value("code").getInt<int>() == RPC_WALLET_ERROR;
            };
            BOOST_CHECK_EXCEPTION(getpaymasterreputation().HandleRequest(lookup), UniValue, is_wallet_error);
            BOOST_CHECK_EXCEPTION(clearpaymasterreputation().HandleRequest(lookup), UniValue, is_wallet_error);
        }
        BOOST_CHECK(database.m_records == before);
    };

    database.m_pass = false;
    check_failure(DatabaseReadStatus::READ_ERROR);
    database.m_pass = true;

    record = {};
    record.provider_id = provider_id;
    record.version = 0;
    {
        auto raw = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_RELIABILITY, provider_id), record));
    }
    check_failure(DatabaseReadStatus::UNSUPPORTED_VERSION);
    record.version = PaymasterReliabilityRecord::CURRENT_VERSION;
    record.last_observation_at = -1;
    {
        auto raw = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_RELIABILITY, provider_id), record));
    }
    check_failure(DatabaseReadStatus::READ_ERROR);
    record.last_observation_at = 100;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterReliability(record));
    }

    PaymasterProviderBlock block;
    block.provider_id = provider_id;
    block.evidence_id = uint256S("7d02");
    block.blocked_at = 101;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterProviderBlock(block));
    }
    BOOST_CHECK_EQUAL(clearpaymasterreputation().HandleRequest(request)
                          .find_value("cleared").getInt<int64_t>(), 1);
    BOOST_CHECK(store.GetProviderReliabilityWithStatus(provider_id, record, error) ==
                DatabaseReadStatus::FOUND);
    BOOST_CHECK_EQUAL(record.cooldown_until, std::numeric_limits<int64_t>::max());
    BOOST_CHECK(!EnsureProviderNotEquivocationBlocked(store, provider_id, error));

    block.version = 0;
    {
        auto raw = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(raw->Write(std::make_pair(DBKeys::PAYMASTER_PROVIDER_BLOCK, provider_id), block));
    }
    check_failure(DatabaseReadStatus::READ_ERROR);
    BOOST_CHECK(!EnsureProviderNotEquivocationBlocked(store, provider_id, error));
}

BOOST_AUTO_TEST_CASE(provider_block_lookup_is_tristate_and_rpc_gate_fails_closed)
{
    PaymasterStore store{m_wallet};
    const PaymasterId provider_id{uint256S("7e01")};
    PaymasterProviderBlock block;
    std::string error;

    BOOST_CHECK(store.GetProviderBlock(provider_id, block, error) ==
                DatabaseReadStatus::NOT_FOUND);
    BOOST_CHECK(error.empty());
    BOOST_CHECK(EnsureProviderNotEquivocationBlocked(store, provider_id,
                                                     error));
    BOOST_CHECK(error.empty());

    block.provider_id = provider_id;
    block.evidence_id = uint256S("7e02");
    block.kind = EquivocationKind::CAPACITY;
    block.blocked_at = 100;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterProviderBlock(block, false));
    }

    PaymasterProviderBlock persisted;
    BOOST_CHECK(store.GetProviderBlock(provider_id, persisted, error) ==
                DatabaseReadStatus::FOUND);
    BOOST_CHECK(error.empty());
    BOOST_CHECK(!EnsureProviderNotEquivocationBlocked(store, provider_id,
                                                      error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_EQUIVOCATION_BLOCKED");

    auto& database = GetMockableDatabase(m_wallet);
    database.m_pass = false;
    BOOST_CHECK(store.GetProviderBlock(provider_id, persisted, error) ==
                DatabaseReadStatus::READ_ERROR);
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_BLOCK_DATABASE_READ");
    BOOST_CHECK(!EnsureProviderNotEquivocationBlocked(store, provider_id,
                                                      error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_BLOCK_DATABASE_READ");
    database.m_pass = true;

    DataStream block_key_stream;
    block_key_stream << std::make_pair(DBKeys::PAYMASTER_PROVIDER_BLOCK,
                                       provider_id);
    const SerializeData block_key{block_key_stream.begin(),
                                  block_key_stream.end()};
    auto stored_block = database.m_records.find(block_key);
    BOOST_REQUIRE(stored_block != database.m_records.end());

    PaymasterProviderBlock invalid_block = block;
    invalid_block.blocked_at = 0;
    CDataStream invalid_block_stream{SER_DISK, CLIENT_VERSION};
    invalid_block_stream << invalid_block;
    stored_block->second = SerializeData{invalid_block_stream.begin(),
                                         invalid_block_stream.end()};
    BOOST_CHECK(store.GetProviderBlock(provider_id, persisted, error) ==
                DatabaseReadStatus::READ_ERROR);
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_BLOCK_DATABASE_READ");
    BOOST_CHECK(!EnsureProviderNotEquivocationBlocked(store, provider_id,
                                                      error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_BLOCK_DATABASE_READ");

    stored_block->second = SerializeData{std::byte{0xff}};

    BOOST_CHECK(store.GetProviderBlock(provider_id, persisted, error) ==
                DatabaseReadStatus::READ_ERROR);
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_BLOCK_DATABASE_READ");
    BOOST_CHECK(!EnsureProviderNotEquivocationBlocked(store, provider_id,
                                                      error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_BLOCK_DATABASE_READ");
}

BOOST_AUTO_TEST_CASE(pending_equivocation_stage_is_durable_idempotent_and_fail_closed)
{
    PaymasterStore store{m_wallet};
    const PaymasterId provider_id{uint256S("7f01")};
    const PaymasterEquivocationEvidence evidence =
        MakeTestEquivocationEvidence(
            provider_id, EquivocationKind::CAPACITY, uint256S("7f02"),
            {1, 2, 3}, {4, 5, 6}, 100);
    BOOST_REQUIRE(ValidateEquivocationEvidence(evidence));

    std::string error;
    PaymasterEquivocationEvidence pending;
    BOOST_CHECK(store.GetPendingEquivocation(provider_id, pending, error) ==
                DatabaseReadStatus::NOT_FOUND);
    BOOST_CHECK(error.empty());

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData initial_state = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.StagePendingEquivocation(evidence, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == initial_state);
    BOOST_CHECK(store.GetPendingEquivocation(provider_id, pending, error) ==
                DatabaseReadStatus::NOT_FOUND);

    database.FailCommit();
    BOOST_CHECK(!store.StagePendingEquivocation(evidence, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == initial_state);

    BOOST_REQUIRE_MESSAGE(store.StagePendingEquivocation(evidence, error),
                          error);
    BOOST_REQUIRE(store.GetPendingEquivocation(provider_id, pending, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(pending.evidence_id == evidence.evidence_id);
    BOOST_CHECK(pending.provider_id == evidence.provider_id);
    BOOST_CHECK(!EnsureProviderNotEquivocationBlocked(store, provider_id,
                                                      error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_EQUIVOCATION_PENDING");
    const MockableData staged_state = database.m_records;

    BOOST_REQUIRE_MESSAGE(store.StagePendingEquivocation(evidence, error),
                          error);
    BOOST_CHECK(database.m_records == staged_state);

    PaymasterEquivocationEvidence conflicting = MakeTestEquivocationEvidence(
        provider_id, EquivocationKind::QUOTE, uint256S("7f03"),
        {7, 8, 9}, {10, 11, 12}, 101);
    BOOST_REQUIRE(ValidateEquivocationEvidence(conflicting));
    BOOST_CHECK(!store.StagePendingEquivocation(conflicting, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PENDING_EQUIVOCATION_CONFLICT");
    BOOST_CHECK(database.m_records == staged_state);
    BOOST_REQUIRE(store.GetPendingEquivocation(provider_id, pending, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(pending.evidence_id == evidence.evidence_id);

    database.m_pass = false;
    BOOST_CHECK(store.GetPendingEquivocation(provider_id, pending, error) ==
                DatabaseReadStatus::READ_ERROR);
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_PENDING_EQUIVOCATION_DATABASE_READ");
    database.m_pass = true;

    PaymasterEquivocationEvidence invalid = evidence;
    invalid.provider_id.SetNull();
    BOOST_CHECK(!store.StagePendingEquivocation(invalid, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_EQUIVOCATION_EVIDENCE");
    BOOST_CHECK(database.m_records == staged_state);
}

BOOST_AUTO_TEST_CASE(pending_equivocation_promotion_is_atomic_and_restart_recoverable)
{
    PaymasterStore store{m_wallet};
    const PaymasterId provider_id{uint256S("7f11")};
    const PaymasterEquivocationEvidence evidence =
        MakeTestEquivocationEvidence(
            provider_id, EquivocationKind::QUOTE, uint256S("7f12"),
            {13, 14, 15}, {16, 17, 18}, 110);
    std::string error;
    BOOST_REQUIRE_MESSAGE(store.StagePendingEquivocation(evidence, error),
                          error);

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData staged_state = database.m_records;
    for (size_t failing_write = 0; failing_write < 2; ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!store.PromotePendingEquivocation(provider_id, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == staged_state);
        PaymasterEquivocationEvidence pending;
        BOOST_CHECK(store.GetPendingEquivocation(provider_id, pending, error) ==
                    DatabaseReadStatus::FOUND);
        PaymasterEquivocationEvidence absent_evidence;
        BOOST_CHECK(!store.GetEquivocationEvidence(evidence.evidence_id,
                                                   absent_evidence));
        PaymasterProviderBlock absent;
        BOOST_CHECK(store.GetProviderBlock(provider_id, absent, error) ==
                    DatabaseReadStatus::NOT_FOUND);
    }

    database.FailCommit();
    BOOST_CHECK(!store.PromotePendingEquivocation(provider_id, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == staged_state);

    auto restarted_database = DuplicateMockDatabase(m_wallet.GetDatabase());
    wallet::CWallet restarted_wallet{
        m_node.chain.get(), "pending-equivocation-restart",
        std::move(restarted_database)};
    BOOST_REQUIRE(restarted_wallet.LoadWallet() == DBErrors::LOAD_OK);
    PaymasterStore restarted_store{restarted_wallet};
    PaymasterEquivocationEvidence restarted_pending;
    BOOST_REQUIRE(restarted_store.GetPendingEquivocation(
                      provider_id, restarted_pending, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(restarted_pending.evidence_id == evidence.evidence_id);

    BOOST_REQUIRE_MESSAGE(restarted_store.PromotePendingEquivocations(error),
                          error);
    BOOST_CHECK(restarted_store.GetPendingEquivocation(
                    provider_id, restarted_pending, error) ==
                DatabaseReadStatus::NOT_FOUND);
    PaymasterEquivocationEvidence persisted;
    BOOST_REQUIRE(restarted_store.GetEquivocationEvidence(
        evidence.evidence_id, persisted));
    BOOST_CHECK(persisted.provider_id == provider_id);
    PaymasterProviderBlock block;
    BOOST_REQUIRE(restarted_store.GetProviderBlock(provider_id, block, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(block.evidence_id == evidence.evidence_id);
    BOOST_CHECK(block.kind == evidence.kind);

    // Re-staging the same verified claim after final promotion is safe. The
    // second phase recognizes both final records and atomically erases only
    // the redundant pending marker.
    BOOST_REQUIRE_MESSAGE(
        restarted_store.StagePendingEquivocation(evidence, error), error);
    BOOST_REQUIRE(restarted_store.GetPendingEquivocation(
                      provider_id, restarted_pending, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_REQUIRE_MESSAGE(
        restarted_store.PromotePendingEquivocation(provider_id, error), error);
    BOOST_CHECK(restarted_store.GetPendingEquivocation(
                    provider_id, restarted_pending, error) ==
                DatabaseReadStatus::NOT_FOUND);
    PaymasterProviderBlock idempotent_block;
    BOOST_REQUIRE(restarted_store.GetProviderBlock(
                      provider_id, idempotent_block, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(idempotent_block.evidence_id == block.evidence_id);
    BOOST_CHECK_EQUAL(idempotent_block.blocked_at, block.blocked_at);

    const PaymasterId second_provider{uint256S("7f13")};
    const PaymasterEquivocationEvidence second =
        MakeTestEquivocationEvidence(
            second_provider, EquivocationKind::CAPACITY, uint256S("7f14"),
            {19, 20, 21}, {22, 23, 24}, 111);
    BOOST_REQUIRE_MESSAGE(
        restarted_store.StagePendingEquivocation(evidence, error), error);
    BOOST_REQUIRE_MESSAGE(
        restarted_store.StagePendingEquivocation(second, error), error);
    BOOST_REQUIRE_MESSAGE(restarted_store.PromotePendingEquivocations(error),
                          error);
    BOOST_CHECK(restarted_store.GetPendingEquivocation(
                    provider_id, restarted_pending, error) ==
                DatabaseReadStatus::NOT_FOUND);
    BOOST_CHECK(restarted_store.GetPendingEquivocation(
                    second_provider, restarted_pending, error) ==
                DatabaseReadStatus::NOT_FOUND);
    BOOST_REQUIRE(restarted_store.GetProviderBlock(
                      second_provider, block, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(block.evidence_id == second.evidence_id);
}

BOOST_AUTO_TEST_CASE(pending_equivocation_key_value_mismatch_is_read_error)
{
    PaymasterStore store{m_wallet};
    const PaymasterId value_provider{uint256S("7f21")};
    const PaymasterId key_provider{uint256S("7f22")};
    const PaymasterEquivocationEvidence evidence =
        MakeTestEquivocationEvidence(
            value_provider, EquivocationKind::CAPACITY, uint256S("7f23"),
            {25, 26, 27}, {28, 29, 30}, 120);
    BOOST_REQUIRE(ValidateEquivocationEvidence(evidence));

    DataStream key_stream;
    key_stream << std::make_pair(DBKeys::PAYMASTER_EQUIVOCATION_PENDING,
                                 key_provider);
    CDataStream value_stream{SER_DISK, CLIENT_VERSION};
    value_stream << evidence;
    auto& database = GetMockableDatabase(m_wallet);
    database.m_records.emplace(
        SerializeData{key_stream.begin(), key_stream.end()},
        SerializeData{value_stream.begin(), value_stream.end()});

    std::string error;
    PaymasterEquivocationEvidence pending;
    BOOST_CHECK(store.GetPendingEquivocation(key_provider, pending, error) ==
                DatabaseReadStatus::READ_ERROR);
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_PENDING_EQUIVOCATION_DATABASE_READ");
    BOOST_CHECK(!store.PromotePendingEquivocations(error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_PENDING_EQUIVOCATION_DATABASE_READ");
}

BOOST_AUTO_TEST_CASE(pending_capacity_pair_is_bound_and_phase_two_failure_is_fail_closed)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440204";
    BOOST_REQUIRE(store.CreateOrJoinSession(
                      request_id, uint256S("8001"), FeeMode::PAYMASTER, 100,
                      session, error) ==
                  CreatePaymasterSessionResult::CREATED);

    CKey provider_key;
    CKey recipient_key;
    provider_key.MakeNewKey(true);
    recipient_key.MakeNewKey(true);
    const XOnlyPubKey provider_identity{provider_key.GetPubKey()};
    const PaymasterId provider_id = GetPaymasterId(provider_identity);
    TaprootBuilder recipient_builder;
    recipient_builder.Finalize(XOnlyPubKey{recipient_key.GetPubKey()});

    PaymentIntent intent;
    intent.genesis_hash = uint256S("8002");
    intent.provider_id = provider_id;
    intent.request_id = request_id;
    intent.session_id = session.session_id;
    intent.client_nonce = uint256S("8003");
    intent.canonical_request_hash = session.canonical_request_hash;
    intent.requested_fee_mode = session.fee_mode_requested;
    intent.user_dd_inputs = {COutPoint{uint256S("8004"), 0}};
    intent.recipient_script =
        GetScriptForDestination(recipient_builder.GetOutput());
    intent.recipient_amount = DDCents{100};
    intent.offer_id = uint256S("8005");
    intent.funding_model = FundingModel::SPONSORED;
    intent.sponsorship_scope = SponsorshipScope::PUBLIC;
    intent.policy_hash = uint256S("8006");
    intent.expires_at = 150;

    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("8007");
    attempt.provider_id = provider_id;
    attempt.provider_identity_key = provider_identity;
    attempt.client_nonce = intent.client_nonce;
    attempt.unsigned_intent = SerializePaymasterTestObject(intent);
    attempt.created_at = attempt.updated_at = 100;
    BOOST_REQUIRE_MESSAGE(
        store.PreparePaymentIntent(request_id, attempt, 100, error), error);

    PaymasterCapacityRequest request;
    request.genesis_hash = intent.genesis_hash;
    request.provider_id = provider_id;
    request.request_id = request_id;
    request.session_id = session.session_id;
    request.client_nonce = intent.client_nonce;
    request.funding_model = intent.funding_model;
    request.requires_carrier = false;
    request.created_at = 101;
    request.expires_at = 145;
    const std::vector<unsigned char> request_bytes =
        SerializePaymasterTestObject(request);
    BOOST_REQUIRE_MESSAGE(
        store.PrepareCapacityRequest(request_id, attempt.attempt_id,
                                     request_bytes, 101, error),
        error);

    CMutableTransaction capacity_funding;
    capacity_funding.vin.emplace_back(COutPoint{uint256S("8008"), 0});
    capacity_funding.vout.emplace_back(1000, CScript{} << OP_TRUE);
    const auto make_proof = [&](const PaymasterCapacityRequest& binding,
                                const uint256& snapshot_id,
                                int64_t created_at,
                                int64_t expires_at) {
        PaymasterCapacityProof proof;
        proof.genesis_hash = binding.genesis_hash;
        proof.provider_id = binding.provider_id;
        proof.request_id = binding.request_id;
        proof.session_id = binding.session_id;
        proof.client_nonce = binding.client_nonce;
        proof.funding_model = binding.funding_model;
        proof.requires_carrier = binding.requires_carrier;
        proof.snapshot_id = snapshot_id;
        proof.created_at = created_at;
        proof.expires_at = expires_at;
        CapacityDGBInput dgb;
        dgb.input.outpoint =
            COutPoint{CTransaction{capacity_funding}.GetHash(), 0};
        dgb.input.creating_tx = capacity_funding;
        dgb.input.value = DGBSatoshis{1000};
        dgb.control_proof.reference_block = uint256S("8009");
        dgb.control_proof.expires_at = expires_at;
        dgb.control_proof.signature.assign(64, 2);
        PaymasterLiquiditySlot slot;
        slot.dgb_inputs = {dgb};
        proof.liquidity_slots = {slot};
        proof.identity_signature.resize(64);
        BOOST_CHECK(provider_key.SignSchnorr(
            GetCapacityProofSignatureHash(proof), proof.identity_signature,
            nullptr, uint256{}));
        return SerializePaymasterTestObject(proof);
    };

    const std::vector<unsigned char> first_proof =
        make_proof(request, uint256S("800a"), 102, 140);
    const std::vector<unsigned char> second_proof =
        make_proof(request, uint256S("800b"), 103, 139);
    PaymasterCapacityRequest wrong_request = request;
    wrong_request.client_nonce = uint256S("800c");
    const std::vector<unsigned char> wrong_binding_proof =
        make_proof(wrong_request, uint256S("800d"), 103, 139);

    BOOST_CHECK(!store.RecordPendingCapacityEquivocation(
        attempt.attempt_id, first_proof, wrong_binding_proof, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION");
    BOOST_CHECK(!store.RecordPendingCapacityEquivocation(
        attempt.attempt_id, {1, 2, 3}, second_proof, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION");
    PaymasterEquivocationEvidence pending;
    BOOST_CHECK(store.GetPendingEquivocation(provider_id, pending, error) ==
                DatabaseReadStatus::NOT_FOUND);
    PaymasterProviderBlock absent;
    BOOST_CHECK(store.GetProviderBlock(provider_id, absent, error) ==
                DatabaseReadStatus::NOT_FOUND);

    ProviderAttempt persisted_attempt;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, persisted_attempt));
    const ProviderAttempt valid_attempt = persisted_attempt;
    CKey other_provider_key;
    other_provider_key.MakeNewKey(true);
    persisted_attempt.provider_identity_key =
        XOnlyPubKey{other_provider_key.GetPubKey()};
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(persisted_attempt));
    }
    BOOST_CHECK(!store.RecordPendingCapacityEquivocation(
        attempt.attempt_id, first_proof, second_proof, 104, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_PERSISTED_CAPACITY_REQUEST_CORRUPT");
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(valid_attempt));
    }

    ProviderAttempt corrupt_request_attempt{valid_attempt};
    corrupt_request_attempt.capacity_request = {1, 2, 3};
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(corrupt_request_attempt));
    }
    bool equivocation{false};
    BOOST_CHECK(!store.StageCapacityProofClaimCandidate(
        attempt.attempt_id, first_proof, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_PERSISTED_CAPACITY_REQUEST_CORRUPT");
    BOOST_CHECK(!store.RecordPendingCapacityEquivocation(
        attempt.attempt_id, first_proof, second_proof, 104, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_PERSISTED_CAPACITY_REQUEST_CORRUPT");
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(valid_attempt));
    }

    PaymasterCapacityProof decoded_first_proof;
    CDataStream first_proof_stream{first_proof, SER_NETWORK,
                                   ::PROTOCOL_VERSION};
    first_proof_stream >> decoded_first_proof;
    BOOST_REQUIRE(first_proof_stream.empty());
    ValidatedCapacitySnapshot first_snapshot;
    first_snapshot.snapshot_id = decoded_first_proof.snapshot_id;
    first_snapshot.resource_commitment =
        GetCapacityResourceCommitment(decoded_first_proof);
    first_snapshot.session_id = session.session_id;
    first_snapshot.attempt_id = attempt.attempt_id;
    first_snapshot.provider_id = provider_id;
    first_snapshot.client_nonce = request.client_nonce;
    first_snapshot.request_hash = Hash(request_bytes);
    first_snapshot.capacity_proof = first_proof;
    first_snapshot.created_at = decoded_first_proof.created_at;
    first_snapshot.expires_at = decoded_first_proof.expires_at;
    first_snapshot.validated_at = 104;
    first_snapshot.funding_model = decoded_first_proof.funding_model;
    first_snapshot.requires_carrier = decoded_first_proof.requires_carrier;

    BOOST_CHECK(!store.CommitValidatedCapacitySnapshot(
        request_id, attempt.attempt_id, first_snapshot, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_CLAIM_CANDIDATE_MISSING");

    ProviderAttempt corrupt_candidate_attempt{valid_attempt};
    corrupt_candidate_attempt.capacity_proof_claim_candidate = {1, 2, 3};
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(corrupt_candidate_attempt));
    }
    BOOST_CHECK(!store.CommitValidatedCapacitySnapshot(
        request_id, attempt.attempt_id, first_snapshot, 104, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_CAPACITY_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!store.StageCapacityProofClaimCandidate(
        attempt.attempt_id, {4, 5, 6}, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_CAPACITY_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!equivocation);

    ProviderAttempt differently_bound_candidate_attempt{valid_attempt};
    differently_bound_candidate_attempt.capacity_proof_claim_candidate =
        wrong_binding_proof;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(
            WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(
                differently_bound_candidate_attempt));
    }
    BOOST_CHECK(!store.CommitValidatedCapacitySnapshot(
        request_id, attempt.attempt_id, first_snapshot, 104, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_CAPACITY_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!store.StageCapacityProofClaimCandidate(
        attempt.attempt_id, {4, 5, 6}, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_CAPACITY_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!equivocation);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(valid_attempt));
    }

    auto& database = GetMockableDatabase(m_wallet);
    DataStream attempt_key_stream;
    attempt_key_stream << std::make_pair(DBKeys::PAYMASTER_ATTEMPT, attempt.attempt_id);
    const SerializeData attempt_key{attempt_key_stream.begin(),
                                    attempt_key_stream.end()};
    ProviderAttempt outdated_attempt{valid_attempt};
    outdated_attempt.version = ProviderAttempt::CURRENT_VERSION - 1;
    CDataStream version14_value{SER_DISK, CLIENT_VERSION};
    version14_value << outdated_attempt;
    SerializeData shortened_version14{version14_value.begin(),
                                      version14_value.end()};
    BOOST_REQUIRE(outdated_attempt.capacity_proof_claim_candidate.empty());
    BOOST_REQUIRE(outdated_attempt.quote_response_claim_candidate.empty());
    BOOST_REQUIRE_GE(shortened_version14.size(), 2U);
    shortened_version14.resize(shortened_version14.size() - 2);
    database.m_records[attempt_key] = std::move(shortened_version14);

    BOOST_CHECK(!store.StageCapacityProofClaimCandidate(
        attempt.attempt_id, {1, 2, 3}, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=ProviderAttempt found=14 expected=15");
    BOOST_CHECK(!equivocation);
    BOOST_CHECK(!store.StageCapacityProofClaimCandidate(
        attempt.attempt_id, wrong_binding_proof, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=ProviderAttempt found=14 expected=15");
    BOOST_CHECK(!equivocation);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(valid_attempt));
    }

    const MockableData before_candidate = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.StageCapacityProofClaimCandidate(
        attempt.attempt_id, first_proof, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_candidate);
    database.FailCommit();
    BOOST_CHECK(!store.StageCapacityProofClaimCandidate(
        attempt.attempt_id, first_proof, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_candidate);

    BOOST_REQUIRE_MESSAGE(store.StageCapacityProofClaimCandidate(
                              attempt.attempt_id, first_proof, 104,
                              equivocation, error),
                          error);
    BOOST_CHECK(!equivocation);
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, persisted_attempt));
    BOOST_CHECK_EQUAL(persisted_attempt.version,
                      ProviderAttempt::CURRENT_VERSION);
    BOOST_CHECK(persisted_attempt.capacity_proof_claim_candidate ==
                first_proof);
    BOOST_CHECK(persisted_attempt.capacity_snapshot.snapshot_id.IsNull());
    BOOST_CHECK(persisted_attempt.capacity_snapshot.capacity_proof.empty());

    // Exact network retries are read-only and therefore remain successful
    // even while the next database write is fault-injected.
    database.FailWriteAt(0);
    BOOST_REQUIRE_MESSAGE(store.StageCapacityProofClaimCandidate(
                              attempt.attempt_id, first_proof, 200,
                              equivocation, error),
                          error);
    BOOST_CHECK(!equivocation);
    database.ClearFailureInjection();

    // The pending candidate is phase one (write 0). Failing the first final
    // evidence write leaves that verified candidate durable and therefore
    // blocks use of the provider until maintenance can promote it.
    database.FailWriteAt(1);
    BOOST_CHECK(!store.RecordPendingCapacityEquivocation(
        attempt.attempt_id, first_proof, second_proof, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    database.ClearFailureInjection();
    BOOST_REQUIRE(store.GetPendingEquivocation(provider_id, pending, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(pending.kind == EquivocationKind::CAPACITY);
    BOOST_CHECK(pending.semantic_key == Hash(request_bytes));
    BOOST_CHECK(!EnsureProviderNotEquivocationBlocked(store, provider_id,
                                                      error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_EQUIVOCATION_PENDING");
    BOOST_CHECK(store.GetProviderBlock(provider_id, absent, error) ==
                DatabaseReadStatus::NOT_FOUND);

    BOOST_REQUIRE_MESSAGE(store.StageCapacityProofClaimCandidate(
                              attempt.attempt_id, second_proof, 200,
                              equivocation, error),
                          error);
    BOOST_CHECK(equivocation);
    BOOST_CHECK(store.GetPendingEquivocation(provider_id, pending, error) ==
                DatabaseReadStatus::NOT_FOUND);
    PaymasterProviderBlock block;
    BOOST_REQUIRE(store.GetProviderBlock(provider_id, block, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(block.kind == EquivocationKind::CAPACITY);
    PaymasterEquivocationEvidence evidence;
    BOOST_REQUIRE(store.GetEquivocationEvidence(block.evidence_id, evidence));
    BOOST_CHECK(evidence.semantic_key == Hash(request_bytes));
    BOOST_CHECK((evidence.first_artifact_hash == Hash(first_proof) &&
                 evidence.second_artifact_hash == Hash(second_proof)) ||
                (evidence.first_artifact_hash == Hash(second_proof) &&
                 evidence.second_artifact_hash == Hash(first_proof)));

    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, persisted_attempt));
    BOOST_CHECK(persisted_attempt.capacity_snapshot.snapshot_id.IsNull());
    BOOST_CHECK(persisted_attempt.capacity_snapshot.capacity_proof.empty());
}

namespace {
void CheckAlternativeRecoveryCapacityCandidate(WalletTestingSetup& fixture, uint16_t version)
{
    auto& m_wallet = fixture.m_wallet;
    ScopedRecoveryMockTime mock_time{104};
    PaymasterStore store{m_wallet};
    std::string error;

    CKey recovery_provider_key;
    recovery_provider_key.MakeNewKey(true);
    const XOnlyPubKey recovery_identity{
        recovery_provider_key.GetPubKey()};
    const PaymasterId recovery_provider_id =
        GetPaymasterId(recovery_identity);

    AlternativeRecoveryRecord recovery;
    recovery.version = AlternativeRecoveryRecord::CURRENT_VERSION;
    recovery.request_id = "550e8400-e29b-41d4-a716-446655440207";
    recovery.session_id = uint256S("8201");
    recovery.original_provider_id = uint256S("8202");
    recovery.recovery_provider_id = recovery_provider_id;
    recovery.offer_id = uint256S("8203");
    recovery.policy_hash = uint256S("8204");
    recovery.recovery_provider_identity_key = recovery_identity;
    recovery.recovery_provider_endpoint = "127.0.0.1:14022";
    recovery.original_commit_key = uint256S("8205");
    recovery.original_template_commitment = uint256S("8206");
    recovery.client_nonce = uint256S("8207");
    recovery.created_at = recovery.updated_at = 100;
    recovery.phase = AlternativeRecoveryPhase::CAPACITY_PENDING;
    recovery.recovery_id = GetAlternativeRecoveryId(
        recovery.request_id, recovery.session_id,
        recovery.recovery_provider_id, recovery.client_nonce);
    recovery.capacity_request.genesis_hash = uint256S("8208");
    recovery.capacity_request.provider_id = recovery_provider_id;
    recovery.capacity_request.request_id = recovery.request_id;
    recovery.capacity_request.session_id = recovery.session_id;
    recovery.capacity_request.client_nonce = recovery.client_nonce;
    recovery.capacity_request.funding_model = FundingModel::USER_PAID;
    recovery.capacity_request.requires_carrier = false;
    recovery.capacity_request.version = version;
    recovery.capacity_request.requested_slots = 1;
    recovery.capacity_request.created_at = 101;
    recovery.capacity_request.expires_at = 150;
    AlternativeRecoveryRecord poisoned_recovery{recovery};
    poisoned_recovery.capacity_proof_claim_candidate = {1, 2, 3};
    BOOST_CHECK(!store.PrepareAlternativeRecovery(poisoned_recovery, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_ALTERNATIVE_RECOVERY");
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAlternativeRecovery(recovery));
    }

    CMutableTransaction creating_tx;
    creating_tx.vin.emplace_back(COutPoint{uint256S("8209"), 0});
    creating_tx.vout.emplace_back(1000, CScript{} << OP_TRUE);
    const auto make_proof = [&](const PaymasterCapacityRequest& request,
                                const uint256& snapshot_id,
                                int64_t created_at) {
        PaymasterCapacityProof proof;
        proof.version = request.version;
        proof.genesis_hash = request.genesis_hash;
        proof.provider_id = request.provider_id;
        proof.request_id = request.request_id;
        proof.session_id = request.session_id;
        proof.client_nonce = request.client_nonce;
        proof.funding_model = request.funding_model;
        proof.requires_carrier = request.requires_carrier;
        proof.snapshot_id = snapshot_id;
        proof.created_at = created_at;
        proof.expires_at = 145;
        CapacityDGBInput dgb;
        dgb.input.outpoint =
            COutPoint{CTransaction{creating_tx}.GetHash(), 0};
        dgb.input.creating_tx = creating_tx;
        dgb.input.value = DGBSatoshis{1000};
        dgb.control_proof.reference_block = uint256S("820a");
        dgb.control_proof.expires_at = proof.expires_at;
        dgb.control_proof.signature.assign(64, 1);
        PaymasterLiquiditySlot slot;
        slot.dgb_inputs = {dgb};
        proof.liquidity_slots = {slot};
        proof.identity_signature.resize(64);
        BOOST_CHECK(recovery_provider_key.SignSchnorr(
            GetCapacityProofSignatureHash(proof),
            proof.identity_signature, nullptr, uint256{}));
        return SerializePaymasterTestObject(proof);
    };

    const std::vector<unsigned char> first_proof =
        make_proof(recovery.capacity_request, uint256S("820b"), 102);
    const std::vector<unsigned char> second_proof =
        make_proof(recovery.capacity_request, uint256S("820c"), 103);
    PaymasterCapacityRequest wrong_request{recovery.capacity_request};
    wrong_request.client_nonce = uint256S("820d");
    const std::vector<unsigned char> wrong_proof =
        make_proof(wrong_request, uint256S("820e"), 103);

    PaymasterCapacityProof decoded_first_proof;
    CDataStream first_proof_stream{first_proof, SER_NETWORK,
                                   ::PROTOCOL_VERSION};
    first_proof_stream >> decoded_first_proof;
    BOOST_REQUIRE(first_proof_stream.empty());
    AlternativeRecoveryRecord request_ready{recovery};
    request_ready.phase = AlternativeRecoveryPhase::REQUEST_READY;
    request_ready.updated_at = 104;
    request_ready.capacity_snapshot.snapshot_id =
        decoded_first_proof.snapshot_id;
    request_ready.capacity_snapshot.resource_commitment =
        GetCapacityResourceCommitment(decoded_first_proof);
    request_ready.capacity_snapshot.session_id = recovery.session_id;
    request_ready.capacity_snapshot.attempt_id = recovery.recovery_id;
    request_ready.capacity_snapshot.provider_id = recovery_provider_id;
    request_ready.capacity_snapshot.client_nonce = recovery.client_nonce;
    request_ready.capacity_snapshot.request_hash =
        Hash(SerializePaymasterTestObject(recovery.capacity_request));
    request_ready.capacity_snapshot.capacity_proof = first_proof;
    request_ready.capacity_snapshot.created_at =
        decoded_first_proof.created_at;
    request_ready.capacity_snapshot.expires_at =
        decoded_first_proof.expires_at;
    request_ready.capacity_snapshot.validated_at = 104;
    request_ready.capacity_snapshot.funding_model =
        decoded_first_proof.funding_model;
    request_ready.capacity_snapshot.requires_carrier =
        decoded_first_proof.requires_carrier;

    AlternativeRecoveryRequest& recovery_request =
        request_ready.recovery_request;
    recovery_request.genesis_hash = recovery.capacity_request.genesis_hash;
    recovery_request.request_id = recovery.request_id;
    recovery_request.session_id = recovery.session_id;
    recovery_request.original_provider_id = recovery.original_provider_id;
    recovery_request.recovery_provider_id = recovery.recovery_provider_id;
    recovery_request.privacy_profile = recovery.privacy_profile;
    recovery_request.offer_id = recovery.offer_id;
    recovery_request.policy_hash = recovery.policy_hash;
    recovery_request.original_commit_key = recovery.original_commit_key;
    recovery_request.original_template_commitment =
        recovery.original_template_commitment;
    recovery_request.client_nonce = recovery.client_nonce;
    recovery_request.capacity_request = recovery.capacity_request;
    recovery_request.capacity_snapshot_id =
        request_ready.capacity_snapshot.snapshot_id;
    recovery_request.capacity_resource_commitment =
        request_ready.capacity_snapshot.resource_commitment;
    const COutPoint user_input{uint256S("820f"), 0};
    recovery_request.user_dd_inputs = {user_input};
    AlternativeRecoveryInputProof input_proof;
    input_proof.outpoint = user_input;
    input_proof.signature.assign(64, 1);
    recovery_request.user_input_proofs = {input_proof};
    CKey return_key;
    return_key.MakeNewKey(true);
    TaprootBuilder return_builder;
    return_builder.Finalize(XOnlyPubKey{return_key.GetPubKey()});
    AlternativeRecoveryReturn wallet_return;
    wallet_return.script_pub_key =
        GetScriptForDestination(return_builder.GetOutput());
    wallet_return.amount = DDCents{100};
    recovery_request.wallet_returns = {wallet_return};
    recovery_request.maximum_service_fee =
        recovery.selected_maximum_service_fee;
    recovery_request.service_fee = recovery.selected_service_fee;
    recovery_request.created_at = 103;
    recovery_request.expires_at = 140;
    request_ready.recovery_request_hash =
        GetAlternativeRecoveryRequestHash(recovery_request);

    BOOST_CHECK(!store.UpdateAlternativeRecovery(request_ready, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_RECOVERY_CAPACITY_CLAIM_CANDIDATE_MISSING");

    {
        FlatSigningProvider signing_provider;
        auto descriptor = Parse("tr(" + EncodeSecret(return_key) + ")", signing_provider, error, false);
        BOOST_REQUIRE(descriptor);
        WalletDescriptor wallet_descriptor{std::move(descriptor), 0, 0, 1, 0};
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        BOOST_REQUIRE(m_wallet.AddWalletDescriptor(wallet_descriptor, signing_provider, "", false));
        PaymentSession original;
        original.request_id = recovery.request_id;
        original.session_id = recovery.session_id;
        original.user_inputs = {user_input};
        original.state = SessionState::PENDING_PROVIDER;
        original.created_at = original.updated_at = 100;
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterSession(original));
        BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION, user_input,
            original.request_id, original.session_id, ReservationRole::USER_DD, true, 100}));
    }
    AlternativeRecoveryRecord corrupt_candidate{recovery};
    corrupt_candidate.version = AlternativeRecoveryRecord::CURRENT_VERSION;
    corrupt_candidate.capacity_proof_claim_candidate = {1, 2, 3};
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAlternativeRecovery(
                              corrupt_candidate));
    }
    AlternativeRecoveryRecord corrupt_candidate_update{request_ready};
    corrupt_candidate_update.version =
        AlternativeRecoveryRecord::CURRENT_VERSION;
    corrupt_candidate_update.capacity_proof_claim_candidate = {1, 2, 3};
    BOOST_CHECK(!store.UpdateAlternativeRecovery(corrupt_candidate_update,
                                                 error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_CLAIM_CANDIDATE_CORRUPT");
    bool equivocation{false};
    BOOST_CHECK(!store.StageAlternativeRecoveryCapacityProofClaimCandidate(
        recovery.recovery_id, {4, 5, 6}, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!equivocation);

    AlternativeRecoveryRecord differently_bound_candidate{recovery};
    differently_bound_candidate.version =
        AlternativeRecoveryRecord::CURRENT_VERSION;
    differently_bound_candidate.capacity_proof_claim_candidate = wrong_proof;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAlternativeRecovery(
                              differently_bound_candidate));
    }
    AlternativeRecoveryRecord differently_bound_update{request_ready};
    differently_bound_update.version =
        AlternativeRecoveryRecord::CURRENT_VERSION;
    differently_bound_update.capacity_proof_claim_candidate = wrong_proof;
    BOOST_CHECK(!store.UpdateAlternativeRecovery(differently_bound_update,
                                                 error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!store.StageAlternativeRecoveryCapacityProofClaimCandidate(
        recovery.recovery_id, {4, 5, 6}, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!equivocation);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAlternativeRecovery(recovery));
    }

    AlternativeRecoveryRecord corrupt_authority{recovery};
    corrupt_authority.capacity_request.client_nonce = uint256S("82ff");
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAlternativeRecovery(
                              corrupt_authority));
    }
    BOOST_CHECK(!store.StageAlternativeRecoveryCapacityProofClaimCandidate(
        recovery.recovery_id, first_proof, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_REQUEST_CORRUPT");
    BOOST_CHECK(!store.RecordPendingAlternativeRecoveryCapacityEquivocation(
        recovery.recovery_id, first_proof, second_proof, 104, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_RECOVERY_CAPACITY_REQUEST_CORRUPT");
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAlternativeRecovery(recovery));
    }
    BOOST_CHECK(!store.StageAlternativeRecoveryCapacityProofClaimCandidate(
        recovery.recovery_id, wrong_proof, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE");
    BOOST_CHECK(!equivocation);

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_candidate = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.StageAlternativeRecoveryCapacityProofClaimCandidate(
        recovery.recovery_id, first_proof, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_candidate);
    database.FailCommit();
    BOOST_CHECK(!store.StageAlternativeRecoveryCapacityProofClaimCandidate(
        recovery.recovery_id, first_proof, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_candidate);

    BOOST_REQUIRE_MESSAGE(
        store.StageAlternativeRecoveryCapacityProofClaimCandidate(
            recovery.recovery_id, first_proof, 104, equivocation, error),
        error);
    BOOST_CHECK(!equivocation);
    AlternativeRecoveryRecord persisted;
    BOOST_REQUIRE(store.GetAlternativeRecoveryById(recovery.recovery_id,
                                                   persisted));
    BOOST_CHECK_EQUAL(persisted.version,
                      AlternativeRecoveryRecord::CURRENT_VERSION);
    BOOST_CHECK(persisted.capacity_proof_claim_candidate == first_proof);
    BOOST_CHECK(persisted.capacity_snapshot.snapshot_id.IsNull());
    BOOST_CHECK(persisted.capacity_snapshot.capacity_proof.empty());
    BOOST_CHECK(persisted.phase ==
                AlternativeRecoveryPhase::CAPACITY_PENDING);

    database.FailWriteAt(0);
    BOOST_REQUIRE_MESSAGE(
        store.StageAlternativeRecoveryCapacityProofClaimCandidate(
            recovery.recovery_id, first_proof, 200, equivocation, error),
        error);
    BOOST_CHECK(!equivocation);
    database.ClearFailureInjection();

    {
        wallet::CWallet mutation_wallet{fixture.m_node.chain.get(), "capacity-mutation", DuplicateMockDatabase(m_wallet.GetDatabase())};
        BOOST_REQUIRE(mutation_wallet.LoadWallet() == DBErrors::LOAD_OK);
        PaymasterStore mutation_store{mutation_wallet};
        auto& mutation_database = GetMockableDatabase(mutation_wallet);
        request_ready.capacity_proof_claim_candidate = first_proof;
        const auto before_snapshot = mutation_database.m_records;
        for (const bool fail_commit : {false, true}) {
            if (fail_commit) mutation_database.FailCommit();
            else mutation_database.FailWriteAt(2);
            BOOST_CHECK(!mutation_store.UpdateAlternativeRecovery(request_ready, error));
            mutation_database.ClearFailureInjection();
            BOOST_CHECK(mutation_database.m_records == before_snapshot);
        }
        // Corrupt derived resources are neither absence nor payment authority.
        const auto resource_key = std::make_pair(DBKeys::PAYMASTER_CAPACITY_RESOURCE,
            std::make_pair(recovery_provider_id, decoded_first_proof.liquidity_slots.front().dgb_inputs.front().input.outpoint));
        auto raw = mutation_database.MakeBatch();
        BOOST_REQUIRE(raw->Write(resource_key, uint16_t{65535}));
        const auto corrupt_snapshot = mutation_database.m_records;
        BOOST_CHECK(!mutation_store.UpdateAlternativeRecovery(request_ready, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_RESOURCE_DATABASE_READ");
        BOOST_CHECK(mutation_database.m_records == corrupt_snapshot);
        BOOST_REQUIRE(raw->Erase(resource_key));
        BOOST_REQUIRE_MESSAGE(mutation_store.UpdateAlternativeRecovery(request_ready, error), error);
        uint256 bound_snapshot;
        BOOST_REQUIRE(WalletBatch{mutation_database}.ReadPaymasterCapacitySlot(request_ready.capacity_snapshot.resource_commitment, bound_snapshot));
        BOOST_CHECK(bound_snapshot == request_ready.capacity_snapshot.snapshot_id);
    }

    BOOST_REQUIRE_MESSAGE(
        store.StageAlternativeRecoveryCapacityProofClaimCandidate(
            recovery.recovery_id, second_proof, 200, equivocation, error),
        error);
    BOOST_CHECK(equivocation);
    PaymasterProviderBlock block;
    BOOST_REQUIRE(store.GetProviderBlock(recovery_provider_id, block, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(block.kind == EquivocationKind::CAPACITY);
}

} // namespace

BOOST_AUTO_TEST_CASE(alternative_recovery_capacity_candidate_is_durable_and_non_authorizing)
{
    CheckAlternativeRecoveryCapacityCandidate(*this, DigiDollar::Paymaster::PROTOCOL_VERSION);
}

BOOST_AUTO_TEST_CASE(v5_alternative_recovery_capacity_candidate_is_non_authorizing)
{
    CheckAlternativeRecoveryCapacityCandidate(*this, DigiDollar::Paymaster::LEGACY_DIRECT_PROTOCOL_VERSION);
}

BOOST_AUTO_TEST_CASE(conflicting_capacity_proofs_are_evidence_and_block_provider)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440104";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("81"),
                                            FeeMode::PAYMASTER, 100, session, error) ==
                  CreatePaymasterSessionResult::CREATED);

    CKey provider_key;
    CKey recipient_key;
    provider_key.MakeNewKey(true);
    recipient_key.MakeNewKey(true);
    const XOnlyPubKey provider_identity{provider_key.GetPubKey()};
    const PaymasterId provider_id = GetPaymasterId(provider_identity);
    TaprootBuilder recipient_builder;
    recipient_builder.Finalize(XOnlyPubKey{recipient_key.GetPubKey()});

    PaymentIntent intent;
    intent.genesis_hash = uint256S("82");
    intent.provider_id = provider_id;
    intent.request_id = request_id;
    intent.session_id = session.session_id;
    intent.client_nonce = uint256S("83");
    intent.canonical_request_hash = session.canonical_request_hash;
    intent.requested_fee_mode = session.fee_mode_requested;
    intent.user_dd_inputs = {COutPoint{uint256S("84"), 0}};
    intent.recipient_script = GetScriptForDestination(recipient_builder.GetOutput());
    intent.recipient_amount = DDCents{100};
    intent.offer_id = uint256S("85");
    intent.funding_model = FundingModel::SPONSORED;
    intent.sponsorship_scope = SponsorshipScope::PUBLIC;
    intent.policy_hash = uint256S("86");
    intent.expires_at = 150;
    CDataStream intent_stream{SER_NETWORK, ::PROTOCOL_VERSION};
    intent_stream << intent;

    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("87");
    attempt.provider_id = provider_id;
    attempt.provider_identity_key = provider_identity;
    attempt.client_nonce = intent.client_nonce;
    const auto intent_bytes = MakeUCharSpan(intent_stream);
    attempt.unsigned_intent.assign(intent_bytes.begin(), intent_bytes.end());
    attempt.created_at = attempt.updated_at = 100;
    BOOST_REQUIRE_MESSAGE(store.PreparePaymentIntent(request_id, attempt, 100, error), error);

    PaymasterCapacityRequest request;
    request.genesis_hash = intent.genesis_hash;
    request.provider_id = provider_id;
    request.request_id = request_id;
    request.session_id = session.session_id;
    request.client_nonce = intent.client_nonce;
    request.funding_model = intent.funding_model;
    request.requires_carrier = false;
    request.created_at = 101;
    request.expires_at = 145;
    CDataStream request_stream{SER_NETWORK, ::PROTOCOL_VERSION};
    request_stream << request;
    const auto request_span = MakeUCharSpan(request_stream);
    const std::vector<unsigned char> request_bytes{request_span.begin(), request_span.end()};
    BOOST_REQUIRE_MESSAGE(store.PrepareCapacityRequest(
                              request_id, attempt.attempt_id, request_bytes, 101, error),
                          error);

    CMutableTransaction capacity_funding;
    // A zero-input mutable transaction is ambiguous with the witness marker
    // during decoding. Give the synthetic creating transaction one input so
    // the embedded capacity proof has a canonical round trip.
    capacity_funding.vin.emplace_back(COutPoint{uint256S("88"), 0});
    capacity_funding.vout.emplace_back(1000, CScript{} << OP_TRUE);
    const auto make_proof = [&](const uint256& snapshot_id,
                                int64_t created_at,
                                int64_t expires_at) {
        PaymasterCapacityProof proof;
        proof.genesis_hash = request.genesis_hash;
        proof.provider_id = request.provider_id;
        proof.request_id = request.request_id;
        proof.session_id = request.session_id;
        proof.client_nonce = request.client_nonce;
        proof.funding_model = request.funding_model;
        proof.requires_carrier = request.requires_carrier;
        proof.snapshot_id = snapshot_id;
        proof.created_at = created_at;
        proof.expires_at = expires_at;
        CapacityDGBInput dgb;
        dgb.input.outpoint = COutPoint{CTransaction{capacity_funding}.GetHash(), 0};
        dgb.input.creating_tx = capacity_funding;
        dgb.input.value = DGBSatoshis{1000};
        dgb.control_proof.reference_block = uint256S("89");
        dgb.control_proof.expires_at = proof.expires_at;
        dgb.control_proof.signature.assign(64, 2);
        PaymasterLiquiditySlot slot;
        slot.dgb_inputs = {dgb};
        proof.liquidity_slots = {slot};
        proof.identity_signature.resize(64);
        BOOST_CHECK(provider_key.SignSchnorr(
            GetCapacityProofSignatureHash(proof), proof.identity_signature,
            nullptr, uint256{}));
        return proof;
    };
    const auto make_snapshot = [&](const PaymasterCapacityProof& proof, int64_t validated_at) {
        CDataStream proof_stream{SER_NETWORK, ::PROTOCOL_VERSION};
        proof_stream << proof;
        const auto proof_span = MakeUCharSpan(proof_stream);
        ValidatedCapacitySnapshot snapshot;
        snapshot.snapshot_id = proof.snapshot_id;
        snapshot.resource_commitment = GetCapacityResourceCommitment(proof);
        snapshot.session_id = request.session_id;
        snapshot.attempt_id = attempt.attempt_id;
        snapshot.provider_id = proof.provider_id;
        snapshot.client_nonce = proof.client_nonce;
        snapshot.request_hash = Hash(request_bytes);
        snapshot.capacity_proof.assign(proof_span.begin(), proof_span.end());
        snapshot.created_at = proof.created_at;
        snapshot.expires_at = proof.expires_at;
        snapshot.validated_at = validated_at;
        snapshot.funding_model = proof.funding_model;
        snapshot.requires_carrier = proof.requires_carrier;
        return snapshot;
    };

    const PaymasterCapacityProof first_proof =
        make_proof(uint256S("8a"), 102, 140);
    const ValidatedCapacitySnapshot first_snapshot = make_snapshot(first_proof, 102);
    bool equivocation{false};
    BOOST_REQUIRE_MESSAGE(store.StageCapacityProofClaimCandidate(
                              attempt.attempt_id,
                              first_snapshot.capacity_proof, 102,
                              equivocation, error),
                          error);
    BOOST_CHECK(!equivocation);
    auto& mutation_database = GetMockableDatabase(m_wallet);
    const auto before_snapshot = mutation_database.m_records;
    for (const bool fail_commit : {false, true}) {
        if (fail_commit) mutation_database.FailCommit();
        else mutation_database.FailWriteAt(2); // Snapshot/slot + role rows are one transaction.
        BOOST_CHECK(!store.CommitValidatedCapacitySnapshot(request_id, attempt.attempt_id, first_snapshot, 102, error));
        mutation_database.ClearFailureInjection();
        BOOST_CHECK(mutation_database.m_records == before_snapshot);
    }
    BOOST_REQUIRE_MESSAGE(store.CommitValidatedCapacitySnapshot(
                              request_id, attempt.attempt_id, first_snapshot, 102, error),
                          error);
    {
        LOCK(m_wallet.cs_wallet);
        CapacityResourceBinding binding;
        const COutPoint capacity_outpoint{
            CTransaction{capacity_funding}.GetHash(), 0};
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .ReadPaymasterCapacityResource(
                              provider_id, capacity_outpoint, binding));
        BOOST_CHECK(binding.outpoint == capacity_outpoint);
        BOOST_CHECK_EQUAL(binding.snapshot_id, first_snapshot.snapshot_id);
        BOOST_CHECK(!binding.carrier);
        BOOST_CHECK_EQUAL(binding.creating_txid, capacity_outpoint.hash);
        BOOST_CHECK_EQUAL(binding.value, 1000);
    }

    // A later signed proof whose validity begins exactly when the durable
    // proof expires is not an equivocation. Sequential reuse must not create a
    // permanent provider block.
    const PaymasterCapacityProof non_overlapping_proof =
        make_proof(uint256S("8c"), 140, 145);
    const ValidatedCapacitySnapshot non_overlapping_snapshot =
        make_snapshot(non_overlapping_proof, 141);
    BOOST_CHECK(!store.RecordCapacityEquivocation(
        attempt.attempt_id, non_overlapping_snapshot.capacity_proof, 141,
        error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION");
    PaymasterProviderBlock absent;
    BOOST_CHECK(store.GetProviderBlock(provider_id, absent, error) ==
                DatabaseReadStatus::NOT_FOUND);

    // The conflicting proof was signed before the durable proof but observed
    // afterwards. Its overlapping signed validity window still makes the pair
    // an equivocation independent of arrival order.
    const PaymasterCapacityProof second_proof =
        make_proof(uint256S("8b"), 101, 130);
    const ValidatedCapacitySnapshot second_snapshot = make_snapshot(second_proof, 103);
    PaymasterCapacityProof invalid_signature_proof = second_proof;
    invalid_signature_proof.identity_signature.front() ^= 1;
    const ValidatedCapacitySnapshot invalid_signature_snapshot =
        make_snapshot(invalid_signature_proof, 103);
    BOOST_CHECK(!store.RecordCapacityEquivocation(
        attempt.attempt_id, invalid_signature_snapshot.capacity_proof, 103,
        error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CAPACITY_EQUIVOCATION");
    BOOST_CHECK(store.GetProviderBlock(provider_id, absent, error) ==
                DatabaseReadStatus::NOT_FOUND);
    // The durable first snapshot is authoritative here. Do not stage the
    // conflicting second proof as a new candidate before exercising the
    // snapshot-level equivocation firewall.
    BOOST_CHECK(!store.CommitValidatedCapacitySnapshot(
        request_id, attempt.attempt_id, second_snapshot, 103, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_EQUIVOCATION");

    PaymasterProviderBlock block;
    BOOST_REQUIRE(store.GetProviderBlock(provider_id, block, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(block.kind == EquivocationKind::CAPACITY);
    PaymasterEquivocationEvidence evidence;
    BOOST_REQUIRE(store.GetEquivocationEvidence(block.evidence_id, evidence));
    BOOST_CHECK(evidence.provider_id == provider_id);
    BOOST_CHECK(evidence.semantic_key == Hash(request_bytes));
    BOOST_CHECK((evidence.first_artifact_hash == Hash(first_snapshot.capacity_proof) &&
                 evidence.second_artifact_hash == Hash(second_snapshot.capacity_proof)) ||
                (evidence.first_artifact_hash == Hash(second_snapshot.capacity_proof) &&
                 evidence.second_artifact_hash == Hash(first_snapshot.capacity_proof)));
    BOOST_REQUIRE_MESSAGE(store.RecordCapacityEquivocation(
                              attempt.attempt_id,
                              second_snapshot.capacity_proof, 103, error),
                          error);

    auto restarted_database = DuplicateMockDatabase(m_wallet.GetDatabase());
    wallet::CWallet restarted_wallet{
        m_node.chain.get(), "capacity-equivocation-restart",
        std::move(restarted_database)};
    BOOST_REQUIRE(restarted_wallet.LoadWallet() == DBErrors::LOAD_OK);
    PaymasterStore restarted_store{restarted_wallet};
    PaymasterProviderBlock restarted_block;
    BOOST_REQUIRE(restarted_store.GetProviderBlock(provider_id,
                                                   restarted_block,
                                                   error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(restarted_block.evidence_id == block.evidence_id);
    BOOST_CHECK(restarted_block.kind == EquivocationKind::CAPACITY);
    PaymasterEquivocationEvidence restarted_evidence;
    BOOST_REQUIRE(restarted_store.GetEquivocationEvidence(
        restarted_block.evidence_id, restarted_evidence));
    BOOST_CHECK(restarted_evidence.provider_id == evidence.provider_id);
    BOOST_CHECK(restarted_evidence.semantic_key == evidence.semantic_key);
    BOOST_CHECK(restarted_evidence.first_artifact_hash ==
                evidence.first_artifact_hash);
    BOOST_CHECK(restarted_evidence.second_artifact_hash ==
                evidence.second_artifact_hash);

    PaymasterReliabilityRecord reliability;
    BOOST_REQUIRE(store.GetProviderReliability(provider_id, reliability));
    BOOST_CHECK_EQUAL(reliability.cooldown_until, std::numeric_limits<int64_t>::max());
    BOOST_REQUIRE(store.ClearProviderReliability(provider_id, error));
    BOOST_REQUIRE(store.GetProviderReliability(provider_id, reliability));
    BOOST_CHECK_EQUAL(reliability.cooldown_until, std::numeric_limits<int64_t>::max());
}

BOOST_AUTO_TEST_CASE(expired_client_recoveries_are_pruned_without_erasing_replacement)
{
    ScopedRecoveryMockTime mock_time{104};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedResultlessClientPayment(m_wallet, "550e8400-e29b-41d4-a716-4466554400e1", session, artifacts);
    std::string error;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION,
            artifacts.user_input, session.request_id, session.session_id, ReservationRole::USER_DD, true, 101}));
    }
    auto recovery = MakeClientViewRecovery(session, artifacts);
    recovery.recovery_provider_endpoint = "127.0.0.1:14022";
    auto& request = recovery.capacity_request;
    request.genesis_hash = Params().GenesisBlock().GetHash();
    request.provider_id = recovery.recovery_provider_id;
    request.request_id = recovery.request_id;
    request.session_id = recovery.session_id;
    request.client_nonce = recovery.client_nonce;
    request.funding_model = FundingModel::USER_PAID;
    request.requested_slots = 1;
    request.created_at = 102;
    request.expires_at = 150;
    BOOST_REQUIRE_MESSAGE(store.PrepareAlternativeRecovery(recovery, error), error);
    size_t expired{0};
    BOOST_REQUIRE_MESSAGE(store.ExpireAlternativeRecoveries(151, expired, error), error);
    BOOST_CHECK_EQUAL(expired, 1U);
    AlternativeRecoveryRecord old;
    BOOST_REQUIRE(store.GetAlternativeRecoveryById(recovery.recovery_id, old));
    BOOST_REQUIRE(old.expired);
    AlternativeRecoveryRecord absent;
    BOOST_CHECK(store.GetAlternativeRecoveryWithStatus(session.request_id, absent) == DatabaseReadStatus::NOT_FOUND);
    auto replacement = recovery;
    replacement.client_nonce = uint256S("e2");
    replacement.created_at = replacement.updated_at = 152;
    replacement.capacity_request.client_nonce = replacement.client_nonce;
    replacement.capacity_request.created_at = 152;
    const auto prune_at = 152 + paymaster_store::internal::CAPACITY_REPLAY_RETENTION_SECONDS;
    replacement.capacity_request.expires_at = prune_at + 100;
    replacement.recovery_id = GetAlternativeRecoveryId(replacement.request_id, replacement.session_id,
        replacement.recovery_provider_id, replacement.client_nonce);
    BOOST_REQUIRE_MESSAGE(store.PrepareAlternativeRecovery(replacement, error), error);
    auto& database = GetMockableDatabase(m_wallet);
    const auto before = database.m_records;
    database.FailCommit();
    BOOST_CHECK(!store.ExpireAlternativeRecoveries(prune_at, expired, error));
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before);
    BOOST_REQUIRE_MESSAGE(store.ExpireAlternativeRecoveries(prune_at, expired, error), error);
    BOOST_CHECK(store.GetAlternativeRecoveryByIdWithStatus(recovery.recovery_id, absent) == DatabaseReadStatus::NOT_FOUND);
    BOOST_REQUIRE(store.GetAlternativeRecoveryWithStatus(session.request_id, absent) == DatabaseReadStatus::FOUND);
    BOOST_CHECK(absent.recovery_id == replacement.recovery_id);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
}

BOOST_AUTO_TEST_CASE(due_client_recovery_expires_without_waiting_for_the_tip_pass)
{
    ScopedRecoveryMockTime mock_time{104};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedResultlessClientPayment(m_wallet, "550e8400-e29b-41d4-a716-4466554400e2", session, artifacts);
    std::string error;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION,
            artifacts.user_input, session.request_id, session.session_id, ReservationRole::USER_DD, true, 101}));
    }
    auto& database = GetMockableDatabase(m_wallet);
    bool expired_now{true};
    // A payment without a recovery has nothing to expire.
    auto before = database.m_records;
    BOOST_REQUIRE_MESSAGE(store.ExpireDueClientAlternativeRecovery(session.request_id, 151, expired_now, error), error);
    BOOST_CHECK(!expired_now);
    BOOST_CHECK(database.m_records == before);

    auto recovery = MakeClientViewRecovery(session, artifacts);
    recovery.recovery_provider_endpoint = "127.0.0.1:14022";
    auto& request = recovery.capacity_request;
    request.genesis_hash = Params().GenesisBlock().GetHash();
    request.provider_id = recovery.recovery_provider_id;
    request.request_id = recovery.request_id;
    request.session_id = recovery.session_id;
    request.client_nonce = recovery.client_nonce;
    request.funding_model = FundingModel::USER_PAID;
    request.requested_slots = 1;
    request.created_at = 102;
    request.expires_at = 150;
    BOOST_REQUIRE_MESSAGE(store.PrepareAlternativeRecovery(recovery, error), error);

    // Inside its deadline the recovery keeps the payment, so cancel_to_self
    // continues it rather than replacing it.
    before = database.m_records;
    expired_now = true;
    BOOST_REQUIRE_MESSAGE(store.ExpireDueClientAlternativeRecovery(session.request_id, 149, expired_now, error), error);
    BOOST_CHECK(!expired_now);
    BOOST_CHECK(database.m_records == before);

    database.FailCommit();
    BOOST_CHECK(!store.ExpireDueClientAlternativeRecovery(session.request_id, 150, expired_now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before);

    // Refresh should expose the original attempt at the deadline without a
    // new block or another recovery request.
    SetMockTime(150);
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    const auto refreshed = paymaster_app::ResolvePaymasterSession(context, m_wallet,
        session.request_id, "refresh", {});
    BOOST_CHECK_EQUAL(refreshed.view.artifact, "user_psbt");
    BOOST_CHECK(std::find(refreshed.view.allowed_actions.begin(), refreshed.view.allowed_actions.end(),
        "cancel_to_self") != refreshed.view.allowed_actions.end());
    AlternativeRecoveryRecord old;
    BOOST_REQUIRE(store.GetAlternativeRecoveryById(recovery.recovery_id, old));
    BOOST_CHECK(old.expired);
    BOOST_CHECK_EQUAL(old.updated_at, 150);
    AlternativeRecoveryRecord current;
    BOOST_CHECK(store.GetAlternativeRecoveryWithStatus(session.request_id, current) == DatabaseReadStatus::NOT_FOUND);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    before = database.m_records;
    BOOST_REQUIRE_MESSAGE(store.ExpireDueClientAlternativeRecovery(session.request_id, 151, expired_now, error), error);
    BOOST_CHECK(!expired_now);
    BOOST_CHECK(database.m_records == before);

    // A fresh recovery binds the payment; the later tip pass neither expires
    // the old record again nor detaches the replacement.
    auto replacement = recovery;
    replacement.client_nonce = uint256S("e3");
    replacement.created_at = replacement.updated_at = 152;
    replacement.capacity_request.client_nonce = replacement.client_nonce;
    replacement.capacity_request.created_at = 152;
    replacement.capacity_request.expires_at = 400;
    replacement.recovery_id = GetAlternativeRecoveryId(replacement.request_id, replacement.session_id,
        replacement.recovery_provider_id, replacement.client_nonce);
    BOOST_REQUIRE_MESSAGE(store.PrepareAlternativeRecovery(replacement, error), error);
    size_t expired{1};
    BOOST_REQUIRE_MESSAGE(store.ExpireAlternativeRecoveries(153, expired, error), error);
    BOOST_CHECK_EQUAL(expired, 0U);
    BOOST_REQUIRE(store.GetAlternativeRecoveryWithStatus(session.request_id, current) == DatabaseReadStatus::FOUND);
    BOOST_CHECK(current.recovery_id == replacement.recovery_id);
    BOOST_CHECK(!current.expired);
}

BOOST_AUTO_TEST_CASE(conflicting_signed_quotes_are_persisted_atomically)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440105";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("91"),
                                            FeeMode::PAYMASTER, 100, session, error) ==
                  CreatePaymasterSessionResult::CREATED);

    CKey provider_key;
    CKey recipient_key;
    provider_key.MakeNewKey(true);
    recipient_key.MakeNewKey(true);
    TaprootBuilder recipient_builder;
    recipient_builder.Finalize(XOnlyPubKey{recipient_key.GetPubKey()});
    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("92");
    attempt.provider_identity_key = XOnlyPubKey{provider_key.GetPubKey()};
    attempt.provider_id = GetPaymasterId(attempt.provider_identity_key);
    attempt.created_at = attempt.updated_at = 100;
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::AddAttempt(store, request_id, attempt, error));
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, attempt));
    attempt.client_nonce = uint256S("93");
    PaymasterQuoteRequest authoritative_request;
    authoritative_request.intent.genesis_hash = uint256S("95");
    authoritative_request.intent.provider_id = attempt.provider_id;
    authoritative_request.intent.request_id = request_id;
    authoritative_request.intent.session_id = session.session_id;
    authoritative_request.intent.client_nonce = attempt.client_nonce;
    authoritative_request.intent.canonical_request_hash =
        session.canonical_request_hash;
    authoritative_request.intent.requested_fee_mode =
        session.fee_mode_requested;
    authoritative_request.intent.user_dd_inputs = {
        COutPoint{uint256S("94"), 0}};
    authoritative_request.intent.user_input_proofs = {
        {authoritative_request.intent.user_dd_inputs.front(),
         std::vector<unsigned char>(64, 1)}};
    authoritative_request.intent.recipient_script =
        GetScriptForDestination(recipient_builder.GetOutput());
    authoritative_request.intent.recipient_amount = DDCents{100};
    authoritative_request.intent.offer_id = uint256S("96");
    authoritative_request.intent.funding_model = FundingModel::SPONSORED;
    authoritative_request.intent.sponsorship_scope =
        SponsorshipScope::PUBLIC;
    authoritative_request.intent.policy_hash = uint256S("97");
    authoritative_request.intent.expires_at = 150;
    BOOST_REQUIRE_MESSAGE(ValidateRedactedQuoteRequestEnvelope(
                              authoritative_request,
                              authoritative_request.intent.genesis_hash,
                              attempt.created_at, error),
                          error);
    attempt.intent_hash =
        GetPaymentIntentHash(authoritative_request.intent);
    attempt.quote_request =
        SerializePaymasterTestObject(authoritative_request);

    const auto make_quote = [&](const uint256& quote_id,
                                const uint256& unsigned_txid,
                                const uint256& template_commitment,
                                int64_t created_at,
                                int64_t expires_at) {
        PaymasterQuoteResponse response;
        response.request_id = request_id;
        response.session_id = session.session_id;
        response.quote.genesis_hash = uint256S("95");
        response.quote.provider_id = attempt.provider_id;
        response.quote.quote_id = quote_id;
        response.quote.intent_hash = attempt.intent_hash;
        response.quote.offer_id = uint256S("96");
        response.quote.policy_hash = uint256S("97");
        response.quote.funding_model = FundingModel::SPONSORED;
        response.quote.sponsorship_scope = SponsorshipScope::PUBLIC;
        response.quote.fee_rate_bps = 0;
        response.quote.service_fee = DDCents{0};
        VerifiedDGBInput input;
        input.outpoint = COutPoint{uint256S("98"), 0};
        input.value = DGBSatoshis{1000};
        response.quote.reserved_dgb_inputs = {input};
        response.quote.network_fee = DGBSatoshis{10};
        response.quote.created_at = created_at;
        response.quote.expires_at = expires_at;
        response.quote.retry_until = 200;
        response.quote.unsigned_txid = unsigned_txid;
        response.quote.template_commitment = template_commitment;
        response.quote.identity_signature.resize(64);
        BOOST_CHECK(provider_key.SignSchnorr(
            GetPaymasterQuoteSignatureHash(response.quote),
            response.quote.identity_signature, nullptr, uint256{}));
        CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
        stream << response;
        const auto span = MakeUCharSpan(stream);
        return std::vector<unsigned char>{span.begin(), span.end()};
    };

    attempt.signed_quote = make_quote(uint256S("99"), uint256S("9a"),
                                      uint256S("9b"), 102, 140);
    attempt.updated_at = 101;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(attempt));
    }
    const std::vector<unsigned char> non_overlapping_quote =
        make_quote(uint256S("9f"), uint256S("a0"), uint256S("a1"), 140,
                   160);
    BOOST_CHECK(!store.RecordQuoteEquivocation(
        attempt.attempt_id, non_overlapping_quote, 141, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_QUOTE_EQUIVOCATION");
    PaymasterProviderBlock absent;
    BOOST_CHECK(store.GetProviderBlock(attempt.provider_id, absent, error) ==
                DatabaseReadStatus::NOT_FOUND);

    // As with capacity evidence, an earlier-signed quote received after the
    // durable quote is still conflicting while their validity windows overlap.
    const std::vector<unsigned char> conflicting_quote =
        make_quote(uint256S("9c"), uint256S("9d"), uint256S("9e"), 101,
                   130);

    BOOST_CHECK(!store.RecordQuoteEquivocation(attempt.attempt_id, {1, 2, 3}, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_QUOTE_EQUIVOCATION");
    BOOST_CHECK(store.GetProviderBlock(attempt.provider_id, absent, error) ==
                DatabaseReadStatus::NOT_FOUND);

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_evidence = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.RecordQuoteEquivocation(
        attempt.attempt_id, conflicting_quote, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_evidence);
    BOOST_CHECK(store.GetProviderBlock(attempt.provider_id, absent, error) ==
                DatabaseReadStatus::NOT_FOUND);
    database.FailCommit();
    BOOST_CHECK(!store.RecordQuoteEquivocation(
        attempt.attempt_id, conflicting_quote, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_evidence);

    BOOST_REQUIRE_MESSAGE(store.RecordQuoteEquivocation(
                              attempt.attempt_id, conflicting_quote, 102, error),
                          error);
    PaymasterProviderBlock block;
    BOOST_REQUIRE(store.GetProviderBlock(attempt.provider_id, block, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(block.kind == EquivocationKind::QUOTE);
    PaymasterEquivocationEvidence evidence;
    BOOST_REQUIRE(store.GetEquivocationEvidence(block.evidence_id, evidence));
    BOOST_CHECK(evidence.provider_id == attempt.provider_id);
    BOOST_CHECK(evidence.first_artifact_hash != evidence.second_artifact_hash);

    std::vector<PaymasterReliabilityRecord> reliability;
    BOOST_REQUIRE(store.ListProviderReliability(reliability));
    const auto blocked = std::find_if(
        reliability.begin(), reliability.end(), [&](const PaymasterReliabilityRecord& record) {
            return record.provider_id == attempt.provider_id;
        });
    BOOST_REQUIRE(blocked != reliability.end());
    BOOST_CHECK_EQUAL(blocked->cooldown_until, std::numeric_limits<int64_t>::max());
}

BOOST_AUTO_TEST_CASE(pending_quote_pair_requires_exact_client_binding)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440205";
    BOOST_REQUIRE(store.CreateOrJoinSession(
                      request_id, uint256S("8101"), FeeMode::PAYMASTER, 100,
                      session, error) ==
                  CreatePaymasterSessionResult::CREATED);

    CKey provider_key;
    CKey recipient_key;
    provider_key.MakeNewKey(true);
    recipient_key.MakeNewKey(true);
    TaprootBuilder recipient_builder;
    recipient_builder.Finalize(XOnlyPubKey{recipient_key.GetPubKey()});
    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("8102");
    attempt.provider_identity_key = XOnlyPubKey{provider_key.GetPubKey()};
    attempt.provider_id = GetPaymasterId(attempt.provider_identity_key);
    attempt.created_at = attempt.updated_at = 100;
    ProviderAttempt poisoned_attempt{attempt};
    poisoned_attempt.quote_response_claim_candidate = {1, 2, 3};
    BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::AddAttempt(store, request_id, poisoned_attempt, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_ATTEMPT");
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::AddAttempt(store, request_id, attempt, error));
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, attempt));
    attempt.client_nonce = uint256S("8103");
    PaymasterQuoteRequest authoritative_request;
    authoritative_request.intent.genesis_hash = uint256S("8105");
    authoritative_request.intent.provider_id = attempt.provider_id;
    authoritative_request.intent.request_id = request_id;
    authoritative_request.intent.session_id = session.session_id;
    authoritative_request.intent.client_nonce = attempt.client_nonce;
    authoritative_request.intent.canonical_request_hash =
        session.canonical_request_hash;
    authoritative_request.intent.requested_fee_mode =
        session.fee_mode_requested;
    authoritative_request.intent.user_dd_inputs = {
        COutPoint{uint256S("8104"), 0}};
    authoritative_request.intent.user_input_proofs = {
        {authoritative_request.intent.user_dd_inputs.front(),
         std::vector<unsigned char>(64, 1)}};
    authoritative_request.intent.recipient_script =
        GetScriptForDestination(recipient_builder.GetOutput());
    authoritative_request.intent.recipient_amount = DDCents{100};
    authoritative_request.intent.offer_id = uint256S("8106");
    authoritative_request.intent.funding_model = FundingModel::SPONSORED;
    authoritative_request.intent.sponsorship_scope =
        SponsorshipScope::PUBLIC;
    authoritative_request.intent.policy_hash = uint256S("8107");
    authoritative_request.intent.expires_at = 150;
    attempt.intent_hash =
        GetPaymentIntentHash(authoritative_request.intent);
    attempt.quote_request =
        SerializePaymasterTestObject(authoritative_request);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(attempt));
    }

    const auto make_quote = [&](const std::string& bound_request_id,
                                const uint256& bound_session_id,
                                const PaymasterId& bound_provider_id,
                                const uint256& bound_intent_hash,
                                const uint256& bound_genesis_hash,
                                const uint256& quote_id,
                                int64_t created_at,
                                int64_t expires_at) {
        PaymasterQuoteResponse response;
        response.request_id = bound_request_id;
        response.session_id = bound_session_id;
        response.quote.genesis_hash = bound_genesis_hash;
        response.quote.provider_id = bound_provider_id;
        response.quote.quote_id = quote_id;
        response.quote.intent_hash = bound_intent_hash;
        response.quote.offer_id = uint256S("8106");
        response.quote.policy_hash = uint256S("8107");
        response.quote.funding_model = FundingModel::SPONSORED;
        response.quote.sponsorship_scope = SponsorshipScope::PUBLIC;
        response.quote.fee_rate_bps = 0;
        response.quote.service_fee = DDCents{0};
        VerifiedDGBInput input;
        input.outpoint = COutPoint{uint256S("8108"), 0};
        input.value = DGBSatoshis{1000};
        response.quote.reserved_dgb_inputs = {input};
        response.quote.network_fee = DGBSatoshis{10};
        response.quote.created_at = created_at;
        response.quote.expires_at = expires_at;
        response.quote.retry_until = 200;
        response.quote.unsigned_txid = quote_id;
        response.quote.template_commitment = Hash(quote_id);
        response.quote.identity_signature.resize(64);
        BOOST_CHECK(provider_key.SignSchnorr(
            GetPaymasterQuoteSignatureHash(response.quote),
            response.quote.identity_signature, nullptr, uint256{}));
        return SerializePaymasterTestObject(response);
    };

    const std::vector<unsigned char> first_quote = make_quote(
        request_id, session.session_id, attempt.provider_id,
        attempt.intent_hash, uint256S("8105"), uint256S("8109"), 102,
        140);
    const std::vector<unsigned char> second_quote = make_quote(
        request_id, session.session_id, attempt.provider_id,
        attempt.intent_hash, uint256S("8105"), uint256S("810a"), 103,
        139);
    const std::vector<unsigned char> wrong_request_quote = make_quote(
        "550e8400-e29b-41d4-a716-446655440206", session.session_id,
        attempt.provider_id, attempt.intent_hash, uint256S("8105"),
        uint256S("810b"), 103, 139);
    const std::vector<unsigned char> wrong_genesis_quote = make_quote(
        request_id, session.session_id, attempt.provider_id,
        attempt.intent_hash, uint256S("81ff"), uint256S("810c"), 103,
        139);

    ProviderAttempt corrupt_authority{attempt};
    corrupt_authority.quote_request = {1, 2, 3};
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(corrupt_authority));
    }
    bool equivocation{false};
    BOOST_CHECK(!store.StageQuoteResponseClaimCandidate(
        attempt.attempt_id, first_quote, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_PERSISTED_QUOTE_REQUEST_CORRUPT");
    BOOST_CHECK(!store.RecordPendingQuoteEquivocation(
        attempt.attempt_id, first_quote, second_quote, 104, error));
    BOOST_CHECK_EQUAL(error,
                      "PAYMASTER_PERSISTED_QUOTE_REQUEST_CORRUPT");
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(attempt));
    }

    ProviderAttempt missing_candidate_update{attempt};
    missing_candidate_update.signed_quote = first_quote;
    missing_candidate_update.updated_at = 104;
    BOOST_CHECK(!store.UpdateAttempt(request_id, missing_candidate_update,
                                     error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_QUOTE_CLAIM_CANDIDATE_MISSING");

    ProviderAttempt corrupt_candidate{attempt};
    corrupt_candidate.quote_response_claim_candidate = {1, 2, 3};
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(corrupt_candidate));
    }
    ProviderAttempt corrupt_candidate_update{missing_candidate_update};
    corrupt_candidate_update.quote_response_claim_candidate = {1, 2, 3};
    BOOST_CHECK(!store.UpdateAttempt(request_id, corrupt_candidate_update,
                                     error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_QUOTE_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!store.StageQuoteResponseClaimCandidate(
        attempt.attempt_id, {4, 5, 6}, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_QUOTE_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!equivocation);

    ProviderAttempt differently_bound_candidate{attempt};
    differently_bound_candidate.quote_response_claim_candidate =
        wrong_request_quote;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(
                              differently_bound_candidate));
    }
    ProviderAttempt differently_bound_candidate_update{
        missing_candidate_update};
    differently_bound_candidate_update.quote_response_claim_candidate =
        wrong_request_quote;
    BOOST_CHECK(!store.UpdateAttempt(
        request_id, differently_bound_candidate_update, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_QUOTE_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!store.StageQuoteResponseClaimCandidate(
        attempt.attempt_id, {4, 5, 6}, 104, equivocation, error));
    BOOST_CHECK_EQUAL(
        error, "PAYMASTER_PERSISTED_QUOTE_CLAIM_CANDIDATE_CORRUPT");
    BOOST_CHECK(!equivocation);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(attempt));
    }

    BOOST_CHECK(!store.RecordPendingQuoteEquivocation(
        attempt.attempt_id, first_quote, wrong_request_quote, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_QUOTE_EQUIVOCATION");
    PaymasterEquivocationEvidence pending;
    BOOST_CHECK(store.GetPendingEquivocation(attempt.provider_id, pending,
                                             error) ==
                DatabaseReadStatus::NOT_FOUND);
    PaymasterProviderBlock absent;
    BOOST_CHECK(store.GetProviderBlock(attempt.provider_id, absent, error) ==
                DatabaseReadStatus::NOT_FOUND);

    BOOST_CHECK(!store.StageQuoteResponseClaimCandidate(
        attempt.attempt_id, {1, 2, 3}, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_QUOTE_CLAIM_CANDIDATE");
    BOOST_CHECK(!equivocation);
    BOOST_CHECK(!store.StageQuoteResponseClaimCandidate(
        attempt.attempt_id, wrong_genesis_quote, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_QUOTE_CLAIM_CANDIDATE");
    BOOST_CHECK(!equivocation);
    ProviderAttempt unpoisoned;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, unpoisoned));
    BOOST_CHECK(unpoisoned.quote_response_claim_candidate.empty());
    BOOST_CHECK(!store.StageQuoteResponseClaimCandidate(
        attempt.attempt_id, wrong_request_quote, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_QUOTE_CLAIM_CANDIDATE");
    BOOST_CHECK(!equivocation);

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_candidate = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.StageQuoteResponseClaimCandidate(
        attempt.attempt_id, first_quote, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_candidate);
    database.FailCommit();
    BOOST_CHECK(!store.StageQuoteResponseClaimCandidate(
        attempt.attempt_id, first_quote, 104, equivocation, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_candidate);

    BOOST_REQUIRE_MESSAGE(store.StageQuoteResponseClaimCandidate(
                              attempt.attempt_id, first_quote, 104,
                              equivocation, error),
                          error);
    BOOST_CHECK(!equivocation);
    ProviderAttempt candidate_attempt;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, candidate_attempt));
    BOOST_CHECK(candidate_attempt.quote_response_claim_candidate ==
                first_quote);
    BOOST_CHECK(candidate_attempt.signed_quote.empty());

    database.FailWriteAt(0);
    BOOST_REQUIRE_MESSAGE(store.StageQuoteResponseClaimCandidate(
                              attempt.attempt_id, first_quote, 250,
                              equivocation, error),
                          error);
    BOOST_CHECK(!equivocation);
    database.ClearFailureInjection();

    BOOST_REQUIRE_MESSAGE(store.StageQuoteResponseClaimCandidate(
                              attempt.attempt_id, second_quote, 250,
                              equivocation, error),
                          error);
    BOOST_CHECK(equivocation);
    PaymasterProviderBlock block;
    BOOST_REQUIRE(store.GetProviderBlock(attempt.provider_id, block, error) ==
                  DatabaseReadStatus::FOUND);
    BOOST_CHECK(block.kind == EquivocationKind::QUOTE);
    PaymasterEquivocationEvidence evidence;
    BOOST_REQUIRE(store.GetEquivocationEvidence(block.evidence_id, evidence));
    BOOST_CHECK(evidence.provider_id == attempt.provider_id);
    BOOST_CHECK((evidence.first_artifact_hash == Hash(first_quote) &&
                 evidence.second_artifact_hash == Hash(second_quote)) ||
                (evidence.first_artifact_hash == Hash(second_quote) &&
                 evidence.second_artifact_hash == Hash(first_quote)));

    ProviderAttempt unchanged;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, unchanged));
    BOOST_CHECK(unchanged.signed_quote.empty());
    BOOST_CHECK(unchanged.quote_response_claim_candidate == first_quote);
}

BOOST_AUTO_TEST_CASE(client_saved_quote_authentication_precedes_new_authority)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    std::string error;
    auto quoted = artifacts.attempt;
    quoted.state = AttemptState::QUOTED;
    quoted.user_signed_psbt.clear();
    quoted.accepted_client_manifest_id.SetNull();
    quoted.client_manifest_accepted_at = 0;
    quoted.quote_response_claim_candidate = quoted.signed_quote;
    session.state = SessionState::INPUTS_RESERVED;
    session.pending_phase = PendingPhase::NONE;
    ClientFeeLedger empty_ledger;
    empty_ledger.accounting_time_high_water = 101;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(quoted));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(empty_ledger));
        BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION,
            artifacts.user_input, session.request_id, session.session_id,
            ReservationRole::USER_DD, false, 101}));
    }
    auto& database = GetMockableDatabase(m_wallet);
    const auto before_acceptance = database.m_records;

    // A valid quote can be accepted, and the same approval is an exact replay.
    BOOST_REQUIRE_MESSAGE(store.AcceptClientAuthorization(session.request_id,
        quoted.attempt_id, quoted.client_manifest.manifest_id, 110, error), error);
    const auto accepted_rows = database.m_records;
    BOOST_REQUIRE_MESSAGE(store.AcceptClientAuthorization(session.request_id,
        quoted.attempt_id, quoted.client_manifest.manifest_id, 110, error), error);
    BOOST_CHECK(database.m_records == accepted_rows);
    uint256 commitment;
    BOOST_REQUIRE_MESSAGE(paymaster_app::GetValidatedClientAuthorizationCommitment(
        quoted, 110, commitment, error), error);
    BOOST_CHECK(commitment == quoted.client_manifest.manifest_id);

    // Damage only the saved quote signature after normal validation. Its
    // separately retained signed claim and exact payment manifest stay intact.
    PaymasterQuoteResponse damaged_response;
    SpanReader response_stream{::PROTOCOL_VERSION, quoted.signed_quote};
    response_stream >> damaged_response;
    BOOST_REQUIRE(response_stream.empty());
    BOOST_REQUIRE_EQUAL(damaged_response.quote.identity_signature.size(), 64U);
    damaged_response.quote.identity_signature.front() ^= 1;
    BOOST_REQUIRE(!quoted.provider_identity_key.VerifySchnorr(
        GetPaymasterQuoteSignatureHash(damaged_response.quote),
        damaged_response.quote.identity_signature));
    auto damaged = quoted;
    damaged.signed_quote = SerializePaymasterTestObject(damaged_response);
    BOOST_CHECK(damaged.quote_response_claim_candidate == quoted.signed_quote);
    database.m_records = before_acceptance;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(damaged));
    }
    const auto damaged_rows = database.m_records;
    BOOST_CHECK(!store.AcceptClientAuthorization(session.request_id,
        damaged.attempt_id, damaged.client_manifest.manifest_id, 110, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_AUTHORIZATION_ARTIFACT_CONFLICT");
    BOOST_CHECK(database.m_records == damaged_rows);
    commitment.SetNull();
    BOOST_CHECK(!paymaster_app::GetValidatedClientAuthorizationCommitment(
        damaged, 110, commitment, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_AUTHORIZATION_ARTIFACT_CONFLICT");
    BOOST_CHECK(commitment.IsNull());
    BOOST_CHECK(database.m_records == damaged_rows);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    BOOST_CHECK(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.IsLockedCoin(artifacts.user_input)));

    // Authentication has no current-time cutoff: an intact exact final is
    // still evidence after quote/retry expiry, without approving a new spend.
    database.m_records = accepted_rows;
    SetMockTime(artifacts.attempt.retry_until + 1);
    auto final_attempt = artifacts.attempt;
    final_attempt.state = AttemptState::MEMPOOL;
    final_attempt.final_txid = CTransaction{artifacts.final_transaction}.GetHash();
    final_attempt.final_transaction = SerializePaymasterTestObject(artifacts.final_transaction);
    CMutableTransaction validated;
    BOOST_REQUIRE_MESSAGE(ValidateClientFinalForExecution(final_attempt,
        CTransaction{artifacts.final_transaction}.GetWitnessHash(), validated, error), error);
    BOOST_CHECK(SerializePaymasterTestObject(validated) == final_attempt.final_transaction);
    BOOST_CHECK(!store.AcceptClientAuthorization(session.request_id,
        quoted.attempt_id, quoted.client_manifest.manifest_id, GetTime(), error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_AUTHORIZATION_EXPIRED");
    BOOST_CHECK(database.m_records == accepted_rows);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
}

BOOST_AUTO_TEST_CASE(client_result_is_atomic_monotonic_and_final_artifacts_are_immutable)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440007";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                                            session, error) == CreatePaymasterSessionResult::CREATED);

    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(
                              m_wallet, session, request_id, uint256S("51"),
                              101, artifacts, error),
                          error);
    ProviderAttempt& attempt = artifacts.attempt;
    CMutableTransaction& transaction = artifacts.final_transaction;
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store,
        request_id, {{artifacts.user_input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    session.attempt_ids.push_back(attempt.attempt_id);
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
    session.updated_at = 101;

    ClientSafetyPolicy client_policy;
    client_policy.maximum_service_fee_per_transaction = DDCents{0};
    client_policy.maximum_service_fee_per_day = DDCents{0};
    client_policy.updated_at = 100;
    ClientFeeLedger client_fee_ledger;
    client_fee_ledger.accounting_time_high_water = 100;
    BOOST_REQUIRE(ReserveClientFee(
        client_fee_ledger, client_policy, attempt.commit_key,
        DDCents{0}, 101, error));
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        BOOST_REQUIRE(batch.WritePaymasterClientSafetyPolicy(client_policy));
        BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(client_fee_ledger));
    }
    BOOST_CHECK(!m_wallet.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION));

    PaymasterResult result;
    result.genesis_hash = artifacts.genesis_hash;
    result.provider_id = attempt.provider_id;
    result.commit_key = attempt.commit_key;
    result.result_sequence = 1;
    result.status = PaymasterResultStatus::FINAL_COMMITTED;
    result.txid = attempt.unsigned_txid;
    result.raw_transaction_hash = CTransaction{transaction}.GetWitnessHash();
    result.final_transaction = transaction;
    result.updated_at = 102;
    const auto sign_result = [&](PaymasterResult& signed_result) {
        signed_result.identity_signature.assign(64, 0);
        BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
            GetPaymasterResultSignatureHash(signed_result),
            signed_result.identity_signature, nullptr, uint256{}));
    };
    sign_result(result);

    auto& database = GetMockableDatabase(m_wallet);
    DataStream result_key_stream;
    result_key_stream << std::make_pair(DBKeys::PAYMASTER_RESULT,
                                        attempt.commit_key);
    const SerializeData result_key{result_key_stream.begin(),
                                   result_key_stream.end()};
    database.m_records[result_key] = SerializeData{std::byte{0xff}};
    const MockableData with_corrupt_result = database.m_records;
    database.ClearFailureInjection();
    BOOST_CHECK(!store.StoreClientResult(
        result, result.genesis_hash, attempt.attempt_id, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PERSISTED_RESULT_CORRUPT");
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    BOOST_CHECK(database.m_records == with_corrupt_result);
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        PaymasterResult unreadable;
        BOOST_CHECK(!batch.ReadPaymasterResult(attempt.commit_key, unreadable));
        BOOST_CHECK(batch.HasPaymasterResult(attempt.commit_key));
    }
    database.m_records.erase(result_key);

    const MockableData before_result = database.m_records;
    const auto check_atomic_state_unchanged = [&] {
        BOOST_CHECK(database.m_records == before_result);
        BOOST_CHECK(!m_wallet.IsWalletFlagSet(
            WALLET_FLAG_PAYMASTER_AUTHORIZATION));
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        ClientFeeLedger persisted_ledger;
        BOOST_REQUIRE(batch.ReadPaymasterClientFeeLedger(persisted_ledger));
        BOOST_REQUIRE_EQUAL(persisted_ledger.reservations.size(), 1U);
        BOOST_CHECK(persisted_ledger.reservations.front().state ==
                    BudgetReservationState::RESERVED);
        InputReservation persisted_reservation;
        BOOST_REQUIRE(batch.ReadPaymasterReservation(
            artifacts.user_input, persisted_reservation));
        BOOST_CHECK(!persisted_reservation.authorization_may_exist);
    };
    constexpr size_t transactional_writes{7};
    for (size_t failing_write = 0; failing_write < transactional_writes;
         ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!store.StoreClientResult(result, result.genesis_hash, attempt.attempt_id, 102, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        database.ClearFailureInjection();
        check_atomic_state_unchanged();
    }
    database.FailCommit();
    BOOST_CHECK(!store.StoreClientResult(result, result.genesis_hash, attempt.attempt_id, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    check_atomic_state_unchanged();

    // The seven durable updates include the wallet flag. Keeping the next
    // write armed proves the post-commit RAM publication performs no second
    // database write.
    database.FailWriteAt(transactional_writes);
    BOOST_REQUIRE(store.StoreClientResult(
        result, result.genesis_hash, attempt.attempt_id, 102, error));
    BOOST_CHECK_EQUAL(database.m_write_count, transactional_writes);
    BOOST_CHECK(m_wallet.IsWalletFlagSet(
        WALLET_FLAG_PAYMASTER_AUTHORIZATION));
    database.ClearFailureInjection();

    DataStream flags_key_stream;
    flags_key_stream << DBKeys::FLAGS;
    const SerializeData flags_key{flags_key_stream.begin(),
                                  flags_key_stream.end()};
    const auto flags_record = database.m_records.find(flags_key);
    BOOST_REQUIRE(flags_record != database.m_records.end());
    CDataStream flags_value{SER_DISK, CLIENT_VERSION};
    flags_value.write(flags_record->second);
    uint64_t persisted_wallet_flags{0};
    flags_value >> persisted_wallet_flags;
    BOOST_CHECK((persisted_wallet_flags &
                 WALLET_FLAG_PAYMASTER_AUTHORIZATION) != 0);

    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        ClientFeeLedger persisted_ledger;
        BOOST_REQUIRE(batch.ReadPaymasterClientFeeLedger(persisted_ledger));
        BOOST_REQUIRE_EQUAL(persisted_ledger.reservations.size(), 1U);
        BOOST_CHECK(persisted_ledger.reservations.front().state ==
                    BudgetReservationState::SPENT);
        InputReservation persisted_reservation;
        BOOST_REQUIRE(batch.ReadPaymasterReservation(
            artifacts.user_input, persisted_reservation));
        BOOST_CHECK(persisted_reservation.authorization_may_exist);
    }

    const MockableData after_result = database.m_records;
    PaymasterResult conflicting_sequence = result;
    ++conflicting_sequence.updated_at;
    sign_result(conflicting_sequence);
    BOOST_CHECK(store.StoreClientResultWithDisposition(conflicting_sequence, result.genesis_hash,
        attempt.attempt_id, 103, error) == PaymasterStore::ClientResultDisposition::REMOTE_CONFLICT);
    BOOST_CHECK(database.m_records == after_result);

    database.FailWriteAt(0);
    BOOST_CHECK(store.StoreClientResult(
        result, result.genesis_hash, attempt.attempt_id, 102, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == after_result);

    PaymasterResult persisted;
    BOOST_REQUIRE(store.GetProviderResult(attempt.commit_key, persisted));
    BOOST_REQUIRE(persisted.txid);
    BOOST_REQUIRE(result.txid);
    BOOST_CHECK_EQUAL(*persisted.txid, *result.txid);
    BOOST_CHECK(persisted.status == PaymasterResultStatus::FINAL_COMMITTED);
    ProviderAttempt persisted_attempt;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, persisted_attempt));
    BOOST_CHECK(persisted_attempt.state == AttemptState::PROVIDER_SIGNED);
    BOOST_CHECK_EQUAL(persisted_attempt.final_txid, attempt.unsigned_txid);
    CDataStream final_stream{SER_NETWORK, ::PROTOCOL_VERSION};
    final_stream << transaction;
    const auto final_bytes = MakeUCharSpan(final_stream);
    BOOST_CHECK(persisted_attempt.final_transaction ==
                std::vector<unsigned char>(final_bytes.begin(), final_bytes.end()));
    PaymentSession persisted_session;
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, persisted_session));
    BOOST_CHECK_EQUAL(persisted_session.final_txid, attempt.unsigned_txid);
    BOOST_CHECK(persisted_session.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(persisted_session.pending_phase == PendingPhase::PROVIDER_SIGNED_KNOWN);
    UserAuthorizationRecord persisted_authorization;
    BOOST_REQUIRE(store.GetUserAuthorization(attempt.commit_key, persisted_authorization));
    BOOST_CHECK_EQUAL(persisted_authorization.canonical_psbt_hash,
                      Hash(attempt.user_signed_psbt));

    PaymasterResult rejected = result;
    rejected.result_sequence = 2;
    rejected.status = PaymasterResultStatus::REJECTED;
    rejected.txid.reset();
    rejected.raw_transaction_hash.reset();
    rejected.final_transaction.reset();
    rejected.updated_at = 103;
    sign_result(rejected);
    BOOST_CHECK(!store.StoreClientResult(rejected, rejected.genesis_hash, attempt.attempt_id, 103, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_RESULT_SEQUENCE_REGRESSION");

    CMutableTransaction conflicting_transaction = transaction;
    conflicting_transaction.vin[0].scriptWitness.stack = {{0x02}};
    BOOST_CHECK_EQUAL(CTransaction{conflicting_transaction}.GetHash(), attempt.unsigned_txid);
    BOOST_CHECK(CTransaction{conflicting_transaction}.GetWitnessHash() !=
                CTransaction{transaction}.GetWitnessHash());
    PaymasterResult conflicting = result;
    conflicting.result_sequence = 2;
    conflicting.raw_transaction_hash = CTransaction{conflicting_transaction}.GetWitnessHash();
    conflicting.final_transaction = conflicting_transaction;
    conflicting.updated_at = 104;
    sign_result(conflicting);
    BOOST_CHECK(!store.StoreClientResult(conflicting, conflicting.genesis_hash,
                                         attempt.attempt_id, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_FINAL_TX_CONFLICT");

    PaymasterResult broadcast = result;
    broadcast.result_sequence = 2;
    broadcast.status = PaymasterResultStatus::BROADCAST_ATTEMPTED;
    broadcast.updated_at = 105;
    sign_result(broadcast);
    BOOST_REQUIRE(store.StoreClientResult(broadcast, broadcast.genesis_hash,
                                          attempt.attempt_id, 105, error));
    BOOST_REQUIRE(store.GetProviderResult(attempt.commit_key, persisted));
    BOOST_CHECK(persisted.status == PaymasterResultStatus::BROADCAST_ATTEMPTED);
    BOOST_CHECK_EQUAL(persisted.result_sequence, 2U);

    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ReadPaymasterSession(request_id, persisted_session));
        persisted_session.state = SessionState::CONFIRMED;
        persisted_session.pending_phase = PendingPhase::NONE;
        BOOST_REQUIRE(batch.WritePaymasterSession(persisted_session));
    }
    rejected.result_sequence = 3;
    rejected.updated_at = 106;
    sign_result(rejected);
    BOOST_CHECK(!store.StoreClientResult(rejected, rejected.genesis_hash,
                                         attempt.attempt_id, 106, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_RESULT_SEQUENCE_REGRESSION");
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, persisted_session));
    BOOST_CHECK(persisted_session.state == SessionState::CONFIRMED);
    BOOST_REQUIRE(store.GetProviderResult(attempt.commit_key, persisted));
    BOOST_CHECK(persisted.status == PaymasterResultStatus::BROADCAST_ATTEMPTED);
    BOOST_CHECK_EQUAL(persisted.result_sequence, 2U);
}

BOOST_AUTO_TEST_CASE(manifestless_client_final_exact_replay_is_rejected_read_only)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-44665544000b";
    BOOST_REQUIRE(store.CreateOrJoinSession(
                      request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                      session, error) == CreatePaymasterSessionResult::CREATED);

    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(
                              m_wallet, session, request_id, uint256S("7b"),
                              101, artifacts, error),
                          error);
    ProviderAttempt& attempt = artifacts.attempt;
    const ClientAuthorizationManifest current_manifest{
        attempt.client_manifest};
    const CTransaction final_transaction{artifacts.final_transaction};
    const std::vector<unsigned char> final_bytes =
        SerializePaymasterTestObject(artifacts.final_transaction);

    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store,
        request_id, {{artifacts.user_input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    session.attempt_ids = {attempt.attempt_id};
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
    session.updated_at = 101;

    // Model an old durable attempt that predates manifest acceptance. A new
    // remote result must never be allowed to turn this into fresh authority.
    attempt.client_manifest = ClientAuthorizationManifest{};
    attempt.accepted_client_manifest_id.SetNull();
    attempt.client_manifest_accepted_at = 0;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
    }

    PaymasterResult result;
    result.genesis_hash = artifacts.genesis_hash;
    result.provider_id = attempt.provider_id;
    result.commit_key = attempt.commit_key;
    result.result_sequence = 1;
    result.status = PaymasterResultStatus::FINAL_COMMITTED;
    result.txid = final_transaction.GetHash();
    result.raw_transaction_hash = final_transaction.GetWitnessHash();
    result.final_transaction = artifacts.final_transaction;
    result.updated_at = 102;
    const auto sign_result = [&](PaymasterResult& signed_result) {
        signed_result.identity_signature.assign(64, 0);
        BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
            GetPaymasterResultSignatureHash(signed_result),
            signed_result.identity_signature, nullptr, uint256{}));
    };
    sign_result(result);

    auto& database = GetMockableDatabase(m_wallet);
    MockableData before_rejected = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.StoreClientResult(
        result, result.genesis_hash, attempt.attempt_id, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED");
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_rejected);

    // A current manifest is also insufficient until its exact acceptance has
    // been durably committed by the client wallet.
    attempt.client_manifest = current_manifest;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
    }
    before_rejected = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.StoreClientResult(
        result, result.genesis_hash, attempt.attempt_id, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED");
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_rejected);

    // Seed an exact result/attempt/session triple without current durable
    // authorization. Exact replay must not synthesize authorization state.
    attempt.client_manifest = ClientAuthorizationManifest{};
    attempt.state = AttemptState::PROVIDER_SIGNED;
    attempt.final_txid = final_transaction.GetHash();
    attempt.final_transaction = final_bytes;
    attempt.updated_at = 102;
    session.pending_phase = PendingPhase::PROVIDER_SIGNED_KNOWN;
    session.final_txid = final_transaction.GetHash();
    session.updated_at = 102;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        BOOST_REQUIRE(batch.WritePaymasterResult(result, false));
    }

    const MockableData before_exact_replay = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.StoreClientResult(
        result, result.genesis_hash, attempt.attempt_id, 103, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED");
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_exact_replay);
    UserAuthorizationRecord authorization;
    BOOST_CHECK(!store.GetUserAuthorization(attempt.commit_key, authorization));
    ProviderAttempt persisted_attempt;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, persisted_attempt));
    BOOST_CHECK(persisted_attempt.client_manifest.manifest_id.IsNull());
    BOOST_CHECK(persisted_attempt.accepted_client_manifest_id.IsNull());
    BOOST_CHECK_EQUAL(persisted_attempt.client_manifest_accepted_at, 0);

    // A validly signed follow-up is likewise unable to create authority.
    PaymasterResult follow_up{result};
    follow_up.result_sequence = 2;
    follow_up.status = PaymasterResultStatus::BROADCAST_ATTEMPTED;
    follow_up.updated_at = 104;
    sign_result(follow_up);
    database.FailWriteAt(0);
    BOOST_CHECK(!store.StoreClientResult(
        follow_up, follow_up.genesis_hash, attempt.attempt_id, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_AUTHORIZATION_NOT_ACCEPTED");
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_exact_replay);
}

BOOST_AUTO_TEST_CASE(client_recovery_fee_repair_is_atomic_and_reorg_safe)
{
    ScopedRecoveryMockTime time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    const auto recovery_tx = SeedLegacyClientRecovery(m_wallet, session, artifacts);
    std::string error;
    auto& database = GetMockableDatabase(m_wallet);
    const MockableData legacy_rows = database.m_records;
    for (const bool missing : {false, true}) {
        database.m_records = legacy_rows;
        const int64_t repair_time = missing ? 90000 : 105;
        if (missing) {
            LOCK(m_wallet.cs_wallet);
            ClientFeeLedger ledger;
            BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterClientFeeLedger(ledger));
            ledger.reservations.clear(); // The prematurely released row aged out.
            BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterClientFeeLedger(ledger));
            ClientSafetyPolicy tightened;
            BOOST_REQUIRE(GetPaymasterClientSafetyPolicy(m_wallet, tightened));
            tightened.maximum_service_fee_per_transaction = DDCents{0};
            tightened.maximum_service_fee_per_day = DDCents{0};
            BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(m_wallet, tightened, 105, error));
        }
        CheckPaymasterWriteFailures(m_wallet, 2,
            [&](std::string& failure) {
                return store.ReconcileFinalTransaction(CTransaction{recovery_tx}, 0, false, repair_time, failure);
            }, [&] { BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input)); });
        BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{recovery_tx}, 0, false, repair_time, error), error);
        ClientFeeLedger ledger;
        BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, ledger));
        BOOST_REQUIRE_EQUAL(ledger.reservations.size(), 1U);
        BOOST_CHECK(ledger.reservations.front().state == BudgetReservationState::RESERVED);
        BOOST_CHECK_EQUAL(ledger.reservations.front().service_fee.value, 100);
        ClientSafetyPolicy policy;
        BOOST_REQUIRE(GetPaymasterClientSafetyPolicy(m_wallet, policy));
        BOOST_CHECK_EQUAL(policy.maximum_service_fee_per_day.value, missing ? 0 : 100);
        // Probe the original cap on a copy; a tightened saved cap stays zero.
        policy.maximum_service_fee_per_transaction = DDCents{100};
        policy.maximum_service_fee_per_day = DDCents{100};
        BOOST_CHECK(!ReserveClientFee(ledger, policy, uint256S("b2"), DDCents{1}, repair_time + 1, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_DAILY_FEE_LIMIT_EXCEEDED");
        const MockableData repaired_rows = database.m_records;
        database.FailWriteAt(0);
        BOOST_CHECK(store.ReconcileFinalTransaction(CTransaction{recovery_tx}, 0, false, repair_time + 1, error));
        BOOST_CHECK_EQUAL(database.m_write_count, 0U);
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == repaired_rows);
    }
    // The repair also works on reopened persisted rows, before any new quote.
    database.m_records = legacy_rows;
    wallet::CWallet reopened{m_node.chain.get(), "legacy-recovery-fee", DuplicateMockDatabase(m_wallet.GetDatabase())};
    PaymasterStore reopened_store{reopened};
    BOOST_REQUIRE_MESSAGE(reopened_store.ReconcileFinalTransaction(CTransaction{recovery_tx}, 0, false, 105, error), error);
    ClientFeeLedger reopened_ledger;
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(reopened, reopened_ledger));
    BOOST_CHECK(reopened_ledger.reservations.front().state == BudgetReservationState::RESERVED);
    // Corrupt historical evidence must not fabricate a replacement liability.
    database.m_records = legacy_rows;
    auto invalid = artifacts.attempt;
    invalid.client_manifest.service_fee = DDCents{101};
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(invalid));
    }
    const auto corrupt_rows = database.m_records;
    BOOST_CHECK(!store.ReconcileFinalTransaction(CTransaction{recovery_tx}, 0, false, 105, error));
    BOOST_CHECK(database.m_records == corrupt_rows);
}

BOOST_FIXTURE_TEST_CASE(provider_first_recovery_after_spent_fee_pruning, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{100};
    PaymentSession session;
    ValidClientResultArtifacts payment;
    SeedResultlessClientPayment(m_wallet, "550e8400-e29b-41d4-a716-4466554400f7",
        session, payment, DDCents{100}, CollaborativeSigningOrder::PROVIDER_FIRST);
    ClientSafetyPolicy policy;
    ClientFeeLedger ledger;
    std::string error;
    BOOST_REQUIRE(GetPaymasterClientSafetyPolicy(m_wallet, policy));
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, ledger));
    BOOST_REQUIRE_EQUAL(ledger.reservations.size(), 1U);
    BOOST_REQUIRE(ledger.reservations.front().state == BudgetReservationState::SPENT);
    const int64_t now = 101 + PROVIDER_BUDGET_WINDOW_SECONDS + 1;
    const auto recovery_key = uint256S("f701");
    BOOST_CHECK(!ReserveClientFee(ledger, policy, recovery_key, DDCents{5}, now - 1, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_DAILY_FEE_LIMIT_EXCEEDED");
    SetMockTime(now);
    BOOST_REQUIRE_MESSAGE(ReserveClientFee(ledger, policy, recovery_key, DDCents{5}, now, error), error);
    BOOST_REQUIRE_MESSAGE(SpendClientFee(ledger, recovery_key, now, error), error);
    BOOST_REQUIRE_EQUAL(ledger.reservations.size(), 1U);
    BOOST_REQUIRE(ledger.reservations.front().commit_key == recovery_key);
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterClientFeeLedger(ledger));
    const auto recovery = SeedRecoveryAfterSignedPayment(m_wallet, session, payment, now);
    const auto verify = [&](wallet::CWallet& wallet) {
        ClientFeeLedger fees;
        BOOST_REQUIRE(GetPaymasterClientFeeLedger(wallet, fees));
        BOOST_CHECK(SerializePaymasterTestObject(fees) == SerializePaymasterTestObject(ledger));
        // A later order scans every signed recovery before reserving a fee.
        LOCK(wallet.cs_wallet);
        WalletBatch batch{wallet.GetDatabase()};
        bool changed{false};
        BOOST_REQUIRE_MESSAGE(paymaster_store::internal::RestoreClientRecoveryFeeReservations(
            batch, fees, now, changed, error), error);
        BOOST_CHECK(!changed);
        BOOST_REQUIRE_MESSAGE(ReserveClientFee(fees, policy, uint256S("f702"), DDCents{95}, now, error), error);
    };
    wallet::CWallet reopened{m_node.chain.get(), "provider-first-recovery", DuplicateMockDatabase(m_wallet.GetDatabase())};
    verify(reopened);

    // The full PSBT must still agree with the exact persisted final.
    auto invalid = payment.attempt;
    auto changed_final = payment.final_transaction;
    changed_final.vin[1].scriptWitness.stack.at(0).at(0) ^= 1;
    invalid.final_transaction = SerializePaymasterTestObject(changed_final);
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(invalid));
    const auto damaged = GetMockableDatabase(m_wallet).m_records;
    PaymasterStore store{m_wallet};
    BOOST_CHECK(!store.ReconcileFinalTransaction(CTransaction{recovery}, 0, false, now, error));
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == damaged);
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(payment.attempt));
    for (const int depth : {1, 0, DEFAULT_REORG_SAFETY_DEPTH}) {
        SetFinalWalletObservation(m_wallet, recovery, depth);
        BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{recovery}, depth, false, now, error), error);
        BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
        BOOST_CHECK(session.state == (depth ? SessionState::CANCELED_SAFE : SessionState::PENDING_PROVIDER));
        BOOST_CHECK_EQUAL(IsPaymasterInputReserved(m_wallet, payment.user_input), depth < DEFAULT_REORG_SAFETY_DEPTH);
        verify(m_wallet);
    }
}

BOOST_AUTO_TEST_CASE(client_legacy_recovery_fee_blocks_new_authorization)
{
    ScopedRecoveryMockTime time{100};
    PaymasterStore store{m_wallet};
    PaymentSession old_session;
    ValidClientResultArtifacts old;
    SeedLegacyClientRecovery(m_wallet, old_session, old);
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-4466554400b2";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER,
        105, session, error) == CreatePaymasterSessionResult::CREATED);
    ValidClientResultArtifacts next;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(m_wallet, session, request_id,
        uint256S("b2"), 105, next, error, nullptr, true, true, DDCents{100}), error);
    next.attempt.state = AttemptState::QUOTED;
    next.attempt.user_signed_psbt.clear();
    next.attempt.accepted_client_manifest_id.SetNull();
    next.attempt.client_manifest_accepted_at = 0;
    session.attempt_ids = {next.attempt.attempt_id};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        BOOST_REQUIRE(batch.WritePaymasterAttempt(next.attempt));
    }
    const auto before = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!store.AcceptClientAuthorization(request_id, next.attempt.attempt_id,
        next.attempt.client_manifest.manifest_id, 106, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_DAILY_FEE_LIMIT_EXCEEDED");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
}

BOOST_FIXTURE_TEST_CASE(client_legacy_recovery_fee_allows_confirmed_original, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{1000};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedLegacyClientRecovery(m_wallet, session, artifacts);
    // After the reorg the original payment wins, even without a provider reply.
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, DEFAULT_REORG_SAFETY_DEPTH);
    LOCK(m_wallet.cs_wallet);
    std::string error;
    bool completed{false};
    BOOST_CHECK(!m_wallet.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION));
    // This historical fixture also needs the authorization flag migration:
    // attempt, session, fee ledger, and wallet flags share the same commit.
    CheckPaymasterWriteFailures(m_wallet, 4,
        [&](std::string& failure) {
            return store.CompleteClientConfirmedPayment(session.request_id,
                artifacts.attempt.attempt_id, 1000, completed, failure);
        }, [&] { BOOST_CHECK(!completed); });
    // Periodic maintenance must discover the winning original even while the
    // stored session still says CANCELED_SAFE from the disconnected recovery.
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalSessionsAtTip(1000, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::CONFIRMED);
    BOOST_CHECK(m_wallet.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION));
    ClientFeeLedger ledger;
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, ledger));
    BOOST_REQUIRE_EQUAL(ledger.reservations.size(), 1U);
    BOOST_CHECK(ledger.reservations.front().state == BudgetReservationState::SPENT);
    BOOST_CHECK_EQUAL(ledger.reservations.front().service_fee.value, 100);
}

BOOST_AUTO_TEST_CASE(client_legacy_recovery_fee_allows_late_provider_result)
{
    ScopedRecoveryMockTime time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedLegacyClientRecovery(m_wallet, session, artifacts);
    LOCK(m_wallet.cs_wallet);
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::PENDING_NETWORK;
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterSession(session));
    PaymasterResult result;
    result.genesis_hash = artifacts.genesis_hash;
    result.provider_id = artifacts.attempt.provider_id;
    result.commit_key = artifacts.attempt.commit_key;
    result.result_sequence = 1;
    result.status = PaymasterResultStatus::FINAL_COMMITTED;
    const CTransaction transaction{artifacts.final_transaction};
    result.txid = transaction.GetHash();
    result.raw_transaction_hash = transaction.GetWitnessHash();
    result.final_transaction = artifacts.final_transaction;
    result.updated_at = 105;
    result.identity_signature.assign(64, 0);
    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
        GetPaymasterResultSignatureHash(result), result.identity_signature, nullptr, uint256{}));
    std::string error;
    BOOST_REQUIRE_MESSAGE(store.StoreClientResult(result, result.genesis_hash,
        artifacts.attempt.attempt_id, 105, error), error);
    ClientFeeLedger ledger;
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, ledger));
    BOOST_REQUIRE_EQUAL(ledger.reservations.size(), 1U);
    BOOST_CHECK(ledger.reservations.front().state == BudgetReservationState::SPENT);
    const auto before_replay = GetMockableDatabase(m_wallet).m_records;
    BOOST_REQUIRE_MESSAGE(store.StoreClientResult(result, result.genesis_hash,
        artifacts.attempt.attempt_id, 106, error), error);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before_replay);
}

BOOST_AUTO_TEST_CASE(user_first_replay_after_spent_fee_pruning)
{
    ScopedRecoveryMockTime time{100};
    PaymentSession session;
    ValidClientResultArtifacts payment;
    SeedResultlessClientPayment(m_wallet, "550e8400-e29b-41d4-a716-4466554400f8", session, payment, DDCents{100});
    PaymasterStore store{m_wallet};
    const auto& attempt = payment.attempt;
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION, payment.user_input,
        session.request_id, session.session_id, ReservationRole::USER_DD, true, 101}));
    auto result = MakeClientViewResult(payment);
    result.status = PaymasterResultStatus::FINAL_COMMITTED;
    result.txid = CTransaction{payment.final_transaction}.GetHash();
    result.raw_transaction_hash = CTransaction{payment.final_transaction}.GetWitnessHash();
    result.final_transaction = payment.final_transaction;
    BOOST_REQUIRE(payment.provider_identity_key.SignSchnorr(
        GetPaymasterResultSignatureHash(result), result.identity_signature, nullptr, uint256{}));
    std::string error;
    const auto receive = [&](int64_t now) {
        return store.StoreClientResult(result, result.genesis_hash, attempt.attempt_id, now, error);
    };
    const int64_t later = 102 + PROVIDER_BUDGET_WINDOW_SECONDS + 1;
    ClientSafetyPolicy policy;
    ClientFeeLedger ledger;
    BOOST_REQUIRE(batch.ReadPaymasterClientSafetyPolicy(policy));
    BOOST_REQUIRE(batch.ReadPaymasterClientFeeLedger(ledger));
    // Missing authority cannot be repaired by an incoming final, even with
    // an old signature and an advanced ledger clock.
    ClientFeeLedger missing;
    missing.accounting_time_high_water = later;
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(missing));
    const auto before = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!receive(later));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(ledger));
    BOOST_REQUIRE_MESSAGE(receive(102), error);
    BOOST_REQUIRE(batch.ReadPaymasterClientFeeLedger(ledger));
    BOOST_REQUIRE_EQUAL(ledger.reservations.size(), 1U);
    BOOST_REQUIRE(ledger.reservations.front().state == BudgetReservationState::SPENT);
    // Wall-clock age alone is insufficient if the ledger could not have
    // pruned this debit yet.
    missing.accounting_time_high_water = ledger.accounting_time_high_water;
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(missing));
    BOOST_CHECK(!receive(later));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_FEE_RESERVATION_MISSING");
    BOOST_REQUIRE_MESSAGE(ReserveClientFee(ledger, policy, uint256S("f802"), DDCents{100}, later, error), error);
    BOOST_REQUIRE_EQUAL(ledger.reservations.size(), 1U);
    BOOST_REQUIRE(ledger.reservations.front().commit_key == uint256S("f802"));
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(ledger));
    const auto aged = GetMockableDatabase(m_wallet).m_records;
    BOOST_REQUIRE_MESSAGE(receive(later), error);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == aged);
    result.identity_signature.front() ^= 1;
    BOOST_CHECK(!receive(later));
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == aged);
}

BOOST_FIXTURE_TEST_CASE(client_confirmed_payment_without_provider_result, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440089";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE,
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(m_wallet, session, request_id,
        uint256S("89"), 101, artifacts, error, nullptr, true), error);
    auto attempt = artifacts.attempt;
    session.attempt_ids = {attempt.attempt_id};
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
    session.updated_at = 101;
    ClientSafetyPolicy policy;
    policy.maximum_service_fee_per_transaction = DDCents{0};
    policy.maximum_service_fee_per_day = DDCents{0};
    policy.updated_at = 100;
    ClientFeeLedger ledger;
    ledger.accounting_time_high_water = 100;
    BOOST_REQUIRE_MESSAGE(ReserveClientFee(ledger, policy, attempt.commit_key, DDCents{0}, 101, error), error);
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
    BOOST_REQUIRE(batch.WritePaymasterSession(session));
    BOOST_REQUIRE(batch.WritePaymasterClientSafetyPolicy(policy));
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(ledger));
    bool completed{false};
    // Neither absent nor shallow observations authorize completion.
    BOOST_REQUIRE(store.CompleteClientConfirmedPayment(request_id, attempt.attempt_id, 1000, completed, error));
    BOOST_CHECK(!completed);
    const auto transaction = MakeTransactionRef(artifacts.final_transaction);
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, 1);
    BOOST_REQUIRE(store.CompleteClientConfirmedPayment(request_id, attempt.attempt_id, 1000, completed, error));
    BOOST_CHECK(!completed);
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, DEFAULT_REORG_SAFETY_DEPTH);
    const auto before = GetMockableDatabase(m_wallet).m_records;
    const auto active_state = m_wallet.mapWallet.at(transaction->GetHash()).m_state;
    auto stale_state = *m_wallet.mapWallet.at(transaction->GetHash()).state<TxStateConfirmed>();
    stale_state.confirmed_block_hash = uint256S("a2");
    m_wallet.mapWallet.at(transaction->GetHash()).m_state = stale_state;
    BOOST_CHECK(!store.CompleteClientConfirmedPayment(request_id, attempt.attempt_id, 1000, completed, error));
    BOOST_CHECK(!completed);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    m_wallet.mapWallet.at(transaction->GetHash()).m_state = active_state;
    CMutableTransaction wrong_witness{*transaction};
    wrong_witness.vin[0].scriptWitness.stack[0][0] ^= 1;
    m_wallet.mapWallet.at(transaction->GetHash()).tx = MakeTransactionRef(wrong_witness);
    BOOST_CHECK(!store.CompleteClientConfirmedPayment(request_id, attempt.attempt_id, 1000, completed, error));
    BOOST_CHECK(!completed);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    m_wallet.mapWallet.at(transaction->GetHash()).tx = transaction;
    for (size_t fail_at : {0U, 1U, 2U}) {
        GetMockableDatabase(m_wallet).FailWriteAt(fail_at);
        BOOST_CHECK(!store.CompleteClientConfirmedPayment(request_id, attempt.attempt_id, 1000, completed, error));
        GetMockableDatabase(m_wallet).ClearFailureInjection();
        BOOST_CHECK(!completed);
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    }
    // Historical consent remains sufficient to observe an already mined exact
    // transaction even after its retry/signing deadline; no new signature exists.
    BOOST_REQUIRE_MESSAGE(store.CompleteClientConfirmedPayment(request_id, attempt.attempt_id, 1000, completed, error), error);
    BOOST_CHECK(completed);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    BOOST_CHECK(session.state == SessionState::CONFIRMED);
    PaymasterSessionObservation observation;
    BOOST_REQUIRE_MESSAGE(store.GetSessionObservation(session, observation, error), error);
    BOOST_CHECK(observation.PaymentConfirmed(session.state));
    // A terminal session must not turn an old native block binding into a
    // receipt while a disconnect notification is delayed.
    m_wallet.mapWallet.at(transaction->GetHash()).m_state = stale_state;
    BOOST_REQUIRE_MESSAGE(store.GetSessionObservation(session, observation, error), error);
    BOOST_CHECK(!observation.PaymentConfirmed(session.state));
    BOOST_CHECK_EQUAL(observation.payment.confirmations, 0);
    m_wallet.mapWallet.at(transaction->GetHash()).m_state = active_state;
    BOOST_CHECK(!batch.HasPaymasterResult(attempt.commit_key));
    BOOST_REQUIRE(batch.ReadPaymasterClientFeeLedger(ledger));
    BOOST_CHECK(ledger.reservations.front().state == BudgetReservationState::SPENT);
    std::vector<CTransactionRef> broadcasts;
    BOOST_REQUIRE(store.ListClientDurableFinalTransactions(broadcasts, error));
    BOOST_CHECK(broadcasts.empty());
    PaymasterReliabilityRecord reliability;
    BOOST_REQUIRE(store.GetProviderReliability(attempt.provider_id, reliability));
    BOOST_CHECK_EQUAL(SummarizeReliability(reliability, 1000).successful_attempts, 1U);
}

BOOST_FIXTURE_TEST_CASE(client_tip_reconciles_payment_without_provider_reply, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{1000};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedResultlessClientPayment(m_wallet, "550e8400-e29b-41d4-a716-446655440098", session, artifacts);
    std::string error;
    BOOST_REQUIRE(store.ReconcileFinalSessionsAtTip(1000, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::PENDING_PROVIDER);
    const auto transaction = MakeTransactionRef(artifacts.final_transaction);
    {
        LOCK(m_wallet.cs_wallet);
        CMutableTransaction different_spender{*transaction};
        different_spender.vout[2].nValue -= 1;
        m_wallet.SetLastBlockProcessed(DEFAULT_REORG_SAFETY_DEPTH, uint256S("a2"));
        BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(different_spender),
            TxStateConfirmed{uint256S("a1"), 1, 0}));
    }
    BOOST_REQUIRE(store.ReconcileFinalSessionsAtTip(1000, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.final_txid.IsNull());
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, 0, true);
    BOOST_REQUIRE(store.ReconcileFinalSessionsAtTip(1000, error));
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION,
        artifacts.user_input, session.request_id, session.session_id, ReservationRole::USER_DD, true, 101}));
    BOOST_REQUIRE(batch.WritePaymasterLockedUTXO(artifacts.user_input));
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.LockPaymasterCoin(artifacts.user_input));
    m_wallet.EnsureDDWallet();
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, 1);
    // A missing result must not turn change into income. A failed display
    // write leaves the payment and its reservations available for retry.
    auto& database = GetMockableDatabase(m_wallet);
    const auto signed_state = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(store.ReconcileFinalSessionsAtTip(1000, error));
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == signed_state);
    BOOST_REQUIRE(store.ReconcileFinalSessionsAtTip(1000, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.final_txid.IsNull());
    DDTransaction row;
    BOOST_REQUIRE(batch.ReadDDTransaction(transaction->GetHash(), row));
    BOOST_CHECK_EQUAL(row.category, "send");
    BOOST_CHECK(!row.incoming);
    BOOST_CHECK_EQUAL(row.amount, artifacts.attempt.client_manifest.recipient_amount.value +
                                  artifacts.attempt.client_manifest.service_fee.value);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, DEFAULT_REORG_SAFETY_DEPTH);
    LOCK(m_wallet.cs_wallet);
    // The same txid with a tampered final witness is never a payment receipt.
    const auto before = GetMockableDatabase(m_wallet).m_records;
    CMutableTransaction wrong_witness{*transaction};
    wrong_witness.vin[0].scriptWitness.stack[0][0] ^= 1;
    m_wallet.mapWallet.at(transaction->GetHash()).tx = MakeTransactionRef(wrong_witness);
    BOOST_CHECK(!store.ReconcileFinalSessionsAtTip(1000, error));
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    m_wallet.mapWallet.at(transaction->GetHash()).tx = transaction;
    // Expired retry authority still permits observing the existing payment.
    BOOST_CHECK(1000 > artifacts.attempt.retry_until);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalSessionsAtTip(1000, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::CONFIRMED);
    BOOST_CHECK(session.final_txid == transaction->GetHash());
    PaymasterSessionObservation observation;
    BOOST_REQUIRE_MESSAGE(store.GetSessionObservation(session, observation, error), error);
    BOOST_CHECK(observation.PaymentConfirmed(session.state));
    BOOST_CHECK(!WalletBatch{m_wallet.GetDatabase()}.HasPaymasterResult(artifacts.attempt.commit_key));
    AlternativeRecoveryRecord recovery;
    BOOST_CHECK(!store.GetAlternativeRecovery(session.request_id, recovery));
    std::vector<CTransactionRef> broadcasts;
    BOOST_REQUIRE(store.ListClientDurableFinalTransactions(broadcasts, error));
    BOOST_CHECK(broadcasts.empty());
    // A missing history row must be repairable before the only authenticating
    // artifacts are pruned. Keep settlement even if display storage fails.
    BOOST_REQUIRE(batch.EraseDDTransaction(transaction->GetHash()));
    database.FailWriteAt(0);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalSessionsAtTip(1001, error), error);
    database.ClearFailureInjection();
    BOOST_REQUIRE(batch.ReadPaymasterSession(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::CONFIRMED);
    BOOST_CHECK(!batch.ReadDDTransaction(transaction->GetHash(), row));
    // Subsequent maintenance retains the normal tombstone/pruning behavior.
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, DEFAULT_REORG_SAFETY_DEPTH);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalSessionsAtTip(1001, error), error);
    IdempotencyTombstone tombstone;
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterTombstone(session.request_id, tombstone));
    BOOST_REQUIRE(batch.ReadDDTransaction(transaction->GetHash(), row));
    BOOST_CHECK_EQUAL(row.category, "send");
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    BOOST_CHECK(tombstone.final_state == SessionState::CONFIRMED);
    BOOST_CHECK(tombstone.final_txid == transaction->GetHash());
    ClientFeeLedger ledger;
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterClientFeeLedger(ledger));
    BOOST_CHECK(ledger.reservations.front().state == BudgetReservationState::SPENT);
}

BOOST_FIXTURE_TEST_CASE(client_recovery_reconciles_confirmed_original_payment, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{1000};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedResultlessClientPayment(m_wallet, "550e8400-e29b-41d4-a716-446655440099", session, artifacts);
    const auto transaction = MakeTransactionRef(artifacts.final_transaction);
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, 1);
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.wallets.emplace_back(&m_wallet, [](wallet::CWallet*) {});
    JSONRPCRequest request;
    request.context = &context;
    request.params = UniValue{UniValue::VARR};
    UniValue lookup{UniValue::VOBJ};
    lookup.pushKV("request_id", session.request_id);
    request.params.push_back(lookup);
    request.params.push_back("refresh");
    const auto before = GetMockableDatabase(m_wallet).m_records;
    try {
        resolvepaymastersession().HandleRequest(request);
    } catch (const UniValue& error) {
        BOOST_FAIL(error.write());
    }
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    // Confirmation advances after the read-only refresh, before the recovery
    // request must discover that the original payment already won.
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, DEFAULT_REORG_SAFETY_DEPTH);
    request.params = UniValue{UniValue::VARR};
    request.params.push_back(lookup);
    request.params.push_back("cancel_to_self");
    UniValue result;
    try {
        result = resolvepaymastersession().HandleRequest(request);
    } catch (const UniValue& error) {
        BOOST_FAIL(error.write());
    }
    const auto& completed = result.find_value("session");
    BOOST_CHECK_EQUAL(completed.find_value("session_state").get_str(), "CONFIRMED");
    BOOST_CHECK(completed.find_value("payment_confirmed").isTrue());
    BOOST_CHECK_EQUAL(completed.find_value("txid").get_str(), transaction->GetHash().GetHex());
    BOOST_CHECK(result.find_value("recovery").isNull());
    BOOST_CHECK(result.find_value("result_status").isNull());
    BOOST_REQUIRE_EQUAL(result.find_value("allowed_actions").size(), 1U);
    BOOST_CHECK_EQUAL(result.find_value("allowed_actions")[0].get_str(), "refresh");
    AlternativeRecoveryRecord recovery;
    BOOST_CHECK(!store.GetAlternativeRecovery(session.request_id, recovery));
    BOOST_CHECK_EXCEPTION(resolvepaymastersession().HandleRequest(request), UniValue,
        [](const UniValue& error) {
            return error.find_value("message").get_str() == "PAYMASTER_SESSION_ACTION_NOT_ALLOWED";
        });
}

BOOST_AUTO_TEST_CASE(client_final_observation_is_atomic_and_idempotent)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-44665544000a";
    BOOST_REQUIRE(store.CreateOrJoinSession(
                      request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                      session, error) == CreatePaymasterSessionResult::CREATED);

    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(
                              m_wallet, session, request_id, uint256S("71"),
                              101, artifacts, error),
                          error);
    ProviderAttempt& attempt = artifacts.attempt;
    const CTransaction final_transaction{artifacts.final_transaction};
    attempt.state = AttemptState::PROVIDER_SIGNED;
    attempt.final_txid = final_transaction.GetHash();
    attempt.final_transaction =
        SerializePaymasterTestObject(artifacts.final_transaction);
    session.attempt_ids = {attempt.attempt_id};
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::PROVIDER_SIGNED_KNOWN;
    session.final_txid = attempt.final_txid;
    session.updated_at = 102;

    PaymasterResult result;
    result.genesis_hash = artifacts.genesis_hash;
    result.provider_id = attempt.provider_id;
    result.commit_key = attempt.commit_key;
    result.result_sequence = 1;
    result.status = PaymasterResultStatus::FINAL_COMMITTED;
    result.txid = final_transaction.GetHash();
    result.raw_transaction_hash = final_transaction.GetWitnessHash();
    result.final_transaction = artifacts.final_transaction;
    result.updated_at = 102;
    result.identity_signature.assign(64, 0);
    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
        GetPaymasterResultSignatureHash(result), result.identity_signature,
        nullptr, uint256{}));
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        BOOST_REQUIRE(batch.WritePaymasterResult(result, false));
    }

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_observation = database.m_records;
    for (size_t failing_write = 0; failing_write < 2; ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store,
            request_id, attempt.attempt_id, false, 103, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before_observation);
    }
    database.FailCommit();
    BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store,
        request_id, attempt.attempt_id, false, 103, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_observation);

    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store,
        request_id, attempt.attempt_id, false, 103, error));
    ProviderAttempt observed_attempt;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, observed_attempt));
    BOOST_CHECK(observed_attempt.state == AttemptState::MEMPOOL);
    PaymentSession observed_session;
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, observed_session));
    BOOST_CHECK(observed_session.state == SessionState::MEMPOOL);
    BOOST_CHECK(observed_session.pending_phase == PendingPhase::NONE);

    const MockableData after_mempool = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store,
        request_id, attempt.attempt_id, false, 104, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == after_mempool);

    database.FailWriteAt(0);
    BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store,
        request_id, attempt.attempt_id, true, 105, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == after_mempool);
    database.FailCommit();
    BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store,
        request_id, attempt.attempt_id, true, 105, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == after_mempool);

    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store,
        request_id, attempt.attempt_id, true, 105, error));
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, observed_attempt));
    BOOST_CHECK(observed_attempt.state == AttemptState::MEMPOOL);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, observed_session));
    BOOST_CHECK(observed_session.state == SessionState::CONFIRMED);
    BOOST_CHECK(observed_session.pending_phase == PendingPhase::NONE);

    const MockableData after_confirmed = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store,
        request_id, attempt.attempt_id, true, 106, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == after_confirmed);
}

BOOST_AUTO_TEST_CASE(confirmed_session_rejects_first_negative_client_result)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440008";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                                            session, error) == CreatePaymasterSessionResult::CREATED);

    CKey identity_key;
    identity_key.MakeNewKey(true);
    ProviderAttempt attempt;
    attempt.session_id = session.session_id;
    attempt.attempt_id = uint256S("54");
    attempt.provider_identity_key = XOnlyPubKey{identity_key.GetPubKey()};
    attempt.provider_id = GetPaymasterId(attempt.provider_identity_key);
    attempt.commit_key = uint256S("55");
    attempt.unsigned_txid = uint256S("56");
    attempt.state = AttemptState::AMBIGUOUS;
    attempt.created_at = attempt.updated_at = 101;
    session.attempt_ids.push_back(attempt.attempt_id);
    session.state = SessionState::CONFIRMED;
    session.final_txid = attempt.unsigned_txid;
    session.updated_at = 102;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
    }

    PaymasterResult rejected;
    rejected.genesis_hash = uint256S("57");
    rejected.provider_id = attempt.provider_id;
    rejected.commit_key = attempt.commit_key;
    rejected.result_sequence = 1;
    rejected.status = PaymasterResultStatus::REJECTED;
    rejected.updated_at = 103;
    rejected.identity_signature.assign(64, 0);
    BOOST_REQUIRE(identity_key.SignSchnorr(GetPaymasterResultSignatureHash(rejected),
                                           rejected.identity_signature, nullptr, uint256{}));
    BOOST_CHECK(!store.StoreClientResult(rejected, rejected.genesis_hash,
                                         attempt.attempt_id, 104, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_RESULT_SEQUENCE_REGRESSION");
    PaymasterResult absent;
    BOOST_CHECK(!store.GetProviderResult(attempt.commit_key, absent));
    ProviderAttempt unchanged_attempt;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, unchanged_attempt));
    BOOST_CHECK(unchanged_attempt.state == AttemptState::AMBIGUOUS);
    PaymentSession unchanged_session;
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, unchanged_session));
    BOOST_CHECK(unchanged_session.state == SessionState::CONFIRMED);
    BOOST_CHECK_EQUAL(unchanged_session.final_txid, attempt.unsigned_txid);
}

BOOST_AUTO_TEST_CASE(negative_result_after_user_signature_remains_recoverable)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440009";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE,
                                            FeeMode::PAYMASTER, 100,
                                            session, error) ==
                  CreatePaymasterSessionResult::CREATED);

    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(
                              m_wallet, session, request_id, uint256S("61"),
                              101, artifacts, error),
                          error);
    ProviderAttempt& attempt = artifacts.attempt;
    CMutableTransaction& transaction = artifacts.final_transaction;
    session.attempt_ids.push_back(attempt.attempt_id);
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
    session.updated_at = 101;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
    }

    const auto sign_result = [&](PaymasterResult& result) {
        result.identity_signature.assign(64, 0);
        BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
            GetPaymasterResultSignatureHash(result), result.identity_signature,
            nullptr, uint256{}));
    };
    PaymasterResult rejected;
    rejected.genesis_hash = artifacts.genesis_hash;
    rejected.provider_id = attempt.provider_id;
    rejected.commit_key = attempt.commit_key;
    rejected.result_sequence = 1;
    rejected.status = PaymasterResultStatus::REJECTED;
    rejected.updated_at = 102;
    sign_result(rejected);
    BOOST_REQUIRE(store.StoreClientResult(
        rejected, rejected.genesis_hash, attempt.attempt_id, 102, error));

    ProviderAttempt ambiguous;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, ambiguous));
    BOOST_CHECK(ambiguous.state == AttemptState::AMBIGUOUS);
    PaymentSession pending;
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, pending));
    BOOST_CHECK(pending.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(pending.pending_phase == PendingPhase::USER_SIGNATURE_SENT);

    PaymasterReliabilityRecord reliability;
    BOOST_REQUIRE(store.GetProviderReliability(attempt.provider_id, reliability));
    BOOST_CHECK_EQUAL(SummarizeReliability(reliability, 102).provider_failures, 1U);

    PaymasterResult final{rejected};
    final.result_sequence = 2;
    final.status = PaymasterResultStatus::FINAL_COMMITTED;
    final.txid = attempt.unsigned_txid;
    final.raw_transaction_hash = CTransaction{transaction}.GetWitnessHash();
    final.final_transaction = transaction;
    final.updated_at = 103;
    sign_result(final);
    BOOST_REQUIRE_MESSAGE(store.StoreClientResult(
                              final, final.genesis_hash, attempt.attempt_id,
                              103, error),
                          error);

    ProviderAttempt recovered;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, recovered));
    BOOST_CHECK(recovered.state == AttemptState::PROVIDER_SIGNED);
    BOOST_CHECK_EQUAL(recovered.final_txid, attempt.unsigned_txid);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, pending));
    BOOST_CHECK(pending.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(pending.pending_phase == PendingPhase::PROVIDER_SIGNED_KNOWN);
    UserAuthorizationRecord authorization;
    BOOST_REQUIRE(store.GetUserAuthorization(attempt.commit_key, authorization));
    BOOST_CHECK_EQUAL(authorization.canonical_psbt_hash,
                      Hash(attempt.user_signed_psbt));
    SetFinalWalletObservation(m_wallet, transaction, 1);
    BOOST_REQUIRE_MESSAGE(store.ReconcileFinalTransaction(CTransaction{transaction}, 1, false, 104, error), error);
    BOOST_REQUIRE(store.GetProviderReliability(attempt.provider_id, reliability));
    BOOST_CHECK_EQUAL(SummarizeReliability(reliability, 104).provider_failures, 0U);
    BOOST_CHECK_EQUAL(SummarizeReliability(reliability, 104).successful_attempts, 1U);
    BOOST_REQUIRE(store.ReconcileFinalTransaction(CTransaction{transaction}, 1, false, 105, error));
    BOOST_REQUIRE(store.GetProviderReliability(attempt.provider_id, reliability));
    BOOST_CHECK_EQUAL(SummarizeReliability(reliability, 105).successful_attempts, 1U);
}

BOOST_AUTO_TEST_CASE(client_pre_store_final_validation_failure_is_atomic_and_recoverable)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-44665544aa0f";
    BOOST_REQUIRE(store.CreateOrJoinSession(
                      request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                      session, error) == CreatePaymasterSessionResult::CREATED);

    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(
                              m_wallet, session, request_id, uint256S("aa0f"),
                              101, artifacts, error),
                          error);
    ProviderAttempt attempt{artifacts.attempt};
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store,
        request_id, {{artifacts.user_input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    session.attempt_ids = {attempt.attempt_id};
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
    session.updated_at = 102;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        InputReservation reservation;
        BOOST_REQUIRE(batch.ReadPaymasterReservation(
            artifacts.user_input, reservation));
        BOOST_CHECK(!reservation.authorization_may_exist);
    }
    BOOST_CHECK(!m_wallet.IsWalletFlagSet(
        WALLET_FLAG_PAYMASTER_AUTHORIZATION));

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_failure = database.m_records;
    constexpr size_t transactional_writes{4};
    for (size_t failing_write = 0; failing_write < transactional_writes;
         ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!store.MarkClientFinalValidationFailureRecoverable(
            request_id, attempt.attempt_id, 103, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before_failure);
        BOOST_CHECK(!m_wallet.IsWalletFlagSet(
            WALLET_FLAG_PAYMASTER_AUTHORIZATION));
    }
    database.FailCommit();
    BOOST_CHECK(!store.MarkClientFinalValidationFailureRecoverable(
        request_id, attempt.attempt_id, 103, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_failure);
    BOOST_CHECK(!m_wallet.IsWalletFlagSet(
        WALLET_FLAG_PAYMASTER_AUTHORIZATION));

    database.FailWriteAt(transactional_writes);
    BOOST_REQUIRE_MESSAGE(store.MarkClientFinalValidationFailureRecoverable(
                              request_id, attempt.attempt_id, 103, error),
                          error);
    BOOST_CHECK_EQUAL(database.m_write_count, transactional_writes);
    database.ClearFailureInjection();
    BOOST_CHECK(m_wallet.IsWalletFlagSet(
        WALLET_FLAG_PAYMASTER_AUTHORIZATION));

    ProviderAttempt ambiguous;
    PaymentSession pending;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, ambiguous));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, pending));
    BOOST_CHECK(ambiguous.state == AttemptState::AMBIGUOUS);
    BOOST_CHECK(pending.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(pending.pending_phase == PendingPhase::PENDING_NETWORK);
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        InputReservation reservation;
        BOOST_REQUIRE(batch.ReadPaymasterReservation(
            artifacts.user_input, reservation));
        BOOST_CHECK(reservation.authorization_may_exist);
    }

    // The exact retry is a read-only idempotent success.
    const MockableData recoverable_state = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(store.MarkClientFinalValidationFailureRecoverable(
        request_id, attempt.attempt_id, 104, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == recoverable_state);

    // A stale failure racing with a chain-proved state cannot regress either
    // record, even if reconciliation has not yet advanced both in lockstep.
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        ambiguous.state = AttemptState::MEMPOOL;
        pending.state = SessionState::CONFIRMED;
        pending.pending_phase = PendingPhase::NONE;
        BOOST_REQUIRE(batch.WritePaymasterAttempt(ambiguous));
        BOOST_REQUIRE(batch.WritePaymasterSession(pending));
    }
    const MockableData confirmed_state = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(store.MarkClientFinalValidationFailureRecoverable(
        request_id, attempt.attempt_id, 105, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == confirmed_state);
}

BOOST_AUTO_TEST_CASE(client_post_store_final_conflict_is_atomic_and_keeps_authority_locked)
{
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-44665544aa10";
    BOOST_REQUIRE(store.CreateOrJoinSession(
                      request_id, uint256::ONE, FeeMode::PAYMASTER, 100,
                      session, error) == CreatePaymasterSessionResult::CREATED);

    ValidClientResultArtifacts artifacts;
    BOOST_REQUIRE_MESSAGE(BuildValidClientResultArtifacts(
                              m_wallet, session, request_id, uint256S("aa10"),
                              101, artifacts, error),
                          error);
    ProviderAttempt attempt{artifacts.attempt};
    const CTransaction final_transaction{artifacts.final_transaction};
    const std::vector<unsigned char> final_bytes =
        SerializePaymasterTestObject(artifacts.final_transaction);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store,
        request_id, {{artifacts.user_input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, session));
    attempt.state = AttemptState::PROVIDER_SIGNED;
    attempt.final_txid = final_transaction.GetHash();
    attempt.final_transaction = final_bytes;
    attempt.updated_at = 102;
    session.attempt_ids = {attempt.attempt_id};
    session.state = SessionState::PENDING_PROVIDER;
    session.pending_phase = PendingPhase::PROVIDER_SIGNED_KNOWN;
    session.final_txid = final_transaction.GetHash();
    session.updated_at = 102;

    PaymasterResult result;
    result.genesis_hash = artifacts.genesis_hash;
    result.provider_id = attempt.provider_id;
    result.commit_key = attempt.commit_key;
    result.result_sequence = 1;
    result.status = PaymasterResultStatus::FINAL_COMMITTED;
    result.txid = final_transaction.GetHash();
    result.raw_transaction_hash = final_transaction.GetWitnessHash();
    result.final_transaction = artifacts.final_transaction;
    result.updated_at = 102;
    result.identity_signature.assign(64, 0);
    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
        GetPaymasterResultSignatureHash(result), result.identity_signature,
        nullptr, uint256{}));
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        InputReservation reservation;
        BOOST_REQUIRE(batch.ReadPaymasterReservation(
            artifacts.user_input, reservation));
        reservation.authorization_may_exist = true;
        BOOST_REQUIRE(batch.WritePaymasterReservation(reservation));
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        BOOST_REQUIRE(batch.WritePaymasterResult(result, false));
    }

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_conflict = database.m_records;
    for (size_t failing_write = 0; failing_write < 2; ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!store.RecordClientFinalConflict(
            request_id, attempt.attempt_id, final_transaction.GetHash(),
            final_transaction.GetWitnessHash(), 103, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before_conflict);
    }
    database.FailCommit();
    BOOST_CHECK(!store.RecordClientFinalConflict(
        request_id, attempt.attempt_id, final_transaction.GetHash(),
        final_transaction.GetWitnessHash(), 103, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_conflict);

    BOOST_REQUIRE_MESSAGE(store.RecordClientFinalConflict(
                              request_id, attempt.attempt_id,
                              final_transaction.GetHash(),
                              final_transaction.GetWitnessHash(), 103, error),
                          error);
    ProviderAttempt conflicted_attempt;
    PaymentSession conflicted_session;
    BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, conflicted_attempt));
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, conflicted_session));
    BOOST_CHECK(conflicted_attempt.state == AttemptState::CONFLICTED);
    BOOST_CHECK(conflicted_session.state == SessionState::CONFLICTED);
    BOOST_CHECK(conflicted_session.pending_phase == PendingPhase::NONE);
    BOOST_CHECK_EQUAL(conflicted_attempt.final_txid,
                      final_transaction.GetHash());
    BOOST_CHECK(conflicted_attempt.final_transaction == final_bytes);
    BOOST_CHECK_EQUAL(conflicted_session.final_txid,
                      final_transaction.GetHash());
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        InputReservation reservation;
        BOOST_REQUIRE(batch.ReadPaymasterReservation(
            artifacts.user_input, reservation));
        BOOST_CHECK(reservation.authorization_may_exist);
        PaymasterResult persisted_result;
        BOOST_REQUIRE(batch.ReadPaymasterResult(
            attempt.commit_key, persisted_result));
        BOOST_REQUIRE(persisted_result.raw_transaction_hash);
        BOOST_CHECK_EQUAL(*persisted_result.raw_transaction_hash,
                          final_transaction.GetWitnessHash());
    }

    const MockableData after_conflict = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(store.RecordClientFinalConflict(
        request_id, attempt.attempt_id, final_transaction.GetHash(),
        final_transaction.GetWitnessHash(), 104, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == after_conflict);

    // Chain-proved terminal states win a race with a stale local preflight
    // failure and are never overwritten, even when the attempt itself has not
    // yet been reconciled to the same observation.
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        conflicted_attempt.state = AttemptState::MEMPOOL;
        conflicted_session.state = SessionState::CONFIRMED;
        BOOST_REQUIRE(batch.WritePaymasterAttempt(conflicted_attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(conflicted_session));
    }
    const MockableData confirmed_state = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(store.RecordClientFinalConflict(
        request_id, attempt.attempt_id, final_transaction.GetHash(),
        final_transaction.GetWitnessHash(), 105, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == confirmed_state);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, conflicted_session));
    BOOST_CHECK(conflicted_session.state == SessionState::CONFIRMED);

    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        conflicted_session.state = SessionState::CANCELED_SAFE;
        BOOST_REQUIRE(batch.WritePaymasterSession(conflicted_session));
    }
    const MockableData canceled_state = database.m_records;
    database.FailWriteAt(0);
    BOOST_CHECK(store.RecordClientFinalConflict(
        request_id, attempt.attempt_id, final_transaction.GetHash(),
        final_transaction.GetWitnessHash(), 106, error));
    BOOST_CHECK_EQUAL(database.m_write_count, 0U);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == canceled_state);
    BOOST_REQUIRE(store.GetSessionByRequestId(request_id, conflicted_session));
    BOOST_CHECK(conflicted_session.state == SessionState::CANCELED_SAFE);
}

BOOST_AUTO_TEST_CASE(budgetless_exact_commit_is_never_executable)
{
    PaymasterStore store{m_wallet};
    std::string error;

    ProviderPolicy advertised;
    advertised.funding_models = FUNDING_MODEL_USER_PAID;
    advertised.sponsorship_scope = SponsorshipScope::PUBLIC;
    advertised.fee_rate_bps = 10;
    advertised.min_payment = DDCents{100};
    advertised.max_payment = DDCents{10000};
    advertised.quote_ttl = 30;
    advertised.maximum_network_fee = DGBSatoshis{100};

    ProviderSafetyPolicy safety;
    safety.user_paid.maximum_network_fee_per_transaction = DGBSatoshis{100};
    safety.user_paid.maximum_reserved_network_fee = DGBSatoshis{1000};
    safety.user_paid.maximum_network_fee_per_hour = DGBSatoshis{1000};
    safety.user_paid.maximum_network_fee_per_day = DGBSatoshis{10000};
    safety.user_paid.maximum_completed_per_hour = 10;
    safety.user_paid.maximum_completed_per_day = 100;
    safety.maximum_active_quotes_total = 10;
    safety.maximum_active_quotes_per_netgroup = 5;
    safety.maximum_active_quotes_per_recipient = 5;
    safety.maximum_quote_requests_per_netgroup_per_minute = 10;
    safety.updated_at = 100;

    ProviderBudgetLedger ledger;
    ledger.recipient_bucket_secret = uint256S("b101");
    ledger.accounting_time_high_water = 100;

    CMutableTransaction transaction;
    transaction.vin.emplace_back(COutPoint{uint256S("b102"), 0});
    transaction.vout.emplace_back(1, CScript{} << OP_TRUE);
    const std::vector<unsigned char> final_transaction =
        SerializePaymasterTestObject(transaction);
    const uint256 final_txid{CTransaction{transaction}.GetHash()};

    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("b103");
    attempt.provider_id = uint256S("b104");
    attempt.client_nonce = uint256S("b105");
    attempt.intent_hash = uint256S("b106");
    attempt.quote_id = uint256S("b107");
    attempt.template_commitment = uint256S("b108");
    attempt.commit_key = GetPaymasterCommitKey(
        attempt.provider_id, attempt.client_nonce, attempt.intent_hash,
        attempt.quote_id, attempt.template_commitment);
    attempt.state = AttemptState::FINAL_COMMITTED;
    attempt.unsigned_txid = final_txid;
    attempt.final_txid = final_txid;
    attempt.final_transaction = final_transaction;
    attempt.retry_until = 200;
    attempt.created_at = 100;
    attempt.updated_at = 150;

    ProviderCommitRecord commit;
    commit.commit_key = attempt.commit_key;
    commit.provider_id = attempt.provider_id;
    commit.quote_id = attempt.quote_id;
    commit.template_commitment = attempt.template_commitment;
    commit.final_txid = final_txid;
    commit.raw_transaction_hash = Hash(final_transaction);
    commit.final_transaction = final_transaction;
    commit.provider_inputs = {transaction.vin.front().prevout};
    commit.committed_at = 150;
    commit.retry_until = attempt.retry_until;

    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterPolicy(advertised));
        BOOST_REQUIRE(batch.WritePaymasterProviderSafetyPolicy(safety));
        BOOST_REQUIRE(batch.WritePaymasterProviderBudgetLedger(ledger));
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterProviderCommit(commit));
    }

    // A budgetless attempt has no reservation row. Even an exact durable
    // commit cannot cross the current authorization boundary.
    BOOST_CHECK(!store.ValidateProviderBudgetAuthorization(
        attempt, BudgetReservationState::SPENT,
        /*allow_historical_policy=*/true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BUDGET_RESERVATION_MISSING");
    BOOST_CHECK(!store.ValidateProviderBudgetAuthorization(
        attempt, BudgetReservationState::SPENT,
        /*allow_historical_policy=*/true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BUDGET_RESERVATION_MISSING");
    BOOST_CHECK(!store.ValidateProviderBudgetAuthorization(
        attempt, BudgetReservationState::RESERVED,
        /*allow_historical_policy=*/true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BUDGET_RESERVATION_MISSING");

    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ErasePaymasterProviderCommit(commit.commit_key));
    }
    BOOST_CHECK(!store.ValidateProviderBudgetAuthorization(
        attempt, BudgetReservationState::SPENT,
        /*allow_historical_policy=*/true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BUDGET_RESERVATION_MISSING");

    ProviderCommitRecord conflicting{commit};
    conflicting.quote_id = uint256S("b109");
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterProviderCommit(conflicting));
    }
    BOOST_CHECK(!store.ValidateProviderBudgetAuthorization(
        attempt, BudgetReservationState::SPENT,
        /*allow_historical_policy=*/true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BUDGET_RESERVATION_MISSING");
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterProviderCommit(commit, true));
    }

    ProviderAuthorizationManifest outdated_manifest;
    outdated_manifest.version =
        ProviderAuthorizationManifest::CURRENT_VERSION - 1;
    outdated_manifest.safety_policy_hash = uint256S("b10a");
    outdated_manifest.manifest_id =
        GetProviderAuthorizationManifestId(outdated_manifest);
    attempt.provider_manifest = outdated_manifest;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(attempt));
    }
    BOOST_CHECK(!store.ValidateProviderBudgetAuthorization(
        attempt, BudgetReservationState::SPENT,
        /*allow_historical_policy=*/true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BUDGET_RESERVATION_MISSING");

    ProviderAuthorizationManifest current_manifest{outdated_manifest};
    current_manifest.version = ProviderAuthorizationManifest::CURRENT_VERSION;
    current_manifest.manifest_id =
        GetProviderAuthorizationManifestId(current_manifest);
    attempt.provider_manifest = current_manifest;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterAttempt(attempt));
    }
    BOOST_CHECK(!store.ValidateProviderBudgetAuthorization(
        attempt, BudgetReservationState::SPENT,
        /*allow_historical_policy=*/true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_BUDGET_RESERVATION_MISSING");
}

BOOST_AUTO_TEST_CASE(shared_final_preflight_rejects_missing_transaction)
{
    ExactFinalTransactionPreflight preflight;
    std::string error;
    BOOST_CHECK(!PreflightExactPaymasterFinalTransaction(
        m_wallet, {}, ExactFinalTxIndexMode::NONBLOCKING, preflight, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_FINAL_TRANSACTION_MISSING");
    BOOST_CHECK(preflight.failure == PaymasterFinalizationFailure::LOCAL_AUTHORITY_INVALID);
    BOOST_CHECK(preflight.presence == ExactFinalTransactionPresence::NONE);
    BOOST_CHECK(!preflight.final_proof);

    error.clear();
    BOOST_CHECK(!PreflightExactPaymasterFinalTransaction(
        m_wallet, {}, ExactFinalTxIndexMode::WAIT_FOR_SYNC, preflight, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_FINAL_TRANSACTION_MISSING");
    BOOST_CHECK(preflight.failure == PaymasterFinalizationFailure::LOCAL_AUTHORITY_INVALID);
    BOOST_CHECK(preflight.presence == ExactFinalTransactionPresence::NONE);
    BOOST_CHECK(!preflight.final_proof);
}

BOOST_AUTO_TEST_CASE(provider_successor_reconciliation_recycles_carrier_and_dgb_idempotently)
{
    constexpr int64_t now{7000};
    const PaymasterId provider_id{uint256S("7000")};
    const uint256 first_commit_key{uint256S("7101")};
    const uint256 second_commit_key{uint256S("7201")};
    const COutPoint initial_carrier{uint256S("7001"), 0};
    const COutPoint initial_dgb{uint256S("7002"), 0};

    const auto fresh_script = [&] {
        CKey key;
        key.MakeNewKey(true);
        FlatSigningProvider keys;
        std::string error;
        auto descriptor = Parse("tr(" + EncodeSecret(key) + ")", keys, error, false);
        BOOST_REQUIRE_MESSAGE(descriptor, error);
        WalletDescriptor wallet_descriptor{std::move(descriptor), 0, 0, 1, 0};
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        BOOST_REQUIRE(m_wallet.AddWalletDescriptor(wallet_descriptor, keys, "", false));
        TaprootBuilder builder;
        builder.Finalize(XOnlyPubKey{key.GetPubKey()});
        return GetScriptForDestination(builder.GetOutput());
    };
    const CScript initial_carrier_script{fresh_script()};
    const CScript initial_dgb_script{fresh_script()};
    const CScript first_carrier_script{fresh_script()};
    const CScript first_dgb_script{fresh_script()};
    const CScript second_carrier_script{fresh_script()};
    const CScript second_dgb_script{fresh_script()};

    const auto source_entry = [](const COutPoint& outpoint,
                                 PoolAsset asset,
                                 const CScript& script,
                                 int64_t value,
                                 const uint256& reservation_id,
                                 int64_t updated_at) {
        ProviderPoolEntry entry;
        entry.outpoint = outpoint;
        entry.purpose = PoolPurpose::OPERATIONAL;
        entry.asset = asset;
        entry.state = PoolEntryState::COMMITTED;
        entry.script_pub_key = script;
        if (asset == PoolAsset::DGB) {
            entry.dgb_value = DGBSatoshis{value};
        } else {
            entry.carrier_value = DDCents{value};
        }
        entry.confirmation_height = 1;
        entry.reservation_id = reservation_id;
        entry.updated_at = updated_at;
        return entry;
    };

    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.sponsorship_scope = SponsorshipScope::PUBLIC;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.quote_ttl = 60;
    policy.maximum_network_fee = DGBSatoshis{100};

    struct ReconciliationArtifacts {
        PaymentSession session;
        ProviderAttempt attempt;
        ProviderCommitRecord commit;
        COutPoint carrier_successor;
        COutPoint dgb_successor;
    };
    const auto make_artifacts = [&](const std::string& request_id,
                                    const uint256& session_id,
                                    const uint256& attempt_id,
                                    const uint256& commit_key,
                                    const uint256& quote_id,
                                    const uint256& template_commitment,
                                    const COutPoint& carrier_source,
                                    const COutPoint& dgb_source,
                                    const CScript& carrier_return_script,
                                    const CScript& dgb_return_script,
                                    CAmount carrier_return_value,
                                    CAmount dgb_return_value,
                                    int64_t committed_at) {
        ReconciliationArtifacts artifacts;
        CMutableTransaction transaction;
        transaction.SetDigiDollarType(::DD_TX_TRANSFER);
        transaction.vin.emplace_back(carrier_source);
        transaction.vin.emplace_back(dgb_source);
        transaction.vout.emplace_back(/*nValue=*/0,
                                      carrier_return_script);
        transaction.vout.emplace_back(dgb_return_value,
                                      dgb_return_script);
        transaction.vout.emplace_back(
            /*nValue=*/0,
            CScript{} << OP_RETURN
                      << std::vector<unsigned char>{'D', 'D'}
                      << CScriptNum(DD_TX_TRANSFER)
                      << CScriptNum(carrier_return_value));
        const CTransaction final_transaction{transaction};
        const std::vector<unsigned char> final_bytes =
            SerializePaymasterTestObject(transaction);

        artifacts.attempt.session_id = session_id;
        artifacts.attempt.attempt_id = attempt_id;
        artifacts.attempt.provider_id = provider_id;
        artifacts.attempt.commit_key = commit_key;
        artifacts.attempt.quote_id = quote_id;
        artifacts.attempt.template_commitment = template_commitment;
        artifacts.attempt.final_txid = final_transaction.GetHash();
        artifacts.attempt.final_transaction = final_bytes;
        artifacts.attempt.provider_manifest.provider_id = provider_id;
        artifacts.attempt.provider_manifest.provider_carrier_inputs = {
            carrier_source};
        artifacts.attempt.provider_manifest.provider_dgb_inputs = {
            dgb_source};
        artifacts.attempt.provider_manifest.carrier_return_scripts = {
            carrier_return_script};
        artifacts.attempt.provider_manifest.dgb_change_scripts = {
            dgb_return_script};
        artifacts.attempt.provider_manifest.service_fee = DDCents{3};
        artifacts.attempt.provider_manifest.manifest_id =
            GetProviderAuthorizationManifestId(
                artifacts.attempt.provider_manifest);

        artifacts.commit.commit_key = commit_key;
        artifacts.commit.provider_id = provider_id;
        artifacts.commit.quote_id = quote_id;
        artifacts.commit.template_commitment = template_commitment;
        artifacts.commit.final_txid = final_transaction.GetHash();
        artifacts.commit.raw_transaction_hash = Hash(final_bytes);
        artifacts.commit.final_transaction = final_bytes;
        artifacts.commit.provider_inputs = {carrier_source, dgb_source};
        artifacts.commit.committed_at = committed_at;
        artifacts.commit.retry_until = committed_at;

        artifacts.session.request_id = request_id;
        artifacts.session.session_id = session_id;
        artifacts.session.attempt_ids = {attempt_id};
        artifacts.session.created_at = committed_at - 1;
        artifacts.session.updated_at = committed_at;
        artifacts.session.provider_side = true;

        artifacts.carrier_successor =
            COutPoint{artifacts.commit.final_txid, 0};
        artifacts.dgb_successor =
            COutPoint{artifacts.commit.final_txid, 1};
        return artifacts;
    };

    const ReconciliationArtifacts first{make_artifacts(
        "550e8400-e29b-41d4-a716-446655450001", uint256S("7102"),
        uint256S("7103"), first_commit_key, uint256S("7104"),
        uint256S("7105"), initial_carrier, initial_dgb,
        first_carrier_script, first_dgb_script,
        /*carrier_return_value=*/103,
        /*dgb_return_value=*/500, now)};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterPolicy(policy));
        BOOST_REQUIRE(batch.WritePaymasterProviderPool({
            source_entry(initial_carrier, PoolAsset::DD_CARRIER,
                         initial_carrier_script, 100, first_commit_key,
                         now - 1),
            source_entry(initial_dgb, PoolAsset::DGB,
                         initial_dgb_script, 1000, first_commit_key,
                         now - 1),
        }));
        BOOST_REQUIRE(batch.WritePaymasterSession(first.session));
        BOOST_REQUIRE(batch.WritePaymasterAttempt(first.attempt));
        BOOST_REQUIRE(batch.WritePaymasterProviderCommit(first.commit));
    }

    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_reconciliation{database.m_records};
    size_t recovered{0};
    std::string error;
    database.FailWriteAt(0);
    BOOST_CHECK(!store.ReconcileProviderPoolSuccessors(recovered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_reconciliation);

    database.FailCommit();
    BOOST_CHECK(!store.ReconcileProviderPoolSuccessors(recovered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before_reconciliation);

    BOOST_REQUIRE_MESSAGE(
        store.ReconcileProviderPoolSuccessors(recovered, error), error);
    BOOST_CHECK_EQUAL(recovered, 1U);
    std::vector<ProviderPoolEntry> pool;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .ReadPaymasterProviderPool(pool));
    }
    const auto find_pool_entry = [](const std::vector<ProviderPoolEntry>& entries,
                                    const COutPoint& outpoint) {
        return std::find_if(
            entries.begin(), entries.end(),
            [&](const ProviderPoolEntry& entry) {
                return entry.outpoint == outpoint;
            });
    };
    auto first_carrier = find_pool_entry(pool, first.carrier_successor);
    BOOST_REQUIRE(first_carrier != pool.end());
    BOOST_CHECK(first_carrier->state == PoolEntryState::PENDING_SUCCESSOR);
    BOOST_CHECK_EQUAL(first_carrier->carrier_value.value, 103);
    BOOST_CHECK_EQUAL(first_carrier->origin_commit_key, first_commit_key);
    auto first_dgb = find_pool_entry(pool, first.dgb_successor);
    BOOST_REQUIRE(first_dgb != pool.end());
    BOOST_CHECK(first_dgb->state == PoolEntryState::PENDING_SUCCESSOR);
    BOOST_CHECK_EQUAL(first_dgb->dgb_value.value, 500);
    BOOST_CHECK_EQUAL(first_dgb->origin_commit_key, first_commit_key);

    const ReconciliationArtifacts second{make_artifacts(
        "550e8400-e29b-41d4-a716-446655450002", uint256S("7202"),
        uint256S("7203"), second_commit_key, uint256S("7204"),
        uint256S("7205"), first.carrier_successor, first.dgb_successor,
        second_carrier_script, second_dgb_script,
        /*carrier_return_value=*/106,
        /*dgb_return_value=*/300, now + 10)};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterSession(second.session));
        BOOST_REQUIRE(batch.WritePaymasterAttempt(second.attempt));
        BOOST_REQUIRE(batch.WritePaymasterProviderCommit(second.commit));
    }
    BOOST_REQUIRE_MESSAGE(
        store.ReconcileProviderPoolSuccessors(recovered, error), error);
    BOOST_CHECK_EQUAL(recovered, 1U);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .ReadPaymasterProviderPool(pool));
    }
    auto second_carrier = find_pool_entry(pool, second.carrier_successor);
    BOOST_REQUIRE(second_carrier != pool.end());
    BOOST_CHECK(second_carrier->state == PoolEntryState::PENDING_SUCCESSOR);
    BOOST_CHECK_EQUAL(second_carrier->carrier_value.value, 106);
    BOOST_CHECK_EQUAL(second_carrier->origin_commit_key, second_commit_key);
    auto second_dgb = find_pool_entry(pool, second.dgb_successor);
    BOOST_REQUIRE(second_dgb != pool.end());
    BOOST_CHECK(second_dgb->state == PoolEntryState::PENDING_SUCCESSOR);
    BOOST_CHECK_EQUAL(second_dgb->dgb_value.value, 300);
    BOOST_CHECK_EQUAL(second_dgb->origin_commit_key, second_commit_key);

    const size_t exact_pool_size{pool.size()};
    BOOST_REQUIRE_MESSAGE(
        store.ReconcileProviderPoolSuccessors(recovered, error), error);
    BOOST_CHECK_EQUAL(recovered, 0U);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .ReadPaymasterProviderPool(pool));
    }
    BOOST_CHECK_EQUAL(pool.size(), exact_pool_size);

    auto restarted_database = DuplicateMockDatabase(m_wallet.GetDatabase());
    wallet::CWallet restarted_wallet{m_node.chain.get(),
                                     "successor-reconciliation-restart",
                                     std::move(restarted_database)};
    BOOST_REQUIRE(restarted_wallet.LoadWallet() == DBErrors::LOAD_OK);
    PaymasterStore restarted_store{restarted_wallet};
    BOOST_REQUIRE_MESSAGE(
        restarted_store.ReconcileProviderPoolSuccessors(recovered, error),
        error);
    BOOST_CHECK_EQUAL(recovered, 0U);
    std::vector<ProviderPoolEntry> restarted_pool;
    {
        LOCK(restarted_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{restarted_wallet.GetDatabase()}
                          .ReadPaymasterProviderPool(restarted_pool));
    }
    BOOST_CHECK_EQUAL(restarted_pool.size(), exact_pool_size);

    std::vector<ProviderPoolEntry> conflicting_pool;
    {
        LOCK(restarted_wallet.cs_wallet);
        WalletBatch batch{restarted_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(conflicting_pool));
        auto conflicting = std::find_if(
            conflicting_pool.begin(), conflicting_pool.end(),
            [&](const ProviderPoolEntry& entry) {
                return entry.outpoint == second.carrier_successor;
            });
        BOOST_REQUIRE(conflicting != conflicting_pool.end());
        ++conflicting->carrier_value.value;
        BOOST_REQUIRE(batch.WritePaymasterProviderPool(
            conflicting_pool, /*overwrite=*/true));
    }
    BOOST_CHECK(!restarted_store.ReconcileProviderPoolSuccessors(
        recovered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_SUCCESSOR_CONFLICT");
}

BOOST_AUTO_TEST_CASE(client_percentage_policy_update_preserves_approval_and_recovery_bounds)
{
    ClientSafetyPolicy policy;
    policy.maximum_service_fee_per_transaction = DDCents{100};
    policy.maximum_service_fee_per_day = DDCents{1000};
    std::string error;
    BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(m_wallet, policy, 100, error));
    ClientSafetyPolicy saved;
    BOOST_REQUIRE(GetPaymasterClientSafetyPolicy(m_wallet, saved));
    BOOST_CHECK_EQUAL(saved.maximum_service_fee_bps, -1);
    policy.maximum_service_fee_bps = 100;
    BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(m_wallet, policy, 101, error));
    BOOST_CHECK(CheckPaymasterClientServiceFee(m_wallet, DDCents{100}, DDCents{1}, error));
    BOOST_CHECK(!CheckPaymasterClientServiceFee(m_wallet, DDCents{99}, DDCents{1}, error));
    policy.maximum_service_fee_bps = -1; // Older client changes only the absolute limits.
    policy.maximum_service_fee_per_transaction = DDCents{200};
    BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(m_wallet, policy, 102, error));
    BOOST_REQUIRE(GetPaymasterClientSafetyPolicy(m_wallet, saved));
    BOOST_CHECK_EQUAL(saved.maximum_service_fee_bps, 100);
    BOOST_CHECK_EQUAL(saved.maximum_service_fee_per_transaction.value, 200);
    AlternativeRecoveryManifest recovery;
    recovery.wallet_returns = {{CScript{}, DDCents{50}}, {CScript{}, DDCents{50}}};
    recovery.service_fee = DDCents{1};
    BOOST_CHECK(CheckPaymasterRecoveryServiceFee(m_wallet, recovery, error));
    recovery.wallet_returns.back().amount = DDCents{49};
    BOOST_CHECK(!CheckPaymasterRecoveryServiceFee(m_wallet, recovery, error));
    policy.maximum_service_fee_bps = 0;
    BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(m_wallet, policy, 103, error));
    BOOST_CHECK(!CheckPaymasterClientServiceFee(m_wallet, DDCents{100}, DDCents{1}, error));
    BOOST_CHECK(CheckPaymasterClientServiceFee(m_wallet, DDCents{100}, DDCents{0}, error));
}

BOOST_AUTO_TEST_CASE(client_fee_policy_write_failures_preserve_approval_and_open_exposure)
{
    ScopedRecoveryMockTime mock_time{1000};
    ClientSafetyPolicy policy;
    policy.maximum_service_fee_per_transaction = DDCents{100};
    policy.maximum_service_fee_per_day = DDCents{200};
    policy.maximum_service_fee_bps = 100;
    policy.updated_at = 1000;
    std::string error;
    CheckPaymasterWriteFailures(m_wallet, 2,
        [&](std::string& failure) { return SetPaymasterClientSafetyPolicy(m_wallet, policy, 1000, failure); },
        [&] {
            ClientSafetyPolicy absent_policy;
            ClientFeeLedger absent_ledger;
            BOOST_CHECK(!GetPaymasterClientSafetyPolicy(m_wallet, absent_policy));
            BOOST_CHECK(!GetPaymasterClientFeeLedger(m_wallet, absent_ledger));
            BOOST_CHECK(!CheckPaymasterClientServiceFee(m_wallet, DDCents{100}, DDCents{1}, error));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_SAFETY_POLICY_REQUIRED");
        });
    BOOST_REQUIRE_MESSAGE(SetPaymasterClientSafetyPolicy(m_wallet, policy, 1000, error), error);
    ClientFeeLedger ledger;
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, ledger));
    const uint256 open_commit{uint256S("f101")};
    const uint256 spent_commit{uint256S("f102")};
    BOOST_REQUIRE(ReserveClientFee(ledger, policy, open_commit, DDCents{5}, 1000, error));
    BOOST_REQUIRE(ReserveClientFee(ledger, policy, spent_commit, DDCents{7}, 1000, error));
    BOOST_REQUIRE(SpendClientFee(ledger, spent_commit, 1000, error));
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterClientFeeLedger(ledger));
    }
    const auto ledger_bytes = SerializePaymasterTestObject(ledger);

    const auto check_durable = [&](int32_t bps, int64_t per_transaction, int64_t per_day,
                                   int64_t high_water) {
        // A second wallet reads only persisted rows, with no policy/ledger state
        // carried over from the object that attempted the failed update.
        wallet::CWallet reopened{m_node.chain.get(), "fee-policy-after-failure",
                         DuplicateMockDatabase(m_wallet.GetDatabase())};
        ClientSafetyPolicy saved;
        ClientFeeLedger saved_ledger;
        BOOST_REQUIRE(GetPaymasterClientSafetyPolicy(reopened, saved));
        BOOST_REQUIRE(GetPaymasterClientFeeLedger(reopened, saved_ledger));
        BOOST_CHECK_EQUAL(saved.maximum_service_fee_bps, bps);
        BOOST_CHECK_EQUAL(saved.maximum_service_fee_per_transaction.value, per_transaction);
        BOOST_CHECK_EQUAL(saved.maximum_service_fee_per_day.value, per_day);
        BOOST_CHECK_EQUAL(saved.updated_at, high_water);
        BOOST_CHECK_EQUAL(saved_ledger.accounting_time_high_water, high_water);
        // A policy update must not erase, release or charge either reservation.
        ClientFeeLedger expected{ledger};
        expected.accounting_time_high_water = high_water;
        BOOST_CHECK(SerializePaymasterTestObject(saved_ledger) == SerializePaymasterTestObject(expected));
        BOOST_CHECK(CheckPaymasterClientServiceFee(reopened, DDCents{100}, DDCents{1}, error) == (bps > 0));
        BOOST_CHECK(!CheckPaymasterClientServiceFee(reopened, DDCents{100}, DDCents{2}, error));
    };

    ClientSafetyPolicy tightened{policy};
    tightened.maximum_service_fee_bps = 0;
    tightened.maximum_service_fee_per_transaction = DDCents{4};
    tightened.maximum_service_fee_per_day = DDCents{8};
    const auto tighten = [&](std::string& failure) {
        return SetPaymasterClientSafetyPolicy(m_wallet, tightened, 900, failure);
    };
    CheckPaymasterWriteFailures(m_wallet, 2, tighten, [&] { check_durable(100, 100, 200, 1000); });
    BOOST_REQUIRE_MESSAGE(tighten(error), error);
    check_durable(0, 4, 8, 1000);
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, ledger));
    BOOST_CHECK(SerializePaymasterTestObject(ledger) == ledger_bytes);

    // An older caller omits the percentage field. Even a failed save, a clock
    // rollback, or an exact retry after a lost reply must not remove the cap.
    ClientSafetyPolicy legacy_edit;
    legacy_edit.maximum_service_fee_per_transaction = DDCents{20};
    legacy_edit.maximum_service_fee_per_day = DDCents{80};
    const auto save_legacy = [&](std::string& failure) {
        return SetPaymasterClientSafetyPolicy(m_wallet, legacy_edit, 1001, failure);
    };
    CheckPaymasterWriteFailures(m_wallet, 2, save_legacy, [&] { check_durable(0, 4, 8, 1000); });
    BOOST_REQUIRE_MESSAGE(save_legacy(error), error);
    check_durable(0, 20, 80, 1001);
    const MockableData after_save{GetMockableDatabase(m_wallet).m_records};
    BOOST_REQUIRE_MESSAGE(save_legacy(error), error);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == after_save);
}

BOOST_AUTO_TEST_CASE(unsigned_client_cancel_failures_and_lost_reply_preserve_input_ownership)
{
    ScopedRecoveryMockTime mock_time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440091";
    const std::vector<COutPoint> inputs{{uint256S("f201"), 0}, {uint256S("f202"), 1}};
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("f203"),
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id,
        {{inputs[0], ReservationRole::USER_DD}, {inputs[1], ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error), error);
    const auto cancel = [&](std::string& failure) {
        return store.AbandonUnsignedClientSession(request_id, 102, failure);
    };
    // The session write precedes deletion of both persisted reservations and
    // wallet locks. Commit failure therefore also tests rollback of deletions.
    // MockableDatabase does not inject individual EraseKey failures.
    CheckPaymasterWriteFailures(m_wallet, 1, cancel, [&] {
        PaymentSession persisted;
        BOOST_REQUIRE(store.GetSessionByRequestId(request_id, persisted));
        BOOST_CHECK(persisted.state == SessionState::INPUTS_RESERVED);
        BOOST_CHECK(persisted.user_inputs == inputs);
        for (const auto& input : inputs) {
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
            LOCK(m_wallet.cs_wallet);
            BOOST_CHECK(m_wallet.IsLockedCoin(input));
        }
    });
    BOOST_REQUIRE_MESSAGE(cancel(error), error);
    for (const auto& input : inputs) {
        BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(!m_wallet.IsLockedCoin(input));
    }

    // Model a lost success reply and reopen the persisted state. Repeating the
    // old cancellation must neither write again nor later unlock a new owner.
    wallet::CWallet reopened{m_node.chain.get(), "unsigned-cancel-lost-reply",
                     DuplicateMockDatabase(m_wallet.GetDatabase())};
    PaymasterStore reopened_store{reopened};
    auto& database = GetMockableDatabase(reopened);
    const MockableData after_cancel{database.m_records};
    database.FailWriteAt(0);
    const bool repeated = reopened_store.AbandonUnsignedClientSession(request_id, 103, error);
    const size_t repeated_writes = database.m_write_count;
    database.ClearFailureInjection();
    BOOST_REQUIRE_MESSAGE(repeated, error);
    BOOST_CHECK_EQUAL(repeated_writes, 0U);
    BOOST_CHECK(database.m_records == after_cancel);

    constexpr auto next_request = "550e8400-e29b-41d4-a716-446655440092";
    BOOST_REQUIRE(reopened_store.CreateOrJoinSession(next_request, uint256S("f204"),
        FeeMode::PAYMASTER, 104, session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(reopened_store, next_request,
        {{inputs[0], ReservationRole::USER_DD}, {inputs[1], ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 105, error), error);
    const MockableData with_new_owner{database.m_records};
    BOOST_CHECK(!reopened_store.AbandonUnsignedClientSession(request_id, 106, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_FAILED_SESSION_STILL_RESERVED");
    BOOST_CHECK(database.m_records == with_new_owner);
    BOOST_CHECK(!reopened_store.PruneFinalSession(request_id, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_RESERVATION_SESSION_CONFLICT");
    BOOST_CHECK(database.m_records == with_new_owner);
    for (const auto& input : inputs) {
        InputReservation reservation;
        LOCK(reopened.cs_wallet);
        BOOST_REQUIRE(WalletBatch{reopened.GetDatabase()}.ReadPaymasterReservation(input, reservation));
        BOOST_CHECK_EQUAL(reservation.request_id, next_request);
        BOOST_CHECK(reopened.IsLockedCoin(input));
    }
}

BOOST_AUTO_TEST_CASE(active_reservation_cleanup_preserves_manual_lock_ownership)
{
    ScopedRecoveryMockTime mock_time{100};
    for (const bool prune : {false, true}) {
        for (const bool reload : {false, true}) {
            BOOST_TEST_CONTEXT("prune " << prune << ", reload before cleanup " << reload) {
                wallet::CWallet original{m_node.chain.get(), "active-manual-locks",
                                         DuplicateMockDatabase(m_wallet.GetDatabase())};
                PaymasterStore original_store{original};
                PaymentSession session;
                std::string error;
                constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440095";
                const COutPoint automatic{uint256S("f231"), 0};
                const COutPoint transient{uint256S("f232"), 0};
                const COutPoint persistent{uint256S("f233"), 0};
                BOOST_REQUIRE(original_store.CreateOrJoinSession(request_id, uint256S("f234"),
                    FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
                BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(original_store, request_id,
                    {{automatic, ReservationRole::USER_DD}, {transient, ReservationRole::USER_DD},
                     {persistent, ReservationRole::USER_DD}}, FeeMode::PAYMASTER, 101, error), error);
                {
                    LOCK(original.cs_wallet);
                    // These are added while Paymaster already owns all three locks.
                    BOOST_REQUIRE(original.LockCoin(transient));
                    WalletBatch batch{original.GetDatabase()};
                    BOOST_REQUIRE(original.LockCoin(persistent, &batch));
                }
                if (prune) {
                    BOOST_REQUIRE(original_store.TransitionSession(request_id, SessionState::FAILED,
                        PendingPhase::NONE, {}, 102, error));
                }
                std::unique_ptr<wallet::CWallet> restarted;
                wallet::CWallet* wallet = &original;
                if (reload) {
                    restarted = std::make_unique<wallet::CWallet>(m_node.chain.get(), "active-manual-locks-reloaded",
                        DuplicateMockDatabase(original.GetDatabase()));
                    BOOST_REQUIRE(restarted->LoadWallet() == DBErrors::LOAD_OK);
                    wallet = restarted.get();
                }
                PaymasterStore store{*wallet};
                const auto cleanup = [&](std::string& failure) {
                    return prune ? store.PruneFinalSession(request_id, failure)
                                 : store.AbandonUnsignedClientSession(request_id, 103, failure);
                };
                CheckPaymasterWriteFailures(*wallet, 2, cleanup, [&] {
                    for (const auto& input : {automatic, transient, persistent}) {
                        BOOST_CHECK(IsPaymasterInputReserved(*wallet, input));
                        LOCK(wallet->cs_wallet);
                        BOOST_CHECK(wallet->IsLockedCoin(input));
                    }
                });
                BOOST_REQUIRE_MESSAGE(cleanup(error), error);
                for (const auto& input : {automatic, transient, persistent}) {
                    BOOST_CHECK(!IsPaymasterInputReserved(*wallet, input));
                }
                {
                    LOCK(wallet->cs_wallet);
                    BOOST_CHECK(!wallet->IsLockedCoin(automatic));
                    BOOST_CHECK_EQUAL(wallet->IsLockedCoin(transient), !reload);
                    BOOST_CHECK(wallet->IsLockedCoin(persistent));
                    const COutPoint existing{uint256S("f235"), 0};
                    std::vector<COutPoint> listed{existing};
                    wallet->ListLockedCoins(listed);
                    BOOST_CHECK(listed.front() == existing);
                    BOOST_CHECK_EQUAL(std::count(listed.begin(), listed.end(), persistent), 1);
                    BOOST_CHECK_EQUAL(listed.size(), reload ? 2U : 3U);
                }
                wallet::CWallet after_cleanup{m_node.chain.get(), "manual-locks-after-cleanup",
                                              DuplicateMockDatabase(wallet->GetDatabase())};
                BOOST_REQUIRE(after_cleanup.LoadWallet() == DBErrors::LOAD_OK);
                LOCK(after_cleanup.cs_wallet);
                BOOST_CHECK(!after_cleanup.IsLockedCoin(automatic));
                BOOST_CHECK(!after_cleanup.IsLockedCoin(transient));
                BOOST_CHECK(after_cleanup.IsLockedCoin(persistent));
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(manual_unlock_does_not_remove_active_reservation_lock)
{
    ScopedRecoveryMockTime mock_time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440096";
    const COutPoint input{uint256S("f241"), 0};
    const COutPoint failed_input{uint256S("f243"), 0};
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("f242"),
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id,
        {{input, ReservationRole::USER_DD}, {failed_input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error));
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        auto& database = GetMockableDatabase(m_wallet);
        const MockableData before{database.m_records};
        database.FailWriteAt(0);
        BOOST_CHECK(!m_wallet.LockCoin(failed_input, &batch));
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before);
        BOOST_REQUIRE(m_wallet.LockCoin(input, &batch));
        BOOST_REQUIRE(m_wallet.UnlockCoin(input, &batch));
        BOOST_CHECK(m_wallet.IsLockedCoin(input));
        BOOST_REQUIRE(m_wallet.LockCoin(input, &batch));
        BOOST_REQUIRE(m_wallet.UnlockAllCoins());
        BOOST_CHECK(m_wallet.IsLockedCoin(input));
    }
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
    // A rejected manual-lock write must not create an in-memory manual owner.
    auto before_cleanup = DuplicateMockDatabase(m_wallet.GetDatabase());
    BOOST_REQUIRE(store.AbandonUnsignedClientSession(request_id, 102, error));
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(!m_wallet.IsLockedCoin(input));
        BOOST_CHECK(!m_wallet.IsLockedCoin(failed_input));
    }
    wallet::CWallet restarted{m_node.chain.get(), "manual-unlock-active-reservation",
                              std::move(before_cleanup)};
    BOOST_REQUIRE(restarted.LoadWallet() == DBErrors::LOAD_OK);
    {
        LOCK(restarted.cs_wallet);
        BOOST_CHECK(restarted.IsLockedCoin(input));
    }
    BOOST_REQUIRE(PaymasterStore{restarted}.AbandonUnsignedClientSession(request_id, 102, error));
    LOCK(restarted.cs_wallet);
    BOOST_CHECK(!restarted.IsLockedCoin(input));
    BOOST_CHECK(!restarted.IsLockedCoin(failed_input));
}

BOOST_AUTO_TEST_CASE(digidollar_manual_and_paymaster_locks_preserve_each_owner)
{
    const COutPoint input{uint256S("ddf1"), 1};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(m_wallet.LockDigiDollarCoin(input, &batch));
        BOOST_REQUIRE(batch.WritePaymasterLockedUTXO(input));
        m_wallet.LockPaymasterCoin(input);
        BOOST_REQUIRE(m_wallet.LockCoin(input, &batch));
    }
    wallet::CWallet restarted{m_node.chain.get(), "three-lock-owners",
        DuplicateMockDatabase(m_wallet.GetDatabase())};
    BOOST_REQUIRE(restarted.LoadWallet() == DBErrors::LOAD_OK);
    {
        LOCK(restarted.cs_wallet);
        WalletBatch batch{restarted.GetDatabase()};
        BOOST_CHECK(restarted.IsManuallyLockedCoin(input));
        BOOST_CHECK(restarted.IsDigiDollarLockedCoin(input));
        BOOST_REQUIRE(restarted.UnlockCoin(input, &batch));
        BOOST_CHECK(!restarted.IsManuallyLockedCoin(input));
        BOOST_CHECK(restarted.IsDigiDollarLockedCoin(input));
        BOOST_CHECK(restarted.IsLockedCoin(input));
        BOOST_REQUIRE(batch.ErasePaymasterLockedUTXO(input));
        restarted.UnlockPaymasterCoin(input);
        BOOST_CHECK(restarted.IsLockedCoin(input));
    }
    wallet::CWallet internal_only{m_node.chain.get(), "internal-dd-lock-only",
        DuplicateMockDatabase(restarted.GetDatabase())};
    BOOST_REQUIRE(internal_only.LoadWallet() == DBErrors::LOAD_OK);
    LOCK(internal_only.cs_wallet);
    BOOST_CHECK(internal_only.IsDigiDollarLockedCoin(input));
    BOOST_CHECK(!internal_only.IsManuallyLockedCoin(input));
    BOOST_REQUIRE(internal_only.UnlockAllCoins());
    BOOST_CHECK(internal_only.IsLockedCoin(input));
    WalletBatch batch{internal_only.GetDatabase()};
    BOOST_REQUIRE(internal_only.UnlockDigiDollarCoin(input, &batch));
    BOOST_CHECK(!internal_only.IsLockedCoin(input));
}

BOOST_AUTO_TEST_CASE(client_reservation_distinguishes_internal_and_manual_dd_locks)
{
    ScopedRecoveryMockTime mock_time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    const COutPoint input{uint256S("ddf2"), 1};
    const std::string request_id{"550e8400-e29b-41d4-a716-446655449010"};
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("ddf3"),
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(m_wallet.LockDigiDollarCoin(input, &batch));
        BOOST_REQUIRE(m_wallet.LockCoin(input, &batch));
    }
    BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id, {{input, ReservationRole::USER_DD}}, FeeMode::PAYMASTER, 101, error));
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(m_wallet.UnlockCoin(input, &batch));
    }
    BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id, {{input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error), error);
    BOOST_REQUIRE(store.AbandonUnsignedClientSession(request_id, 102, error));
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));
    LOCK(m_wallet.cs_wallet);
    BOOST_CHECK(m_wallet.IsDigiDollarLockedCoin(input));
    BOOST_CHECK(m_wallet.IsLockedCoin(input));
}

BOOST_AUTO_TEST_CASE(legacy_ambiguous_lock_record_is_preserved_as_manual)
{
    ScopedRecoveryMockTime mock_time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440097";
    const COutPoint input{uint256S("f251"), 0};
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("f252"),
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id, {{input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error));
    // Pre-ownership wallets wrote this same byte for automatic and manual locks.
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(
        std::make_pair(DBKeys::LOCKED_UTXO, std::make_pair(input.hash, input.n)), uint8_t{'1'}));
    wallet::CWallet restarted{m_node.chain.get(), "legacy-ambiguous-lock",
                              DuplicateMockDatabase(m_wallet.GetDatabase())};
    BOOST_REQUIRE(restarted.LoadWallet() == DBErrors::LOAD_OK);
    BOOST_REQUIRE(PaymasterStore{restarted}.AbandonUnsignedClientSession(request_id, 102, error));
    BOOST_CHECK(!IsPaymasterInputReserved(restarted, input));
    LOCK(restarted.cs_wallet);
    BOOST_CHECK(restarted.IsLockedCoin(input));
    WalletBatch batch{restarted.GetDatabase()};
    BOOST_REQUIRE(restarted.UnlockCoin(input, &batch));
    BOOST_CHECK(!restarted.IsLockedCoin(input));
}

BOOST_AUTO_TEST_CASE(unknown_lock_owners_fail_closed_without_releasing_reservations)
{
    ScopedRecoveryMockTime mock_time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440098";
    const COutPoint input{uint256S("f261"), 0};
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("f262"),
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id, {{input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error));
    DataStream key_stream;
    key_stream << std::make_pair(DBKeys::LOCKED_UTXO, std::make_pair(input.hash, input.n));
    const SerializeData key{key_stream.begin(), key_stream.end()};
    auto& database = GetMockableDatabase(m_wallet);
    const MockableData valid{database.m_records};
    for (const auto& invalid : std::vector<SerializeData>{{}, {std::byte{0x58}}, {std::byte{0x50}, std::byte{0}}}) {
        database.m_records = valid;
        database.m_records[key] = invalid;
        const MockableData before{database.m_records};
        BOOST_CHECK(!store.AbandonUnsignedClientSession(request_id, 102, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        BOOST_CHECK(database.m_records == before);
        BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
        {
            LOCK(m_wallet.cs_wallet);
            WalletBatch batch{m_wallet.GetDatabase()};
            BOOST_CHECK(!m_wallet.LockCoin(input, &batch));
            BOOST_CHECK(m_wallet.IsLockedCoin(input));
        }
        wallet::CWallet reloaded{m_node.chain.get(), "unknown-coin-lock-owner",
                                 DuplicateMockDatabase(m_wallet.GetDatabase())};
        BOOST_CHECK(reloaded.LoadWallet() == DBErrors::CORRUPT);
    }
}

BOOST_AUTO_TEST_CASE(unsigned_client_cleanup_preserves_later_manual_locks)
{
    ScopedRecoveryMockTime mock_time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440093";
    const COutPoint transient_input{uint256S("f211"), 0};
    const COutPoint persistent_input{uint256S("f212"), 1};
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("f213"),
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id,
        {{transient_input, ReservationRole::USER_DD}, {persistent_input, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, 101, error), error);
    BOOST_REQUIRE_MESSAGE(store.AbandonUnsignedClientSession(request_id, 102, error), error);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(!m_wallet.IsLockedCoin(transient_input));
        BOOST_REQUIRE(!m_wallet.IsLockedCoin(persistent_input));
        BOOST_REQUIRE(m_wallet.LockCoin(transient_input));
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(m_wallet.LockCoin(persistent_input, &batch));
    }
    const auto check_manual_locks = [&] {
        BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, transient_input));
        BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, persistent_input));
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(m_wallet.IsLockedCoin(transient_input));
        BOOST_CHECK(m_wallet.IsLockedCoin(persistent_input));
    };
    const auto check_reloaded_locks = [&] {
        wallet::CWallet restarted{m_node.chain.get(), "manual-lock-cleanup-restart",
                                 DuplicateMockDatabase(m_wallet.GetDatabase())};
        BOOST_REQUIRE(restarted.LoadWallet() == DBErrors::LOAD_OK);
        // Only the explicitly persistent manual lock survives a real load.
        LOCK(restarted.cs_wallet);
        BOOST_CHECK(!restarted.IsLockedCoin(transient_input));
        BOOST_CHECK(restarted.IsLockedCoin(persistent_input));
    };

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_retry{database.m_records};
    database.FailWriteAt(0);
    const bool repeated = store.AbandonUnsignedClientSession(request_id, 103, error);
    const size_t repeated_writes = database.m_write_count;
    database.ClearFailureInjection();
    BOOST_REQUIRE_MESSAGE(repeated, error);
    BOOST_CHECK_EQUAL(repeated_writes, 0U);
    BOOST_CHECK(database.m_records == before_retry);
    check_manual_locks();
    check_reloaded_locks();

    // Pruning may remove historical records, but no longer owns these locks.
    CheckPaymasterWriteFailures(m_wallet, 1,
        [&](std::string& failure) { return store.PruneFinalSession(request_id, failure); },
        check_manual_locks);
    BOOST_REQUIRE_MESSAGE(store.PruneFinalSession(request_id, error), error);
    check_manual_locks();
    check_reloaded_locks();
    BOOST_CHECK(store.CreateOrJoinSession(request_id, uint256S("f213"),
        FeeMode::PAYMASTER, 104, session, error) == CreatePaymasterSessionResult::FINAL_TOMBSTONE);
}

BOOST_AUTO_TEST_CASE(unsigned_client_cleanup_rejects_unreadable_reservations)
{
    ScopedRecoveryMockTime mock_time{100};
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    constexpr auto request_id = "550e8400-e29b-41d4-a716-446655440094";
    const COutPoint input{uint256S("f221"), 0};
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256S("f222"),
        FeeMode::PAYMASTER, 100, session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, request_id,
        {{input, ReservationRole::USER_DD}}, FeeMode::PAYMASTER, 101, error), error);
    InputReservation reservation;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterReservation(input, reservation));
    }
    BOOST_REQUIRE_MESSAGE(store.AbandonUnsignedClientSession(request_id, 102, error), error);
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(m_wallet.LockCoin(input, &batch));
    }

    DataStream key_stream;
    key_stream << std::make_pair(DBKeys::PAYMASTER_RESERVATION, input);
    const SerializeData key{key_stream.begin(), key_stream.end()};
    auto& database = GetMockableDatabase(m_wallet);
    for (const bool unknown_version : {false, true}) {
        BOOST_TEST_CONTEXT("unknown reservation version " << unknown_version) {
            CDataStream value{SER_DISK, CLIENT_VERSION};
            if (unknown_version) {
                InputReservation future{reservation};
                future.version = InputReservation::CURRENT_VERSION + 1;
                value << future;
            } else {
                // A present, truncated current record produces READ_ERROR.
                value << InputReservation::CURRENT_VERSION;
            }
            database.m_records[key] = SerializeData{value.begin(), value.end()};
            const MockableData before{database.m_records};
            const char* expected_error = unknown_version
                ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=InputReservation found=2 expected=1"
                : "PAYMASTER_INVALID_PERSISTED_RESERVATION";
            BOOST_CHECK(!store.AbandonUnsignedClientSession(request_id, 103, error));
            BOOST_CHECK_EQUAL(error, expected_error);
            BOOST_CHECK(database.m_records == before);
            BOOST_CHECK(!store.PruneFinalSession(request_id, error));
            BOOST_CHECK_EQUAL(error, expected_error);
            BOOST_CHECK(database.m_records == before);
            LOCK(m_wallet.cs_wallet);
            BOOST_CHECK(m_wallet.IsLockedCoin(input));
        }
    }
}

BOOST_AUTO_TEST_CASE(client_view_recovery_read_failures_block_rpc_actions)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    std::string error;
    // A valid first list entry must not turn a later failure into partial success.
    PaymentSession first;
    BOOST_REQUIRE(store.CreateOrJoinSession("550e8400-e29b-41d4-a716-4466554400d0",
        uint256S("d0"), FeeMode::PAYMASTER, 100, first, error) == CreatePaymasterSessionResult::CREATED);
    paymaster_app::ClientSessionView view;
    BOOST_REQUIRE_MESSAGE(paymaster_app::LoadClientSessionView(store, session, 110, view, error), error);
    BOOST_CHECK(!view.recovery);
    BOOST_CHECK_EQUAL(view.artifact, "user_psbt");
    BOOST_CHECK(std::find(view.allowed_actions.begin(), view.allowed_actions.end(), "retry_same") != view.allowed_actions.end());
    const AlternativeRecoveryRecord recovery = MakeClientViewRecovery(session, artifacts);
    auto& database = GetMockableDatabase(m_wallet);
    const auto absent_rows = database.m_records;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAlternativeRecovery(recovery));
        BOOST_REQUIRE(batch.WritePaymasterAlternativeRecoveryRequest(session.request_id, recovery.recovery_id));
    }
    BOOST_REQUIRE_MESSAGE(paymaster_app::LoadClientSessionView(store, session, 110, view, error), error);
    BOOST_REQUIRE(view.recovery);
    BOOST_CHECK_EQUAL(view.artifact, "alternative_recovery");
    BOOST_CHECK(std::find(view.allowed_actions.begin(), view.allowed_actions.end(), "retry_same") == view.allowed_actions.end());

    for (int scenario = 0; scenario < 7; ++scenario) {
        BOOST_TEST_CONTEXT("recovery read scenario " << scenario) {
            database.m_records = absent_rows;
            const char* expected_error = "PAYMASTER_RECOVERY_DATABASE_READ";
            {
                LOCK(m_wallet.cs_wallet);
                auto batch = m_wallet.GetDatabase().MakeBatch();
                const auto index = std::make_pair(DBKeys::PAYMASTER_ALT_RECOVERY_REQUEST, session.request_id);
                BOOST_REQUIRE(batch->Write(index, recovery.recovery_id));
                if (scenario == 0) {
                    BOOST_REQUIRE(batch->Write(index, uint8_t{0})); // Truncated index.
                } else if (scenario == 1) {
                    // Existing index with no target must not mean no recovery.
                } else if (scenario == 2 || scenario == 3) {
                    const uint16_t version = AlternativeRecoveryRecord::CURRENT_VERSION + (scenario == 3);
                    BOOST_REQUIRE(batch->Write(std::make_pair(DBKeys::PAYMASTER_ALT_RECOVERY, recovery.recovery_id), version));
                    if (scenario == 3) expected_error = "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION";
                } else {
                    auto invalid = recovery;
                    if (scenario == 4) invalid.provider_side = true;
                    if (scenario == 5) invalid.request_id = first.request_id;
                    if (scenario == 6) {
                        invalid.session_id = first.session_id;
                        expected_error = "PAYMASTER_RECOVERY_SESSION_CONFLICT";
                    }
                    invalid.recovery_id = GetAlternativeRecoveryId(invalid.request_id, invalid.session_id,
                        invalid.recovery_provider_id, invalid.client_nonce);
                    BOOST_REQUIRE(batch->Write(index, invalid.recovery_id));
                    BOOST_REQUIRE(batch->Write(std::make_pair(DBKeys::PAYMASTER_ALT_RECOVERY, invalid.recovery_id), invalid));
                }
            }
            CheckUnreadableClientArtifact(*this, session, expected_error);
        }
    }
}

BOOST_AUTO_TEST_CASE(client_view_unsigned_authority_failure_returns_no_actions)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    session.state = SessionState::AUTHORIZED;
    session.pending_phase = PendingPhase::NONE;
    auto& attempt = artifacts.attempt;
    attempt.state = AttemptState::QUOTED;
    attempt.user_signed_psbt.clear();
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterSession(session));
        BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(batch.WritePaymasterReservation({InputReservation::CURRENT_VERSION,
            artifacts.user_input, session.request_id, session.session_id,
            ReservationRole::USER_DD, false, 101}));
    }
    PaymasterStore store{m_wallet};
    paymaster_app::ClientSessionView view;
    std::string error;
    BOOST_REQUIRE_MESSAGE(paymaster_app::LoadClientSessionView(store, session, 110, view, error), error);
    BOOST_CHECK(std::find(view.allowed_actions.begin(), view.allowed_actions.end(), "abandon_unsigned") != view.allowed_actions.end());
    UserAuthorizationRecord unknown;
    ++unknown.version;
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(
        std::make_pair(DBKeys::PAYMASTER_USER_AUTH, attempt.commit_key), unknown));
    CheckUnreadableClientArtifact(*this, session, "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ");
    ProviderAttempt selected;
    PaymentIntent intent;
    PaymasterQuote quote;
    LOCK(m_wallet.cs_wallet);
    BOOST_CHECK(!paymaster_app::FindDurableClientAuthorizationAttempt(m_wallet, store, session, 110,
        selected, intent, quote, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_SUBMIT_AUTHORIZATION_DATABASE_READ");
}

BOOST_AUTO_TEST_CASE(client_view_result_read_failures_and_bindings_block_rpc_actions)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    paymaster_app::ClientSessionView view;
    std::string error;
    BOOST_REQUIRE_MESSAGE(paymaster_app::LoadClientSessionView(store, session, 110, view, error), error);
    BOOST_CHECK(!view.provider_result);
    const PaymasterResult result = MakeClientViewResult(artifacts);
    auto& database = GetMockableDatabase(m_wallet);
    const auto absent_rows = database.m_records;
    const auto key = std::make_pair(DBKeys::PAYMASTER_RESULT, artifacts.attempt.commit_key);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterResult(result));
    }
    BOOST_REQUIRE_MESSAGE(paymaster_app::LoadClientSessionView(store, session, 110, view, error), error);
    BOOST_REQUIRE(view.provider_result);
    BOOST_CHECK(view.provider_result->status == PaymasterResultStatus::USER_PSBT_ACCEPTED);

    for (int scenario = 0; scenario < 8; ++scenario) {
        BOOST_TEST_CONTEXT("result read scenario " << scenario) {
            database.m_records = absent_rows;
            const char* expected_error = "PAYMASTER_RESULT_DATABASE_READ";
            {
                LOCK(m_wallet.cs_wallet);
                auto batch = m_wallet.GetDatabase().MakeBatch();
                if (scenario <= 1) {
                    const uint16_t version = PaymasterResult::CURRENT_VERSION + scenario;
                    BOOST_REQUIRE(batch->Write(key, version));
                    if (scenario == 1) expected_error = "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION";
                } else {
                    auto invalid = result;
                    if (scenario == 2) invalid.commit_key = uint256S("d5");
                    if (scenario == 3) invalid.identity_signature.resize(63);
                    if (scenario == 4) invalid.txid = artifacts.attempt.unsigned_txid;
                    if (scenario == 5 || scenario == 6) {
                        if (scenario == 5) invalid.genesis_hash = uint256S("d6");
                        if (scenario == 6) invalid.provider_id = uint256S("d7");
                        expected_error = "PAYMASTER_RESULT_BINDING_MISMATCH";
                    }
                    if (scenario == 7) {
                        invalid.identity_signature.assign(64, 0);
                        expected_error = "PAYMASTER_INVALID_RESULT_SIGNATURE";
                    }
                    BOOST_REQUIRE(batch->Write(key, invalid));
                    if (scenario >= 5) {
                        // Storage shape validation must not replace the view's
                        // expected-network/provider/signature validation.
                        PaymasterResult decoded;
                        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterResultWithStatus(
                            artifacts.attempt.commit_key, decoded) == DatabaseReadStatus::FOUND);
                    }
                }
            }
            CheckUnreadableClientArtifact(*this, session, expected_error);
        }
    }
}

BOOST_AUTO_TEST_CASE(client_recovery_status_getter_preserves_absence_and_bool_compatibility)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const auto absent_rows = database.m_records;
    const AlternativeRecoveryRecord recovery = MakeClientViewRecovery(session, artifacts);
    const auto index = std::make_pair(DBKeys::PAYMASTER_ALT_RECOVERY_REQUEST, session.request_id);
    const auto check_status = [&](DatabaseReadStatus expected) {
        const auto before = database.m_records;
        AlternativeRecoveryRecord decoded;
        BOOST_CHECK(store.GetAlternativeRecoveryWithStatus(session.request_id, decoded) == expected);
        BOOST_CHECK_EQUAL(store.GetAlternativeRecovery(session.request_id, decoded), expected == DatabaseReadStatus::FOUND);
        if (expected == DatabaseReadStatus::FOUND) BOOST_CHECK(decoded.recovery_id == recovery.recovery_id);
        BOOST_CHECK(database.m_records == before);
    };
    check_status(DatabaseReadStatus::NOT_FOUND);
    database.m_pass = false;
    check_status(DatabaseReadStatus::READ_ERROR);
    database.m_pass = true;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAlternativeRecovery(recovery));
        BOOST_REQUIRE(batch.WritePaymasterAlternativeRecoveryRequest(session.request_id, recovery.recovery_id));
    }
    check_status(DatabaseReadStatus::FOUND);
    for (int scenario = 0; scenario < 6; ++scenario) {
        BOOST_TEST_CONTEXT("recovery getter scenario " << scenario) {
            database.m_records = absent_rows;
            {
                LOCK(m_wallet.cs_wallet);
                auto batch = m_wallet.GetDatabase().MakeBatch();
                BOOST_REQUIRE(batch->Write(index, recovery.recovery_id));
                if (scenario == 0) {
                    BOOST_REQUIRE(batch->Write(index, uint8_t{0}));
                } else if (scenario == 1) {
                    // A dangling index is a read error, not absence.
                } else if (scenario == 2 || scenario == 3) {
                    const uint16_t version = AlternativeRecoveryRecord::CURRENT_VERSION + (scenario == 3);
                    BOOST_REQUIRE(batch->Write(std::make_pair(DBKeys::PAYMASTER_ALT_RECOVERY, recovery.recovery_id), version));
                } else {
                    auto invalid = recovery;
                    if (scenario == 4) invalid.provider_side = true;
                    if (scenario == 5) invalid.request_id = "550e8400-e29b-41d4-a716-4466554400d8";
                    invalid.recovery_id = GetAlternativeRecoveryId(invalid.request_id, invalid.session_id,
                        invalid.recovery_provider_id, invalid.client_nonce);
                    BOOST_REQUIRE(batch->Write(index, invalid.recovery_id));
                    BOOST_REQUIRE(batch->Write(std::make_pair(DBKeys::PAYMASTER_ALT_RECOVERY, invalid.recovery_id), invalid));
                }
            }
            check_status(scenario == 3 ? DatabaseReadStatus::UNSUPPORTED_VERSION : DatabaseReadStatus::READ_ERROR);
        }
    }
}

BOOST_AUTO_TEST_CASE(client_result_status_getter_preserves_absence_and_bool_compatibility)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const PaymasterResult result = MakeClientViewResult(artifacts);
    const auto key = std::make_pair(DBKeys::PAYMASTER_RESULT, artifacts.attempt.commit_key);
    const auto check_status = [&](DatabaseReadStatus expected) {
        const auto before = database.m_records;
        PaymasterResult decoded;
        BOOST_CHECK(store.GetProviderResultWithStatus(artifacts.attempt.commit_key, decoded) == expected);
        BOOST_CHECK_EQUAL(store.GetProviderResult(artifacts.attempt.commit_key, decoded), expected == DatabaseReadStatus::FOUND);
        if (expected == DatabaseReadStatus::FOUND) BOOST_CHECK(decoded.commit_key == artifacts.attempt.commit_key);
        BOOST_CHECK(database.m_records == before);
    };
    check_status(DatabaseReadStatus::NOT_FOUND);
    database.m_pass = false;
    check_status(DatabaseReadStatus::READ_ERROR);
    database.m_pass = true;
    for (const auto status : {PaymasterResultStatus::NO_FINAL_COMMIT, PaymasterResultStatus::USER_PSBT_ACCEPTED,
                             PaymasterResultStatus::FINAL_COMMITTED, PaymasterResultStatus::BROADCAST_ATTEMPTED,
                             PaymasterResultStatus::SLOT_UNAVAILABLE, PaymasterResultStatus::REJECTED}) {
        auto valid = result;
        valid.status = status;
        if (status == PaymasterResultStatus::FINAL_COMMITTED || status == PaymasterResultStatus::BROADCAST_ATTEMPTED) {
            valid.final_transaction = artifacts.final_transaction;
            valid.txid = CTransaction{artifacts.final_transaction}.GetHash();
            valid.raw_transaction_hash = CTransaction{artifacts.final_transaction}.GetWitnessHash();
        }
        {
            LOCK(m_wallet.cs_wallet);
            BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterResult(valid));
        }
        check_status(DatabaseReadStatus::FOUND);
    }
    for (int scenario = 0; scenario < 5; ++scenario) {
        BOOST_TEST_CONTEXT("result getter scenario " << scenario) {
            {
                LOCK(m_wallet.cs_wallet);
                auto batch = m_wallet.GetDatabase().MakeBatch();
                if (scenario <= 1) {
                    const uint16_t version = PaymasterResult::CURRENT_VERSION + scenario;
                    BOOST_REQUIRE(batch->Write(key, version));
                } else {
                    auto invalid = result;
                    if (scenario == 2) invalid.commit_key = uint256S("d5");
                    if (scenario == 3) invalid.identity_signature.resize(63);
                    if (scenario == 4) invalid.txid = artifacts.attempt.unsigned_txid;
                    BOOST_REQUIRE(batch->Write(key, invalid));
                }
            }
            check_status(scenario == 1 ? DatabaseReadStatus::UNSUPPORTED_VERSION : DatabaseReadStatus::READ_ERROR);
        }
    }
}

BOOST_AUTO_TEST_CASE(client_expected_result_quarantine_survives_initial_authority_read_failure)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const auto intact = database.m_records;
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    for (int scenario{0}; scenario < 5; ++scenario) {
        BOOST_TEST_CONTEXT("initial authority read " << scenario) {
            database.m_records = intact;
            SetMockTime(110);
            Manager manager{true};
            context.paymaster = &manager;
            PaymasterResultMessage message;
            message.request_id = session.request_id;
            message.session_id = session.session_id;
            message.result = MakeClientViewResult(artifacts);
            const auto bytes = SerializePaymasterTestObject(message);
            const uint256 id{Hash(bytes)};
            PaymasterSubmit submit;
            submit.provider_id = artifacts.attempt.provider_id;
            submit.request_id = session.request_id;
            submit.session_id = session.session_id;
            BOOST_REQUIRE(manager.QueueOutboundDirectMessage(41, uint256S("a200"), 100, submit, 110));
            BOOST_REQUIRE(manager.EnqueueNetworkDirectMessage(41, id, bytes.size(), message, 110,
                41, {1, 2, 3}, DirectAdmissionClass::RESPONSE) == DirectEnqueueResult::ACCEPTED);
            if (scenario == 0) {
                database.m_pass = false;
            } else {
                auto batch = database.MakeBatch();
                if (scenario <= 2)
                    BOOST_REQUIRE(batch->Write(std::make_pair(DBKeys::PAYMASTER_SESSION, session.request_id),
                        uint16_t(PaymentSession::CURRENT_VERSION + (scenario == 2))));
                else
                    BOOST_REQUIRE(batch->Write(std::make_pair(DBKeys::PAYMASTER_ATTEMPT, artifacts.attempt.attempt_id),
                        uint16_t(ProviderAttempt::CURRENT_VERSION + (scenario == 4))));
            }
            const auto damaged = database.m_records;
            BOOST_CHECK_THROW(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError);
            database.m_pass = true;
            BOOST_CHECK(database.m_records == damaged);
            manager.ForgetDirectPeer(41);
            SetMockTime(110 + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
            PaymasterCapacityRequest unrelated;
            unrelated.provider_id = artifacts.attempt.provider_id;
            unrelated.request_id = "550e8400-e29b-41d4-a716-446655440099";
            unrelated.session_id = uint256S("a299");
            BOOST_REQUIRE(manager.EnqueueDirectMessage(42, uint256S("a298"), 100, unrelated, GetTime()));
            BOOST_REQUIRE(manager.AcknowledgeDirectMessagesIfPresent({uint256S("a298")}));
            manager.PruneDirectMessages(GetTime());
            BOOST_REQUIRE_EQUAL(manager.DirectMessageCount(), 1U);
            {
                const auto lease = manager.LeaseResults(session.request_id, session.session_id, artifacts.attempt.provider_id, 1);
                BOOST_REQUIRE_EQUAL(lease.Messages().size(), 1U);
                BOOST_CHECK(lease.Messages().front().quarantined_result);
                BOOST_CHECK(!lease.Messages().front().retained_result);
            }
            database.m_records = intact;
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
            const auto accepted = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
            BOOST_CHECK(accepted.processed.value_or(false));
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
            PaymasterResult saved;
            BOOST_REQUIRE(store.GetProviderResult(artifacts.attempt.commit_key, saved));
            BOOST_CHECK(SerializePaymasterTestObject(saved) == SerializePaymasterTestObject(message.result));
            const auto committed = database.m_records;
            BOOST_CHECK(!paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id).processed.value_or(false));
            BOOST_CHECK(database.m_records == committed);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
        }
    }
}

BOOST_AUTO_TEST_CASE(client_result_artifact_failure_retains_incoming_message)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const auto intact_rows = database.m_records;
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    for (const bool final_result : {false, true}) {
        for (int damage = 0; damage < 5; ++damage) {
            BOOST_TEST_CONTEXT("final=" << final_result << " damaged artifact=" << damage) {
                database.m_records = intact_rows;
                Manager manager{true};
                context.paymaster = &manager;
                PaymasterResultMessage message;
                message.request_id = session.request_id;
                message.session_id = session.session_id;
                message.result = MakeClientViewResult(artifacts);
                if (final_result) {
                    message.result.status = PaymasterResultStatus::FINAL_COMMITTED;
                    message.result.final_transaction = artifacts.final_transaction;
                    message.result.txid = CTransaction{artifacts.final_transaction}.GetHash();
                    message.result.raw_transaction_hash = CTransaction{artifacts.final_transaction}.GetWitnessHash();
                    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
                        GetPaymasterResultSignatureHash(message.result), message.result.identity_signature, nullptr, uint256{}));
                }
                const auto encoded = SerializePaymasterTestObject(message);
                BOOST_REQUIRE(manager.EnqueueDirectMessage(41, Hash(encoded), encoded.size(), DirectPayload{message}, 110));

                ProviderAttempt damaged{artifacts.attempt};
                if (damage == 0) damaged.unsigned_psbt = {0xff};
                if (damage == 1) damaged.signed_quote = {0xff};
                if (damage == 2) damaged.capacity_snapshot.capacity_proof = {0xff};
                if (damage == 3) damaged.unsigned_txid = uint256S("f5");
                if (damage == 4) damaged.intent_hash = uint256S("f6");
                WITH_LOCK(m_wallet.cs_wallet, BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(damaged)));
                const auto damaged_rows = database.m_records;
                BOOST_CHECK_EXCEPTION(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError,
                    [](const ApplicationError& failure) {
                        return failure.kind == ErrorKind::WALLET && failure.disposition == ErrorDisposition::RECONCILE && !failure.session_absent;
                    });
                BOOST_CHECK(database.m_records == damaged_rows);
                BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));

                // Enqueue pruning is independent of wallet maintenance success.
                // An unrelated request must not erase this authenticated reply.
                PaymasterCapacityRequest unrelated;
                unrelated.genesis_hash = artifacts.genesis_hash;
                unrelated.provider_id = artifacts.attempt.provider_id;
                unrelated.request_id = "550e8400-e29b-41d4-a716-446655440099";
                unrelated.session_id = uint256S("99");
                unrelated.client_nonce = uint256S("98");
                unrelated.created_at = 110 + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1;
                unrelated.expires_at = unrelated.created_at + MAX_DIRECT_MESSAGE_TTL_SECONDS;
                const auto other_bytes = SerializePaymasterTestObject(unrelated);
                BOOST_REQUIRE(manager.EnqueueDirectMessage(42, Hash(other_bytes), other_bytes.size(), DirectPayload{unrelated}, unrelated.created_at));
                BOOST_REQUIRE(manager.AcknowledgeDirectMessagesIfPresent({Hash(other_bytes)}));
                manager.PruneDirectMessages(110 + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
                BOOST_REQUIRE_EQUAL(manager.DirectMessageCount(), 1U);
                BOOST_CHECK(database.m_records == damaged_rows);

                database.m_records = intact_rows;
                if (!final_result) {
                    const auto accepted = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
                    BOOST_CHECK(accepted.processed.value_or(false));
                    BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
                    PaymasterResult saved;
                    BOOST_REQUIRE(store.GetProviderResult(artifacts.attempt.commit_key, saved));
                    BOOST_CHECK(SerializePaymasterTestObject(saved) == SerializePaymasterTestObject(message.result));
                    const auto accepted_rows = database.m_records;
                    BOOST_CHECK(!paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id).processed.value_or(false));
                    BOOST_CHECK(database.m_records == accepted_rows);
                } else {
                    // This fixture has signed template inputs, not active-chain
                    // funding. Retention alone must not insert or broadcast it.
                    BOOST_CHECK(!m_node.mempool->get(*message.result.txid));
                    BOOST_CHECK(database.m_records == intact_rows);
                }
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(client_result_retention_requires_accepted_current_identity_binding)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    const auto unchanged = GetMockableDatabase(m_wallet).m_records;
    for (const bool recovering : {false, true}) {
        for (int scenario = 0; scenario < 9; ++scenario) {
            BOOST_TEST_CONTEXT("recovery=" << recovering << " binding=" << scenario) {
                Manager manager{true};
                ProviderAttempt attempt{artifacts.attempt};
                AlternativeRecoveryRecord recovery;
                recovery.request_id = session.request_id;
                recovery.session_id = session.session_id;
                recovery.recovery_id = uint256S("f1");
                recovery.recovery_provider_id = attempt.provider_id;
                recovery.recovery_provider_identity_key = attempt.provider_identity_key;
                recovery.recovery_authorization.request_id = session.request_id;
                recovery.recovery_authorization.session_id = session.session_id;
                recovery.recovery_authorization.recovery_id = recovery.recovery_id;
                recovery.recovery_authorization.recovery_provider_id = attempt.provider_id;
                recovery.recovery_authorization.recovery_commit_key = attempt.commit_key;
                recovery.recovery_authorization.recovery_request_hash = uint256S("f2");
                recovery.recovery_authorization.authorization_commitment = GetRecoveryAuthorizationCommitment(recovery.recovery_authorization);
                recovery.accepted_recovery_authorization_commitment = recovery.recovery_authorization.authorization_commitment;
                recovery.recovery_authorization_accepted_at = 102;
                PaymasterResult result = MakeClientViewResult(artifacts);
                std::string received_request_id = session.request_id;
                uint256 received_session_id = session.session_id;
                if (scenario == 1) {
                    attempt.client_manifest.version++;
                    attempt.client_manifest.manifest_id = GetClientAuthorizationManifestId(attempt.client_manifest);
                    attempt.accepted_client_manifest_id = attempt.client_manifest.manifest_id;
                    recovery.recovery_authorization.version++;
                    recovery.recovery_authorization.authorization_commitment = GetRecoveryAuthorizationCommitment(recovery.recovery_authorization);
                    recovery.accepted_recovery_authorization_commitment = recovery.recovery_authorization.authorization_commitment;
                }
                if (scenario == 2) {
                    attempt.accepted_client_manifest_id.SetNull();
                    recovery.accepted_recovery_authorization_commitment.SetNull();
                }
                if (scenario == 3) result.identity_signature.back() ^= 1;
                if (scenario == 4) result.genesis_hash = uint256S("f3");
                if (scenario == 5) received_request_id = "550e8400-e29b-41d4-a716-446655440099";
                if (scenario == 6) received_session_id = uint256S("f6");
                if (scenario == 7) result.provider_id = uint256S("f7");
                if (scenario == 8) result.commit_key = uint256S("f8");
                if (scenario == 4 || scenario == 7 || scenario == 8) {
                    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
                        GetPaymasterResultSignatureHash(result), result.identity_signature, nullptr, uint256{}));
                }
                DirectPayload payload;
                if (recovering) {
                    AlternativeRecoveryResultMessage message;
                    message.request_id = received_request_id;
                    message.session_id = received_session_id;
                    message.recovery_id = recovery.recovery_id;
                    message.recovery_request_hash = recovery.recovery_authorization.recovery_request_hash;
                    message.result = result;
                    payload = message;
                } else {
                    PaymasterResultMessage message;
                    message.request_id = received_request_id;
                    message.session_id = received_session_id;
                    message.result = result;
                    payload = message;
                }
                BOOST_REQUIRE(manager.EnqueueDirectMessage(41, uint256S("f4"), 100, payload, 110));
                {
                    auto lease = recovering
                        ? manager.LeaseRecoveryResults(received_request_id, received_session_id, result.provider_id, 1)
                        : manager.LeaseResults(received_request_id, received_session_id, result.provider_id, 1);
                    BOOST_REQUIRE_EQUAL(lease.Messages().size(), 1U);
                    std::string error;
                    const auto retained = recovering
                        ? paymaster_app::RetainAuthenticatedClientResult(manager, lease.Messages().front(), session, recovery, 110, error)
                        : paymaster_app::RetainAuthenticatedClientResult(manager, lease.Messages().front(), session, attempt, 110, error);
                    BOOST_CHECK(retained == (scenario == 0 ? paymaster_app::ClientResultRetention::RETAINED : paymaster_app::ClientResultRetention::UNAUTHENTICATED));
                    BOOST_CHECK(error.empty());
                }
                manager.PruneDirectMessages(110 + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
                BOOST_CHECK_EQUAL(manager.DirectMessageCount(), scenario == 0 ? 1U : 0U);
                BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == unchanged);
                BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(client_result_read_failure_retains_incoming_message)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const auto absent_rows = database.m_records;
    const auto key = std::make_pair(DBKeys::PAYMASTER_RESULT, artifacts.attempt.commit_key);
    PaymasterResultMessage message;
    message.request_id = session.request_id;
    message.session_id = session.session_id;
    message.result = MakeClientViewResult(artifacts);
    const auto encoded = SerializePaymasterTestObject(message);
    const uint256 message_id{Hash(encoded)};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    for (int scenario = 0; scenario < 3; ++scenario) {
        BOOST_TEST_CONTEXT("prior result scenario " << scenario) {
            database.m_records = absent_rows;
            Manager manager{true};
            context.paymaster = &manager;
            BOOST_REQUIRE(manager.EnqueueDirectMessage(41, message_id, encoded.size(), DirectPayload{message}, 110));
            {
                LOCK(m_wallet.cs_wallet);
                auto batch = m_wallet.GetDatabase().MakeBatch();
                if (scenario < 2) {
                    BOOST_REQUIRE(batch->Write(key, uint16_t(PaymasterResult::CURRENT_VERSION + scenario)));
                } else {
                    auto previous = message.result;
                    previous.result_sequence = 5;
                    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
                        GetPaymasterResultSignatureHash(previous), previous.identity_signature, nullptr, uint256{}));
                    BOOST_REQUIRE(batch->Write(key, previous));
                }
            }
            const auto before = database.m_records;
            const char* expected_error = scenario == 0 ? "PAYMASTER_RESULT_DATABASE_READ" :
                scenario == 1 ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_INVALID_RESULT_SEQUENCE";
            BOOST_CHECK_EXCEPTION(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError,
                [&](const ApplicationError& failure) {
                    return failure.code == expected_error &&
                        failure.kind == (scenario == 2 ? ErrorKind::INVALID_INPUT : ErrorKind::WALLET) &&
                        failure.disposition == ErrorDisposition::RECONCILE && !failure.session_absent;
                });
            BOOST_CHECK(database.m_records == before);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), scenario == 2 ? 0U : 1U);
            if (scenario < 2) {
                manager.PruneDirectMessages(110 + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
                BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 1U);
                const auto retained = manager.TakeResults(session.request_id, session.session_id, artifacts.attempt.provider_id, 1);
                BOOST_REQUIRE_EQUAL(retained.size(), 1U);
                BOOST_CHECK(retained.front().message_id == message_id);
            }
        }
    }
    // Genuine absence still accepts the first authenticated result.
    database.m_records = absent_rows;
    Manager manager{true};
    context.paymaster = &manager;
    BOOST_REQUIRE(manager.EnqueueDirectMessage(41, message_id, encoded.size(), DirectPayload{message}, 110));
    const auto accepted = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
    BOOST_CHECK(accepted.processed.value_or(false));
    BOOST_REQUIRE(accepted.result_sequence);
    BOOST_CHECK_EQUAL(*accepted.result_sequence, 1U);
    BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
    PaymasterResult persisted;
    BOOST_REQUIRE(store.GetProviderResult(artifacts.attempt.commit_key, persisted));
    BOOST_CHECK(SerializePaymasterTestObject(persisted) == SerializePaymasterTestObject(message.result));
}

BOOST_AUTO_TEST_CASE(client_result_corrupt_predecessor_retains_incoming_message)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const auto absent_rows = database.m_records;
    PaymasterResultMessage message;
    message.request_id = session.request_id;
    message.session_id = session.session_id;
    message.result = MakeClientViewResult(artifacts);
    const auto encoded = SerializePaymasterTestObject(message);
    const uint256 message_id{Hash(encoded)};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    for (int scenario = 0; scenario < 4; ++scenario) {
        BOOST_TEST_CONTEXT("readable corrupt predecessor " << scenario) {
            database.m_records = absent_rows;
            PaymasterResult previous{message.result};
            if (scenario == 0) previous.result_sequence = 5; // Old signature, higher sequence.
            if (scenario == 1) previous.identity_signature.back() ^= 1;
            if (scenario == 2) previous.genesis_hash = uint256S("bad1");
            if (scenario == 3) previous.provider_id = uint256S("bad2");
            {
                LOCK(m_wallet.cs_wallet);
                BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(
                    std::make_pair(DBKeys::PAYMASTER_RESULT, artifacts.attempt.commit_key), previous));
            }
            PaymasterResult readable;
            BOOST_REQUIRE(store.GetProviderResultWithStatus(artifacts.attempt.commit_key, readable) == DatabaseReadStatus::FOUND);
            const auto before = database.m_records;
            Manager manager{true};
            context.paymaster = &manager;
            BOOST_REQUIRE(manager.EnqueueDirectMessage(41, message_id, encoded.size(), DirectPayload{message}, 110));
            BOOST_CHECK_EXCEPTION(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError,
                [](const ApplicationError& failure) {
                    return failure.kind == ErrorKind::WALLET && failure.code == "PAYMASTER_RESULT_DATABASE_READ" &&
                           failure.disposition == ErrorDisposition::RECONCILE && !failure.session_absent;
                });
            BOOST_CHECK(database.m_records == before);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
            manager.PruneDirectMessages(110 + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
            BOOST_REQUIRE_EQUAL(manager.DirectMessageCount(), 1U);

            // Repair only the local predecessor. The original retained inbox
            // entry must be accepted without retransmission or new authority.
            database.m_records = absent_rows;
            const auto accepted = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
            BOOST_CHECK(accepted.processed.value_or(false));
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
            PaymasterResult persisted;
            BOOST_REQUIRE(store.GetProviderResult(artifacts.attempt.commit_key, persisted));
            BOOST_CHECK(SerializePaymasterTestObject(persisted) == SerializePaymasterTestObject(message.result));
            const auto accepted_rows = database.m_records;
            BOOST_CHECK(!paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id).processed.value_or(false));
            BOOST_CHECK(database.m_records == accepted_rows);
        }
    }
}

BOOST_AUTO_TEST_CASE(client_result_local_write_failure_retains_incoming_message)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    auto& database = GetMockableDatabase(m_wallet);
    const auto original = database.m_records;
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    for (int boundary = 0; boundary < 3; ++boundary) {
        BOOST_TEST_CONTEXT("local persistence boundary " << boundary) {
            SetMockTime(110);
            database.m_records = original;
            Manager manager{true};
            context.paymaster = &manager;
            PaymasterResultMessage message;
            message.request_id = session.request_id;
            message.session_id = session.session_id;
            message.result = MakeClientViewResult(artifacts);
            const auto bytes = SerializePaymasterTestObject(message);
            BOOST_REQUIRE(manager.EnqueueDirectMessage(41, Hash(bytes), bytes.size(), DirectPayload{message}, 110));
            if (boundary == 0) database.m_txn_pass = false;
            if (boundary == 1) database.FailWriteAt(0);
            if (boundary == 2) database.FailCommit();
            const char* expected = boundary == 0 ? "PAYMASTER_DATABASE_BEGIN" :
                boundary == 1 ? "PAYMASTER_DATABASE_WRITE" : "PAYMASTER_DATABASE_COMMIT";
            BOOST_CHECK_EXCEPTION(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError,
                [&](const ApplicationError& failure) { return failure.code == expected; });
            database.m_txn_pass = true;
            database.ClearFailureInjection();
            BOOST_CHECK(database.m_records == original);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 1U);
            SetMockTime(110 + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
            manager.PruneDirectMessages(GetTime());
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 1U);
            const auto retry = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
            BOOST_CHECK(retry.processed.value_or(false));
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
            PaymasterResult saved;
            BOOST_REQUIRE(PaymasterStore{m_wallet}.GetProviderResultWithStatus(artifacts.attempt.commit_key, saved) == DatabaseReadStatus::FOUND);
            BOOST_CHECK(SerializePaymasterTestObject(saved) == SerializePaymasterTestObject(message.result));
        }
    }
}

BOOST_AUTO_TEST_CASE(client_final_preflight_failure_retains_incoming_message)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    PaymasterResultMessage message;
    message.request_id = session.request_id;
    message.session_id = session.session_id;
    message.result = MakeClientViewResult(artifacts);
    message.result.status = PaymasterResultStatus::FINAL_COMMITTED;
    message.result.txid = CTransaction{artifacts.final_transaction}.GetHash();
    message.result.raw_transaction_hash = CTransaction{artifacts.final_transaction}.GetWitnessHash();
    message.result.final_transaction = artifacts.final_transaction;
    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
        GetPaymasterResultSignatureHash(message.result), message.result.identity_signature, nullptr, uint256{}));
    const auto bytes = SerializePaymasterTestObject(message);
    BOOST_REQUIRE(manager.EnqueueDirectMessage(41, Hash(bytes), bytes.size(), DirectPayload{message}, 110));
    const auto before = GetMockableDatabase(m_wallet).m_records;
    auto mempool = std::move(m_node.mempool);
    BOOST_CHECK_EXCEPTION(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError,
        [](const ApplicationError& failure) { return failure.code == "PAYMASTER_NODE_CONTEXT_UNAVAILABLE"; });
    m_node.mempool = std::move(mempool);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    BOOST_REQUIRE_EQUAL(manager.DirectMessageCount(), 1U);
    manager.PruneDirectMessages(110 + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
    BOOST_REQUIRE_EQUAL(manager.DirectMessageCount(), 1U);
    const auto retained = manager.TakeResults(session.request_id, session.session_id, artifacts.attempt.provider_id, 1);
    BOOST_REQUIRE_EQUAL(retained.size(), 1U);
    BOOST_CHECK(retained.front().message_id == Hash(bytes));
}

BOOST_FIXTURE_TEST_CASE(confirmed_client_payment_bypasses_prior_result_read, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    const auto transaction = MakeTransactionRef(artifacts.final_transaction);
    const auto key = std::make_pair(DBKeys::PAYMASTER_RESULT, artifacts.attempt.commit_key);
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, DEFAULT_REORG_SAFETY_DEPTH);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(key, uint16_t(PaymasterResult::CURRENT_VERSION + 1)));
    }
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    PaymasterResultMessage message;
    message.request_id = session.request_id;
    message.session_id = session.session_id;
    message.result = MakeClientViewResult(artifacts);
    const auto encoded = SerializePaymasterTestObject(message);
    BOOST_REQUIRE(manager.EnqueueDirectMessage(41, Hash(encoded), encoded.size(), DirectPayload{message}, 110));
    const auto observed = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
    BOOST_CHECK(observed.processed.value_or(false));
    BOOST_REQUIRE(observed.session_state);
    BOOST_CHECK(*observed.session_state == SessionState::CONFIRMED);
    BOOST_REQUIRE(observed.txid);
    BOOST_CHECK(*observed.txid == transaction->GetHash());
    BOOST_CHECK(!observed.result_status);
    BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
    PaymasterResult unchanged;
    BOOST_CHECK(PaymasterStore{m_wallet}.GetProviderResultWithStatus(artifacts.attempt.commit_key, unchanged) ==
        DatabaseReadStatus::UNSUPPORTED_VERSION);
}

BOOST_FIXTURE_TEST_CASE(client_observed_payment_retires_result_only_after_durable_confirmation, PruneRegtestWalletTestingSetup)
{
    EnsurePruneChain(m_node);
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    const auto transaction = MakeTransactionRef(artifacts.final_transaction);
    SetFinalWalletObservation(m_wallet, artifacts.final_transaction, DEFAULT_REORG_SAFETY_DEPTH);
    const auto confirmed_state = WITH_LOCK(m_wallet.cs_wallet,
        return m_wallet.mapWallet.at(transaction->GetHash()).m_state);
    auto& database = GetMockableDatabase(m_wallet);
    // The observation helper changes the native state in memory. Persist that
    // independent wallet repair before testing the financial commit boundary.
    // It must change only this exact native transaction row.
    auto normalized = database.m_records;
    DataStream native_key;
    native_key << std::make_pair(DBKeys::TX, transaction->GetHash());
    CDataStream native_value{SER_DISK, CLIENT_VERSION};
    {
        LOCK(m_wallet.cs_wallet);
        native_value << m_wallet.mapWallet.at(transaction->GetHash());
    }
    normalized[SerializeData{native_key.begin(), native_key.end()}] =
        SerializeData{native_value.begin(), native_value.end()};
    BOOST_REQUIRE(normalized != database.m_records);
    std::string normalization_error;
    BOOST_REQUIRE_MESSAGE(PersistExactPaymasterWalletTransaction(m_wallet, transaction, normalization_error), normalization_error);
    BOOST_CHECK(database.m_records == normalized);
    const auto original = database.m_records;
    const uint64_t original_flags = m_wallet.GetWalletFlags();
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    for (int scenario{0}; scenario < 3; ++scenario) {
        BOOST_TEST_CONTEXT("observed payment completion boundary " << scenario) {
            SetMockTime(110);
            database.m_records = original;
            BOOST_REQUIRE(m_wallet.LoadWalletFlags(original_flags));
            uint64_t stored_flags{0};
            BOOST_REQUIRE(database.MakeBatch()->Read(DBKeys::FLAGS, stored_flags));
            BOOST_CHECK_EQUAL(stored_flags, original_flags);
            BOOST_CHECK_EQUAL(m_wallet.GetWalletFlags(), stored_flags);
            Manager manager{true};
            context.paymaster = &manager;
            PaymasterResultMessage message;
            message.request_id = session.request_id;
            message.session_id = session.session_id;
            message.result = MakeClientViewResult(artifacts);
            if (scenario == 2) message.result.identity_signature.front() ^= 1;
            const auto bytes = SerializePaymasterTestObject(message);
            BOOST_REQUIRE(manager.EnqueueDirectMessage(41, Hash(bytes), bytes.size(), DirectPayload{message}, 110));
            if (scenario < 2) {
                if (scenario == 1) database.FailCommit();
                else database.FailWriteAt(0);
                BOOST_CHECK_THROW(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError);
                database.ClearFailureInjection();
                BOOST_CHECK(database.m_records == original);
                BOOST_CHECK_EQUAL(m_wallet.GetWalletFlags(), original_flags);
                BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
                BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 1U);
                SetMockTime(110 + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
                manager.PruneDirectMessages(GetTime());
                BOOST_REQUIRE_EQUAL(manager.DirectMessageCount(), 1U);
            }

            auto unrelated = message;
            unrelated.request_id = "550e8400-e29b-41d4-a716-4466554400d2";
            unrelated.session_id = uint256S("d2");
            const auto unrelated_bytes = SerializePaymasterTestObject(unrelated);
            BOOST_REQUIRE(manager.EnqueueDirectMessage(42, Hash(unrelated_bytes), unrelated_bytes.size(), DirectPayload{unrelated}, GetTime()));
            const auto observed = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
            BOOST_CHECK(observed.processed.value_or(false));
            BOOST_REQUIRE(observed.session_state);
            BOOST_CHECK(*observed.session_state == SessionState::CONFIRMED);
            BOOST_REQUIRE(observed.txid);
            BOOST_CHECK(*observed.txid == transaction->GetHash());
            BOOST_CHECK(!observed.result_status);
            BOOST_CHECK(!observed.result_sequence);
            PaymasterResult absent;
            BOOST_CHECK(PaymasterStore{m_wallet}.GetProviderResultWithStatus(artifacts.attempt.commit_key, absent) == DatabaseReadStatus::NOT_FOUND);
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 1U);
            const auto remaining = manager.TakeResults(unrelated.request_id, unrelated.session_id, unrelated.result.provider_id, 1);
            BOOST_REQUIRE_EQUAL(remaining.size(), 1U);
            BOOST_CHECK(remaining.front().message_id == Hash(unrelated_bytes));

            // Later polls retire one obsolete response only while the durable
            // exact final still has its current local confirmation proof.
            const auto completed_rows = database.m_records;
            ProviderAttempt completed_attempt;
            BOOST_REQUIRE(PaymasterStore{m_wallet}.GetAttempt(artifacts.attempt.attempt_id, completed_attempt));
            auto late = message;
            late.result.result_sequence = 2;
            BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
                GetPaymasterResultSignatureHash(late.result), late.result.identity_signature, nullptr, uint256{}));
            const auto late_bytes = SerializePaymasterTestObject(late);
            BOOST_REQUIRE(manager.EnqueueDirectMessage(41, Hash(late_bytes), late_bytes.size(), DirectPayload{late}, GetTime()));
            auto corrupt = completed_attempt;
            BOOST_REQUIRE(!corrupt.final_transaction.empty());
            corrupt.final_transaction.back() ^= 1;
            {
                LOCK(m_wallet.cs_wallet);
                BOOST_REQUIRE(WalletBatch{database}.WritePaymasterAttempt(corrupt));
            }
            const auto corrupt_rows = database.m_records;
            BOOST_CHECK_THROW(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError);
            BOOST_CHECK(database.m_records == corrupt_rows);
            manager.PruneDirectMessages(GetTime() + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1);
            BOOST_REQUIRE_EQUAL(manager.DirectMessageCount(), 1U);
            database.m_records = completed_rows;
            {
                LOCK(m_wallet.cs_wallet);
                m_wallet.mapWallet.at(transaction->GetHash()).m_state = TxStateInactive{};
            }
            BOOST_CHECK_EXCEPTION(paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id), ApplicationError,
                [](const ApplicationError& failure) { return failure.code == "PAYMASTER_RESULT_SEQUENCE_REGRESSION"; });
            BOOST_CHECK(database.m_records == completed_rows);
            BOOST_REQUIRE_EQUAL(manager.DirectMessageCount(), 1U);
            {
                LOCK(m_wallet.cs_wallet);
                m_wallet.mapWallet.at(transaction->GetHash()).m_state = confirmed_state;
            }
            const auto terminal = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
            BOOST_CHECK(terminal.processed.value_or(false));
            BOOST_REQUIRE(terminal.session_state);
            BOOST_CHECK(*terminal.session_state == SessionState::CONFIRMED);
            BOOST_CHECK(!terminal.result_status);
            BOOST_CHECK(!terminal.result_sequence);
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
            BOOST_CHECK(PaymasterStore{m_wallet}.GetProviderResultWithStatus(artifacts.attempt.commit_key, absent) == DatabaseReadStatus::NOT_FOUND);
        }
    }
}

BOOST_AUTO_TEST_CASE(final_result_read_failure_does_not_sign_replacement)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    ProviderIdentityRecord identity;
    std::string error;
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetupDescriptorScriptPubKeyMans();
    }
    BOOST_REQUIRE_MESSAGE(CreatePaymasterIdentity(m_wallet, "Result replay", 110, identity, error), error);
    ProviderCommitRecord commit;
    commit.commit_key = artifacts.attempt.commit_key;
    commit.provider_id = identity.provider_id;
    commit.quote_id = artifacts.attempt.quote_id;
    commit.template_commitment = artifacts.attempt.template_commitment;
    commit.final_txid = CTransaction{artifacts.final_transaction}.GetHash();
    commit.raw_transaction_hash = CTransaction{artifacts.final_transaction}.GetWitnessHash();
    commit.final_transaction = SerializePaymasterTestObject(artifacts.final_transaction);
    commit.provider_inputs = {artifacts.final_transaction.vin[1].prevout};
    commit.committed_at = 110;
    commit.retry_until = 200;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterProviderCommit(commit));
    }
    PaymasterStore store{m_wallet};
    auto& database = GetMockableDatabase(m_wallet);
    const auto absent_rows = database.m_records;
    const auto key = std::make_pair(DBKeys::PAYMASTER_RESULT, commit.commit_key);
    for (const bool future_version : {false, true}) {
        database.m_records = absent_rows;
        {
            LOCK(m_wallet.cs_wallet);
            BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(key,
                uint16_t(PaymasterResult::CURRENT_VERSION + future_version)));
        }
        const auto before = database.m_records;
        PaymasterResult result;
        BOOST_CHECK(!paymaster_app::GetOrCreateFinalProviderResult(m_wallet, store, commit, 110, result, error));
        BOOST_CHECK_EQUAL(error, future_version ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_RESULT_DATABASE_READ");
        // BuildFinalProviderResult fills these before signing and persistence.
        BOOST_CHECK(result.identity_signature.empty());
        BOOST_CHECK(!result.final_transaction);
        BOOST_CHECK(database.m_records == before);
    }
    database.m_records = absent_rows;
    PaymasterResult created;
    BOOST_REQUIRE_MESSAGE(paymaster_app::GetOrCreateFinalProviderResult(m_wallet, store, commit, 110, created, error), error);
    BOOST_REQUIRE_MESSAGE(ValidatePaymasterResult(created, Params().GenesisBlock().GetHash(),
        identity.provider_id, commit.commit_key, identity.identity_key, 1, error), error);
    const auto before_replay = database.m_records;
    auto no_rebuild = commit;
    no_rebuild.final_transaction.clear();
    PaymasterResult replay;
    BOOST_REQUIRE(paymaster_app::GetOrCreateFinalProviderResult(m_wallet, store, no_rebuild, 111, replay, error));
    BOOST_CHECK(SerializePaymasterTestObject(replay) == SerializePaymasterTestObject(created));
    BOOST_CHECK(database.m_records == before_replay);
}

namespace {
class HistoryEraseDatabase : public MockableDatabase
{
    class Batch : public MockableBatch {
        HistoryEraseDatabase& m_database;
        bool EraseKey(DataStream&& key) override
        {
            DataStream prefix;
            prefix << DBKeys::DD_TRANSACTION;
            if (!m_database.m_pass || (m_database.fail_history_erase && key.size() >= prefix.size() &&
                    std::equal(prefix.begin(), prefix.end(), key.begin()))) return false;
            m_database.m_records.erase(SerializeData{key.begin(), key.end()});
            return true;
        }
    public:
        explicit Batch(HistoryEraseDatabase& database)
            : MockableBatch(database.m_records, database.m_pass, &database.m_on_write, &database.m_refuse_write,
                database.m_txn_pass, &database.m_fail_write_at, &database.m_write_count, &database.m_fail_commit),
              m_database(database) {}
    };
public:
    explicit HistoryEraseDatabase(MockableData records) : MockableDatabase(std::move(records)) {}
    bool fail_history_erase{false};
    std::unique_ptr<DatabaseBatch> MakeBatch(bool flush_on_close = true) override
    {
        return std::make_unique<Batch>(*this);
    }
};

void CommitClientHistoryTestResult(wallet::CWallet& wallet, const ValidClientResultArtifacts& artifacts)
{
    auto result = MakeClientViewResult(artifacts);
    result.status = PaymasterResultStatus::FINAL_COMMITTED;
    result.final_transaction = artifacts.final_transaction;
    result.txid = CTransaction{artifacts.final_transaction}.GetHash();
    result.raw_transaction_hash = CTransaction{artifacts.final_transaction}.GetWitnessHash();
    BOOST_REQUIRE(artifacts.provider_identity_key.SignSchnorr(
        GetPaymasterResultSignatureHash(result), result.identity_signature, nullptr, uint256{}));
    std::string error;
    BOOST_REQUIRE_MESSAGE(PaymasterStore{wallet}.StoreClientResult(result, artifacts.genesis_hash,
        artifacts.attempt.attempt_id, 110, error), error);
}
} // namespace

BOOST_AUTO_TEST_CASE(client_history_result_poll_does_not_publish_unsubmitted_final)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    CommitClientHistoryTestResult(m_wallet, artifacts);
    m_wallet.EnsureDDWallet();
    auto& dd_wallet = *m_wallet.GetDDWallet();
    PaymasterStore store{m_wallet};
    std::string error;
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    BOOST_CHECK(session.state == SessionState::PENDING_PROVIDER);
    BOOST_CHECK(!session.final_txid.IsNull());
    BOOST_CHECK(!WITH_LOCK(m_wallet.cs_wallet, return m_wallet.GetWalletTx(session.final_txid)));
    BOOST_CHECK(dd_wallet.GetStoredDDTransactionHistory(100).empty());

    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    const auto before = GetMockableDatabase(m_wallet).m_records;
    // This is the real no-message result-poll path after durable result
    // acceptance but before any AddToWallet/broadcast, not an injected RPC view.
    const auto polled = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
    BOOST_REQUIRE(polled.processed);
    BOOST_CHECK(!*polled.processed);
    BOOST_REQUIRE(polled.session_state);
    BOOST_CHECK(*polled.session_state == SessionState::PENDING_PROVIDER);
    BOOST_REQUIRE_MESSAGE(ReconcilePaymasterClientHistory(m_wallet, error), error);
    const auto refreshed = paymaster_app::ResolvePaymasterSession(context, m_wallet,
        session.request_id, "refresh", {});
    BOOST_CHECK_EQUAL(refreshed.action, "refresh");
    BOOST_CHECK(dd_wallet.GetStoredDDTransactionHistory(100).empty());
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
    // Even a stale successful state label cannot substitute for the actual
    // wallet transaction that was never inserted after the interrupted submit.
    for (const auto state : {SessionState::STEMPOOL, SessionState::MEMPOOL, SessionState::CONFIRMED}) {
        session.state = state;
        {
            LOCK(m_wallet.cs_wallet);
            BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterSession(session));
        }
        const auto stale_observation = GetMockableDatabase(m_wallet).m_records;
        BOOST_REQUIRE_MESSAGE(store.ReconcileClientPaymentHistory(session.request_id, error), error);
        BOOST_REQUIRE_MESSAGE(ReconcilePaymasterClientHistory(m_wallet, error), error);
        BOOST_CHECK(dd_wallet.GetStoredDDTransactionHistory(100).empty());
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == stale_observation);
    }
}

BOOST_AUTO_TEST_CASE(client_history_shared_repair_is_retryable_and_idempotent)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    CommitClientHistoryTestResult(m_wallet, artifacts);
    PaymasterStore store{m_wallet};
    std::string error;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(artifacts.final_transaction), TxStateInMempool{}));
    }
    BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store, session.request_id,
        artifacts.attempt.attempt_id, false, 110, error), error);
    // Load DD only afterwards: AddToWallet's ordinary DD tracking cannot
    // pre-create the row whose repair this regression must exercise.
    m_wallet.EnsureDDWallet();
    auto& dd_wallet = *m_wallet.GetDDWallet();
    BOOST_CHECK(dd_wallet.GetStoredDDTransactionHistory(100).empty());
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    auto& database = GetMockableDatabase(m_wallet);
    const auto before_failure = database.m_records;
    const uint64_t flags = m_wallet.GetWalletFlags();
    database.FailWriteAt(0);
    const auto failed_history_poll = paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
    database.ClearFailureInjection();
    BOOST_REQUIRE(failed_history_poll.session_state);
    BOOST_CHECK(*failed_history_poll.session_state == SessionState::MEMPOOL);
    BOOST_CHECK(dd_wallet.GetStoredDDTransactionHistory(100).empty());
    BOOST_CHECK(database.m_records == before_failure);
    BOOST_CHECK_EQUAL(m_wallet.GetWalletFlags(), flags);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));

    // A different caller retries exactly the same shared application
    // operation; no second payment, signing or fee transition is involved.
    paymaster_app::ResolvePaymasterSession(context, m_wallet, session.request_id, "refresh", {});
    const auto history = dd_wallet.GetStoredDDTransactionHistory(100);
    BOOST_REQUIRE_EQUAL(history.size(), 1U);
    BOOST_CHECK_EQUAL(history.front().txid, CTransaction{artifacts.final_transaction}.GetHash().GetHex());
    BOOST_CHECK_EQUAL(history.front().category, "send");
    BOOST_CHECK(!history.front().incoming);
    BOOST_CHECK_EQUAL(history.front().amount,
        artifacts.attempt.client_manifest.recipient_amount.value + artifacts.attempt.client_manifest.service_fee.value);
    DDTransaction persisted;
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadDDTransaction(
        CTransaction{artifacts.final_transaction}.GetHash(), persisted));
    BOOST_CHECK_EQUAL(persisted.amount, history.front().amount);
    const auto repaired = database.m_records;
    BOOST_REQUIRE_MESSAGE(ReconcilePaymasterClientHistory(m_wallet, error), error);
    paymaster_app::ProcessPaymasterResult(context, m_wallet, session.request_id);
    BOOST_REQUIRE_MESSAGE(store.ReconcileClientPaymentHistory(session.request_id, error), error);
    BOOST_CHECK_EQUAL(dd_wallet.GetStoredDDTransactionHistory(100).size(), 1U);
    BOOST_CHECK(database.m_records == repaired);
}

BOOST_AUTO_TEST_CASE(client_history_shared_repair_rejects_damaged_bindings_and_witness)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    CommitClientHistoryTestResult(m_wallet, artifacts);
    PaymasterStore store{m_wallet};
    std::string error;
    const auto final = MakeTransactionRef(artifacts.final_transaction);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(m_wallet.AddToWallet(final, TxStateInMempool{}));
    }
    BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::RecordClientFinalObservation(store, session.request_id,
        artifacts.attempt.attempt_id, false, 110, error), error);
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    m_wallet.EnsureDDWallet();
    auto& dd_wallet = *m_wallet.GetDDWallet();
    auto& database = GetMockableDatabase(m_wallet);
    const auto intact = database.m_records;
    for (int scenario = 0; scenario < 4; ++scenario) {
        BOOST_TEST_CONTEXT("client history authority scenario " << scenario) {
            database.m_records = intact;
            {
                LOCK(m_wallet.cs_wallet);
                WalletBatch batch{m_wallet.GetDatabase()};
                if (scenario < 2) {
                    auto damaged = session;
                    if (scenario == 0) damaged.session_id = uint256S("e001");
                    else damaged.canonical_request_hash = uint256S("e002");
                    BOOST_REQUIRE(batch.WritePaymasterSession(damaged));
                } else if (scenario == 2) {
                    auto damaged = artifacts.attempt;
                    damaged.signed_quote.front() ^= 1;
                    BOOST_REQUIRE(batch.WritePaymasterAttempt(damaged));
                } else {
                    auto damaged = artifacts.final_transaction;
                    BOOST_REQUIRE(!damaged.vin.empty());
                    BOOST_REQUIRE(!damaged.vin.front().scriptWitness.stack.empty());
                    BOOST_REQUIRE(!damaged.vin.front().scriptWitness.stack.front().empty());
                    damaged.vin.front().scriptWitness.stack.front().front() ^= 1;
                    m_wallet.mapWallet.at(final->GetHash()).tx = MakeTransactionRef(std::move(damaged));
                }
            }
            const auto before = database.m_records;
            BOOST_CHECK(!store.ReconcileClientPaymentHistory(session.request_id, error));
            BOOST_CHECK(!error.empty());
            BOOST_CHECK(dd_wallet.GetStoredDDTransactionHistory(100).empty());
            BOOST_CHECK(database.m_records == before);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, artifacts.user_input));
        }
    }
    database.m_records = intact;
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.mapWallet.at(final->GetHash()).tx = final;
    }
    BOOST_REQUIRE_MESSAGE(store.ReconcileClientPaymentHistory(session.request_id, error), error);
    BOOST_CHECK_EQUAL(dd_wallet.GetStoredDDTransactionHistory(100).size(), 1U);
}

BOOST_AUTO_TEST_CASE(client_history_recovery_and_terminal_states_are_not_recipient_payments)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    CommitClientHistoryTestResult(m_wallet, artifacts);
    PaymasterStore store{m_wallet};
    std::string error;
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    m_wallet.EnsureDDWallet();
    auto& dd_wallet = *m_wallet.GetDDWallet();
    // Exercise a retained historical self-recovery without manufacturing
    // payment success from the original durable provider final.
    CMutableTransaction recovered;
    recovered.vin.emplace_back(artifacts.user_input);
    recovered.vout.emplace_back(0, artifacts.attempt.client_manifest.user_dd_change_script);
    SelfRecoveryRecord recovery;
    recovery.request_id = session.request_id;
    recovery.session_id = session.session_id;
    recovery.user_inputs = session.user_inputs;
    recovery.recovery_txid = CTransaction{recovered}.GetHash();
    recovery.final_transaction = SerializePaymasterTestObject(recovered);
    recovery.raw_transaction_hash = Hash(recovery.final_transaction);
    recovery.created_at = 110;
    SeedHistoricalSelfRecovery(m_wallet, recovery);
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(1, uint256S("e003"));
        BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(recovered), TxStateConfirmed{uint256S("e003"), 1, 0}));
    }
    BOOST_REQUIRE(store.GetSessionByRequestId(session.request_id, session));
    for (const auto state : {SessionState::CANCELED_SAFE, SessionState::CONFLICTED, SessionState::FAILED}) {
        BOOST_TEST_CONTEXT(SessionStateName(state)) {
            session.state = state;
            {
                LOCK(m_wallet.cs_wallet);
                BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterSession(session));
            }
            const auto before = GetMockableDatabase(m_wallet).m_records;
            BOOST_REQUIRE_MESSAGE(store.ReconcileClientPaymentHistory(session.request_id, error), error);
            BOOST_REQUIRE_MESSAGE(ReconcilePaymasterClientHistory(m_wallet, error), error);
            BOOST_CHECK(dd_wallet.GetStoredDDTransactionHistory(100).empty());
            BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
        }
    }
}

BOOST_AUTO_TEST_CASE(client_history_phantom_cleanup_is_exact_and_retryable)
{
    ScopedRecoveryMockTime time{110};
    PaymentSession session;
    ValidClientResultArtifacts artifacts;
    SeedClientViewPayment(*this, session, artifacts);
    CommitClientHistoryTestResult(m_wallet, artifacts);
    m_wallet.EnsureDDWallet();
    auto& dd_wallet = *m_wallet.GetDDWallet();
    PaymasterStore store{m_wallet};
    std::string error;
    const auto txid = CTransaction{artifacts.final_transaction}.GetHash();
    const auto& manifest = artifacts.attempt.client_manifest;
    const CAmount amount = manifest.recipient_amount.value + manifest.service_fee.value;
    // A same-key row with different financial details must never be deleted
    // by guessed migration. The original signed authority remains protected.
    BOOST_REQUIRE(dd_wallet.RecordPaymasterSendHistory(txid, manifest.recipient_script, amount + 1, error));
    const auto mismatched = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!store.ReconcileClientPaymentHistory(session.request_id, error));
    BOOST_CHECK(!error.empty());
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == mismatched);
    BOOST_REQUIRE_EQUAL(dd_wallet.GetStoredDDTransactionHistory(100).size(), 1U);
    BOOST_REQUIRE(dd_wallet.RecordPaymasterSendHistory(txid, manifest.recipient_script, amount, error));

    // Reopen the exact old phantom row. The custom batch denies only its
    // erase, allowing every authentication read to succeed first.
    auto database = std::make_unique<HistoryEraseDatabase>(GetMockableDatabase(m_wallet).m_records);
    auto& fault = *database;
    wallet::CWallet reopened{m_node.chain.get(), "client-history-cleanup", std::move(database)};
    BOOST_REQUIRE(reopened.LoadWallet() == DBErrors::LOAD_OK);
    reopened.EnsureDDWallet();
    auto& reloaded_history = *reopened.GetDDWallet();
    BOOST_REQUIRE_EQUAL(reloaded_history.GetStoredDDTransactionHistory(100).size(), 1U);
    BOOST_CHECK(!WITH_LOCK(reopened.cs_wallet, return reopened.GetWalletTx(txid)));
    const auto before = fault.m_records;
    fault.fail_history_erase = true;
    BOOST_CHECK(!PaymasterStore{reopened}.ReconcileClientPaymentHistory(session.request_id, error));
    BOOST_CHECK_EQUAL(error, "Failed to erase unsubmitted Paymaster transaction history");
    BOOST_CHECK(fault.m_records == before);
    BOOST_CHECK_EQUAL(reloaded_history.GetStoredDDTransactionHistory(100).size(), 1U);
    BOOST_CHECK(IsPaymasterInputReserved(reopened, artifacts.user_input));

    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    // The native polling caller tolerates this display-only write failure
    // without losing or replaying a payment. A later poll repairs the row.
    const auto failed_poll = paymaster_app::ProcessPaymasterResult(context, reopened, session.request_id);
    BOOST_REQUIRE(failed_poll.processed);
    BOOST_CHECK(!*failed_poll.processed);
    BOOST_CHECK(fault.m_records == before);
    fault.fail_history_erase = false;
    const auto repaired = paymaster_app::ProcessPaymasterResult(context, reopened, session.request_id);
    BOOST_REQUIRE(repaired.processed);
    BOOST_CHECK(!*repaired.processed);
    BOOST_CHECK(reloaded_history.GetStoredDDTransactionHistory(100).empty());
    DataStream key;
    key << std::make_pair(DBKeys::DD_TRANSACTION, txid);
    auto expected = before;
    BOOST_REQUIRE_EQUAL(expected.erase(SerializeData{key.begin(), key.end()}), 1U);
    BOOST_CHECK(fault.m_records == expected);
    BOOST_CHECK(IsPaymasterInputReserved(reopened, artifacts.user_input));
    BOOST_CHECK(reopened.IsWalletFlagSet(WALLET_FLAG_PAYMASTER_AUTHORIZATION));
}

BOOST_AUTO_TEST_CASE(expired_client_quote_keeps_a_resumable_order_within_its_window)
{
    // Quote expiry ends only the attempt while the order may still try
    // another provider. The bounded order window then fails it and frees its
    // inputs; an order without attempts left fails at once, as before.
    struct Case {
        uint8_t maximum_attempts;
        bool pinned;
        bool provider_first;
        std::string request_id;
    };
    for (const auto& [maximum_attempts, pinned, provider_first, request_id] : {
             Case{3, false, false, "550e8400-e29b-41d4-a716-446655449301"},
             Case{1, false, false, "550e8400-e29b-41d4-a716-446655449302"},
             Case{3, true, false, "550e8400-e29b-41d4-a716-446655449303"},
             Case{3, false, true, "550e8400-e29b-41d4-a716-446655449304"}}) {
        BOOST_TEST_CONTEXT("request " << request_id) {
            const int64_t now{GetTime()};
            const COutPoint input{GetRandHash(), 0};
            PaymentSession session;
            session.request_id = request_id;
            session.session_id = GetRandHash();
            session.canonical_request_hash = GetRandHash();
            session.state = SessionState::INPUTS_RESERVED;
            session.user_inputs = {input};
            session.created_at = now - 100;
            session.updated_at = now - 100;
            ProviderAttempt attempt;
            attempt.attempt_id = GetRandHash();
            attempt.session_id = session.session_id;
            attempt.state = AttemptState::QUOTED;
            attempt.commit_key = GetRandHash();
            attempt.quote_expires_at = now - 1;
            attempt.created_at = now - 90;
            attempt.updated_at = now - 90;
            session.attempt_ids = {attempt.attempt_id};
            InputReservation reservation;
            reservation.outpoint = input;
            reservation.request_id = request_id;
            reservation.session_id = session.session_id;
            ClientPaymentOrder order;
            order.request_id = request_id;
            order.session_id = session.session_id;
            order.genesis_hash = Params().GenesisBlock().GetHash();
            order.canonical_request_hash = session.canonical_request_hash;
            order.maximum_attempts = maximum_attempts;
            if (provider_first) {
                attempt.version = ProviderAttempt::PROVIDER_FIRST_VERSION;
                order.version = ClientPaymentOrder::PROVIDER_FIRST_VERSION;
            }
            if (pinned) {
                attempt.provider_id = order.preferred_provider = GetRandHash();
                order.preferred_offer = GetRandHash();
            }
            {
                LOCK(m_wallet.cs_wallet);
                WalletBatch batch{m_wallet.GetDatabase()};
                BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
                BOOST_REQUIRE(batch.WritePaymasterSession(session));
                BOOST_REQUIRE(batch.WritePaymasterReservation(reservation));
                BOOST_REQUIRE(batch.WritePaymasterLockedUTXO(input));
                BOOST_REQUIRE(batch.WritePaymasterClientOrder(order));
                m_wallet.LockPaymasterCoin(input);
            }
            PaymasterStore store{m_wallet};
            size_t expired{0};
            std::string error;
            BOOST_REQUIRE_MESSAGE(store.ExpireProviderQuotes(now, expired, error), error);
            BOOST_CHECK_EQUAL(expired, 1U);
            ProviderAttempt closed;
            BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, closed));
            BOOST_CHECK(closed.state == AttemptState::QUOTE_EXPIRED);
            PaymentSession after;
            BOOST_REQUIRE(store.GetSessionByRequestId(request_id, after));
            if (maximum_attempts == 1 || pinned || provider_first) {
                BOOST_CHECK(after.state == SessionState::FAILED);
                BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));
            } else {
                // Resumable: only an explicit resume or fallback continues.
                BOOST_CHECK(after.state == SessionState::INPUTS_RESERVED);
                BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
                BOOST_REQUIRE_MESSAGE(store.ExpireProviderQuotes(now + 1, expired, error), error);
                BOOST_REQUIRE(store.GetSessionByRequestId(request_id, after));
                BOOST_CHECK(after.state == SessionState::INPUTS_RESERVED);
                // The order window ends 24 hours after creation.
                BOOST_REQUIRE_MESSAGE(store.ExpireProviderQuotes(
                    session.created_at + DEFAULT_RETRY_SECONDS, expired, error), error);
                BOOST_CHECK_EQUAL(expired, 1U);
                BOOST_REQUIRE(store.GetSessionByRequestId(request_id, after));
                BOOST_CHECK(after.state == SessionState::FAILED);
                BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(unquoted_candidate_does_not_keep_an_order_past_its_window)
{
    // A crash between creating an attempt and receiving its quote leaves a
    // CANDIDATE without any authorization. CanCloseUnsigned lets the client
    // reject it, so at the order deadline it no longer holds the inputs. A
    // CANDIDATE that already carries quote data stays protected.
    for (const bool quote_data : {false, true}) {
        BOOST_TEST_CONTEXT("quote data " << quote_data) {
            const int64_t now{GetTime()};
            const std::string request_id{quote_data
                ? "550e8400-e29b-41d4-a716-446655449304" : "550e8400-e29b-41d4-a716-446655449303"};
            const COutPoint input{GetRandHash(), 0};
            PaymentSession session;
            session.request_id = request_id;
            session.session_id = GetRandHash();
            session.canonical_request_hash = GetRandHash();
            session.state = SessionState::INPUTS_RESERVED;
            session.user_inputs = {input};
            session.created_at = now - 100;
            session.updated_at = now - 100;
            ProviderAttempt attempt;
            attempt.attempt_id = GetRandHash();
            attempt.session_id = session.session_id;
            attempt.state = AttemptState::CANDIDATE;
            if (quote_data) attempt.commit_key = GetRandHash();
            attempt.created_at = now - 90;
            attempt.updated_at = now - 90;
            session.attempt_ids = {attempt.attempt_id};
            InputReservation reservation;
            reservation.outpoint = input;
            reservation.request_id = request_id;
            reservation.session_id = session.session_id;
            ClientPaymentOrder order;
            order.request_id = request_id;
            order.session_id = session.session_id;
            order.genesis_hash = Params().GenesisBlock().GetHash();
            order.canonical_request_hash = session.canonical_request_hash;
            order.maximum_attempts = 3;
            {
                LOCK(m_wallet.cs_wallet);
                WalletBatch batch{m_wallet.GetDatabase()};
                BOOST_REQUIRE(batch.WritePaymasterAttempt(attempt));
                BOOST_REQUIRE(batch.WritePaymasterSession(session));
                BOOST_REQUIRE(batch.WritePaymasterReservation(reservation));
                BOOST_REQUIRE(batch.WritePaymasterLockedUTXO(input));
                BOOST_REQUIRE(batch.WritePaymasterClientOrder(order));
                m_wallet.LockPaymasterCoin(input);
            }
            PaymasterStore store{m_wallet};
            size_t expired{0};
            std::string error;
            // Within the window the order stays resumable.
            BOOST_REQUIRE_MESSAGE(store.ExpireProviderQuotes(now, expired, error), error);
            BOOST_CHECK_EQUAL(expired, 0U);
            PaymentSession after;
            BOOST_REQUIRE(store.GetSessionByRequestId(request_id, after));
            BOOST_CHECK(after.state == SessionState::INPUTS_RESERVED);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
            BOOST_REQUIRE_MESSAGE(store.ExpireProviderQuotes(
                session.created_at + DEFAULT_RETRY_SECONDS, expired, error), error);
            BOOST_REQUIRE(store.GetSessionByRequestId(request_id, after));
            ProviderAttempt closed;
            BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, closed));
            if (quote_data) {
                BOOST_CHECK_EQUAL(expired, 0U);
                BOOST_CHECK(after.state == SessionState::INPUTS_RESERVED);
                BOOST_CHECK(closed.state == AttemptState::CANDIDATE);
                BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
            } else {
                BOOST_CHECK_EQUAL(expired, 1U);
                BOOST_CHECK(after.state == SessionState::FAILED);
                BOOST_CHECK(closed.state == AttemptState::REJECTED);
                BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(client_order_binding_and_replay_share_one_rule)
{
    PaymentSession session;
    session.request_id = "00000000-0000-4000-8000-000000000001";
    session.session_id = uint256{1};
    session.canonical_request_hash = uint256{2};
    session.fee_mode_requested = FeeMode::PAYMASTER;
    session.user_inputs = {COutPoint{uint256{3}, 0}};
    session.requested_amount = DDCents{1000};
    ProviderAttempt attempt;
    attempt.session_id = session.session_id;
    attempt.attempt_id = uint256{6};
    session.attempt_ids = {attempt.attempt_id};
    attempt.provider_id = uint256{4};
    attempt.privacy_profile = PrivacyProfile::STANDARD;
    PaymentIntent intent;
    intent.request_id = session.request_id;
    intent.session_id = session.session_id;
    intent.canonical_request_hash = session.canonical_request_hash;
    intent.requested_fee_mode = session.fee_mode_requested;
    intent.provider_id = attempt.provider_id;
    intent.privacy_profile = attempt.privacy_profile;
    intent.user_dd_inputs = session.user_inputs;
    intent.recipient_script = CScript() << OP_TRUE;
    intent.recipient_amount = DDCents{1000};
    intent.offer_id = uint256{5};
    PaymasterQuote quote;
    quote.service_fee = DDCents{25};
    BOOST_CHECK(paymaster_app::ValidateClientOrderBinding(session, attempt, intent));
    // Every bound field alone breaks the binding.
    for (int field{0}; field < 11; ++field) {
        BOOST_TEST_CONTEXT("binding field " << field) {
            PaymentSession s{session};
            ProviderAttempt a{attempt};
            PaymentIntent i{intent};
            if (field == 0) i.request_id = "00000000-0000-4000-8000-000000000002";
            if (field == 1) i.session_id = uint256{9};
            if (field == 2) i.canonical_request_hash = uint256{9};
            if (field == 3) s.fee_mode_requested = FeeMode::AUTO;
            if (field == 4) a.provider_id = uint256{9};
            if (field == 5) a.privacy_profile = PrivacyProfile::HIGH;
            if (field == 6) s.user_inputs.emplace_back(uint256{3}, 1);
            if (field == 7) a.session_id = uint256{9};
            if (field == 8) a.attempt_id = uint256{9};
            if (field == 9) s.provider_side = true;
            if (field == 10) s.attempt_ids.clear();
            BOOST_CHECK(!paymaster_app::ValidateClientOrderBinding(s, a, i));
        }
    }

    paymaster_app::ClientOrderRequest request;
    request.request_id = session.request_id;
    request.mode = FeeMode::PAYMASTER;
    request.privacy = PrivacyProfile::STANDARD;
    request.selection = intent.selection_mode;
    request.recipient_script = intent.recipient_script;
    request.requested_amount = 1000;
    request.fee_cap = 25;
    request.inputs = session.user_inputs;
    request.provider_id = attempt.provider_id;
    request.offer_id = intent.offer_id;
    const auto matches = [&](const paymaster_app::ClientOrderRequest& replayed, const PaymentSession& s) {
        return paymaster_app::ClientOrderMatchesRequest(s, attempt, intent, quote, replayed);
    };
    BOOST_CHECK(matches(request, session));
    // Optional parameters bind only when the caller fixed them.
    auto open{request};
    open.inputs.reset();
    open.provider_id.reset();
    open.offer_id.reset();
    BOOST_CHECK(matches(open, session));
    for (int field{0}; field < 8; ++field) {
        BOOST_TEST_CONTEXT("request field " << field) {
            auto changed{request};
            if (field == 0) changed.fee_cap = 24;
            if (field == 1) changed.offer_id = uint256{9};
            if (field == 2) changed.provider_id = uint256{9};
            if (field == 3) changed.inputs = std::vector<COutPoint>{};
            if (field == 4) changed.recipient_script = CScript() << OP_FALSE;
            if (field == 5) changed.requested_amount = 999;
            if (field == 6) changed.send_all = true;
            if (field == 7) changed.recipient_payment = 999;
            BOOST_CHECK(!matches(changed, session));
        }
    }
    auto fixed_payment{request};
    fixed_payment.recipient_payment = 1000;
    BOOST_CHECK(matches(fixed_payment, session));

    // Subtract mode: the requested amount is the recipient amount plus the
    // quoted fee, recorded with the session.
    PaymentSession subtracted{session};
    subtracted.requested_amount = DDCents{1025};
    subtracted.subtract_paymaster_fee_from_amount = true;
    auto subtract{request};
    subtract.requested_amount = 1025;
    subtract.subtract_fee = true;
    BOOST_CHECK(matches(subtract, subtracted));
    subtract.requested_amount = 1024;
    BOOST_CHECK(!matches(subtract, subtracted));

    // A session written before the requested amount was recorded carries a
    // plain payment of exactly the requested amount.
    PaymentSession legacy{session};
    legacy.requested_amount = DDCents{0};
    BOOST_CHECK(matches(request, legacy));
    BOOST_CHECK(matches(fixed_payment, legacy));
    auto legacy_mismatch{fixed_payment};
    legacy_mismatch.requested_amount = 999;
    BOOST_CHECK(!matches(legacy_mismatch, legacy));
    auto legacy_send_all{request};
    legacy_send_all.send_all = true;
    BOOST_CHECK(!matches(legacy_send_all, legacy));
}

BOOST_AUTO_TEST_SUITE_END()
