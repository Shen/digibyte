// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.

#include <wallet/paymasterapplication_internal.h>
#include <wallet/paymasterclient.h>
#include <wallet/paymasterfinance.h>
#include <wallet/paymasterrecoveryservice.h>
#include <wallet/paymasterservice.h>
#include <wallet/paymasterstore_internal.h>
#include <wallet/paymastersessionindex.h>
#include <wallet/context.h>
#include <wallet/digidollarwallet.h>
#include <wallet/rpc/paymaster_internal.h>
#include <wallet/rpc/paymaster.h>
#include <base58.h>
#include <chainparams.h>
#include <consensus/validation.h>
#include <hash.h>
#include <index/txindex.h>
#include <key.h>
#include <netbase.h>
#include <net.h>
#include <net_processing.h>
#include <test/util/net.h>
#include <paymaster/directory.h>
#include <script/standard.h>
#include <streams.h>
#include <test/util/index.h>
#include <test/util/setup_common.h>
#include <util/strencodings.h>
#include <validation.h>
#include <validationinterface.h>
#include <version.h>
#include <wallet/test/paymaster_chain.h>
#include <wallet/test/util.h>
#include <wallet/test/wallet_test_fixture.h>
#include <wallet/wallet.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <thread>
#include <vector>

namespace wallet {
namespace {
using namespace DigiDollar::Paymaster;
using namespace paymaster_app;
using namespace paymaster_rpc::internal;

BOOST_FIXTURE_TEST_SUITE(paymaster_application_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(conflicting_capacity_continuations_are_permanent_rejections)
{
    // A continuation from another netgroup, or one whose admission already
    // backs another quote, can never succeed and must not be retained.
    for (const char* code : {"PAYMASTER_CAPACITY_ADMISSION_NETGROUP_CONFLICT",
                             "PAYMASTER_CAPACITY_ADMISSION_PROMOTED",
                             "PAYMASTER_CAPACITY_ADMISSION_CONFLICT",
                             "PAYMASTER_CAPACITY_ADMISSION_EXPIRED",
                             "PAYMASTER_CAPACITY_ADMISSION_MISSING"}) {
        BOOST_CHECK_MESSAGE(IsPermanentCapacityContinuationError(code), code);
    }
    // Local capacity pressure stays a retryable condition.
    BOOST_CHECK(!IsPermanentCapacityContinuationError("PAYMASTER_CAPACITY_ADMISSION_LEDGER_FULL"));
    BOOST_CHECK(!IsPermanentCapacityContinuationError("PAYMASTER_SAFETY_LIMIT_EXHAUSTED"));
}

BOOST_FIXTURE_TEST_CASE(recovery_and_payment_offers_share_client_fee_eligibility, WalletTestingSetup)
{
    const int64_t now = GetTime();
    std::string error, refusal;
    std::vector<OfferCandidate> candidates(1);
    // Without a saved policy and ledger no offer is eligible at all.
    BOOST_CHECK(!FilterClientFeeEligibleOffers(m_wallet, now, candidates, refusal, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CLIENT_SAFETY_POLICY_REQUIRED");

    ClientSafetyPolicy policy;
    policy.maximum_service_fee_per_transaction = DDCents{1000};
    policy.maximum_service_fee_per_day = DDCents{1000};
    policy.maximum_service_fee_bps = 100;
    policy.updated_at = now;
    BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(m_wallet, policy, now, error));
    // A recovery priced at 100 bps of a 10,000-cent input total charges 100
    // cents on 9,900 returned cents, above 100 bps of the amount received.
    // Selection must refuse it before any capacity request, as acceptance does.
    candidates.front().payment = DDCents{9900};
    candidates.front().service_fee = DDCents{100};
    // A 9,900-cent payment at the same rate charges 99 cents and stays eligible.
    OfferCandidate payment;
    payment.payment = DDCents{9900};
    payment.service_fee = DDCents{99};
    candidates.push_back(payment);
    BOOST_REQUIRE_MESSAGE(FilterClientFeeEligibleOffers(m_wallet, now, candidates, refusal, error), error);
    BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
    BOOST_CHECK_EQUAL(candidates.front().service_fee.value, 99);
    BOOST_CHECK_EQUAL(refusal, "PAYMASTER_CLIENT_PERCENTAGE_FEE_LIMIT_EXCEEDED");
}

BOOST_FIXTURE_TEST_CASE(client_fee_observation_and_rpc_reject_free_offer_above_daily_limit, WalletTestingSetup)
{
    const int64_t now = GetTime();
    ClientSafetyPolicy policy;
    policy.maximum_service_fee_per_transaction = DDCents{100};
    policy.maximum_service_fee_per_day = DDCents{100};
    policy.updated_at = now;
    std::string error;
    ClientFeeBudgetSnapshot absent;
    BOOST_REQUIRE(CaptureClientFeeBudget(m_wallet, now, absent, error));
    BOOST_CHECK(!absent.have_policy && !absent.have_ledger);
    BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(m_wallet, policy, now, error));
    WalletBatch batch{m_wallet.GetDatabase()};
    ClientFeeLedger ledger;
    BOOST_REQUIRE(batch.ReadPaymasterClientFeeLedger(ledger));
    BOOST_REQUIRE(ReserveClientFee(ledger, policy, uint256S("ab01"), DDCents{60}, now, error));
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(ledger));
    Manager manager{true};
    CKey key;
    key.MakeNewKey(true);
    Announcement announcement;
    announcement.genesis_hash = Params().GenesisBlock().GetHash();
    announcement.identity_key = XOnlyPubKey{key.GetPubKey()};
    announcement.display_name = "Free offer budget test";
    announcement.sequence = 1;
    announcement.created_at = now;
    announcement.expires_at = now + ANNOUNCEMENT_TTL_SECONDS;
    announcement.endpoint = LookupNumeric("8.8.8.8", 12024);
    announcement.offers = {{uint256S("ab02"), uint256S("ab03"), FundingModel::SPONSORED,
        SponsorshipScope::PUBLIC, 0, DDCents{100}, DDCents{100000}}};
    for (uint32_t i{0}; i < REQUIRED_ADMISSION_SLOTS; ++i) {
        AdmissionSlotProof slot;
        slot.dgb_outpoint = COutPoint{uint256S("ab04"), i};
        slot.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        slot.reference_block = uint256::ONE;
        slot.expires_at = announcement.expires_at;
        slot.dgb_control_signature.resize(64);
        announcement.admission_slots.push_back(slot);
    }
    announcement.identity_signature.resize(64);
    BOOST_REQUIRE(key.SignSchnorr(GetAnnouncementSignatureHash(announcement), announcement.identity_signature, nullptr, uint256{}));
    BOOST_REQUIRE_MESSAGE(ValidateAnnouncementEnvelope(announcement, announcement.genesis_hash, now, error), error);
    BOOST_REQUIRE(manager.GetDirectory().AddValidated(announcement, now));
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    context.wallets.emplace_back(&m_wallet, [](CWallet*) {});
    JSONRPCRequest request;
    request.context = &context;
    policy.maximum_service_fee_per_transaction = DDCents{50};
    for (const int64_t daily : {50, 60}) {
        policy.maximum_service_fee_per_day = DDCents{daily};
        BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(m_wallet, policy, now, error));
        ClientFeeBudgetSnapshot snapshot;
        BOOST_REQUIRE(CaptureClientFeeBudget(m_wallet, now, snapshot, error));
        BOOST_CHECK_EQUAL(snapshot.budget.reserved.value, 60);
        BOOST_CHECK_EQUAL(snapshot.budget.over_daily_limit, daily == 50);
        request.params = UniValue{UniValue::VARR};
        request.params.push_back(1000);
        UniValue options{UniValue::VOBJ};
        options.pushKV("include_fee_rejected", true);
        request.params.push_back(options);
        const auto offers = getpaymasteroffers().HandleRequest(request);
        BOOST_REQUIRE_EQUAL(offers.size(), 1U);
        BOOST_CHECK_EQUAL(offers[0].find_value("eligible").get_bool(), daily == 60);
        request.params = UniValue{UniValue::VARR};
        const auto status = getpaymasterclientsafetystatus().HandleRequest(request);
        BOOST_CHECK_EQUAL(status.find_value("reserved_service_fee_cents").getInt<int>(), 60);
        BOOST_CHECK_EQUAL(status.find_value("available_service_fee_today_cents").getInt<int>(), 0);
    }
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(DBKeys::PAYMASTER_CLIENT_FEES, uint16_t{65535}));
    const auto corrupt_records = GetMockableDatabase(m_wallet).m_records;
    ClientFeeBudgetSnapshot unavailable;
    BOOST_CHECK(!CaptureClientFeeBudget(m_wallet, now, unavailable, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION");
    BOOST_CHECK(!unavailable.have_policy && !unavailable.have_ledger);
    BOOST_CHECK_THROW(getpaymasterclientsafetystatus().HandleRequest(request), UniValue);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == corrupt_records);
}

BOOST_FIXTURE_TEST_CASE(client_capacity_candidate_requires_current_chain_and_exact_request, WalletTestingSetup)
{
    const int64_t now = GetTime();
    CKey key;
    key.MakeNewKey(true);
    const XOnlyPubKey identity{key.GetPubKey()};
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256S("ab11"), 0});
    funding.vout.emplace_back(COIN, GetScriptForDestination(WitnessV1Taproot{identity}));
    const COutPoint outpoint{CTransaction{funding}.GetHash(), 0};
    auto& chainman = *m_node.chainman;
    const auto* tip = WITH_LOCK(cs_main, return chainman.ActiveChain().Tip());
    BOOST_REQUIRE(tip);

    PaymasterCapacityRequest request;
    request.genesis_hash = Params().GenesisBlock().GetHash();
    request.request_id = "550e8400-e29b-41d4-a716-446655447001";
    request.session_id = uint256S("ab12");
    request.client_nonce = uint256S("ab13");
    request.provider_id = GetPaymasterId(identity);
    request.created_at = now;
    request.expires_at = now + 60;
    PaymasterCapacityProof proof;
    proof.genesis_hash = request.genesis_hash;
    proof.request_id = request.request_id;
    proof.session_id = request.session_id;
    proof.client_nonce = request.client_nonce;
    proof.provider_id = request.provider_id;
    proof.funding_model = request.funding_model;
    proof.snapshot_id = uint256S("ab14");
    proof.created_at = now;
    proof.expires_at = now + 30;
    proof.liquidity_slots.resize(1);
    auto& input = proof.liquidity_slots.front().dgb_inputs.emplace_back();
    input.input = {outpoint, funding, DGBSatoshis{COIN}};
    input.control_proof.reference_block = tip->GetBlockHash();
    input.control_proof.expires_at = proof.expires_at;
    input.control_proof.signature.resize(64);
    BOOST_REQUIRE(key.SignSchnorr(GetCapacityControlHash(proof, outpoint, proof.expires_at),
                                  input.control_proof.signature, nullptr, uint256{}));
    proof.identity_signature.resize(64);
    BOOST_REQUIRE(key.SignSchnorr(GetCapacityProofSignatureHash(proof), proof.identity_signature, nullptr, uint256{}));
    const auto encoded = SerializeCapacityProof(proof);
    std::string error;
    // A genuine signed claim alone cannot establish that its slot is unspent.
    BOOST_CHECK(!ValidateClientCapacityCandidate(encoded, request, identity, chainman, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CAPACITY_DGB_CHAINSTATE");
    {
        LOCK(cs_main);
        chainman.ActiveChainstate().CoinsTip().AddCoin(outpoint, Coin{funding.vout.front(), tip->nHeight, false}, false);
    }
    const auto live = ValidateClientCapacityCandidate(encoded, request, identity, chainman, now + 1, error);
    BOOST_REQUIRE_MESSAGE(live, error);
    BOOST_CHECK(live->snapshot.capacity_proof == encoded);
    BOOST_CHECK(live->snapshot.request_hash == Hash(SerializeCapacityRequest(request)));
    BOOST_CHECK_EQUAL(live->snapshot.validated_at, now + 1);
    BOOST_CHECK(!ValidateClientCapacityCandidate(encoded, request, identity, chainman, proof.expires_at, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CAPACITY_LIMITS");
    auto changed = request;
    changed.client_nonce = uint256S("ab15");
    BOOST_CHECK(!ValidateClientCapacityCandidate(encoded, changed, identity, chainman, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_BINDING_MISMATCH");
    auto corrupt = encoded;
    corrupt.push_back(0);
    BOOST_CHECK(!ValidateClientCapacityCandidate(corrupt, request, identity, chainman, now, error));
    proof.identity_signature[0] ^= 1;
    BOOST_CHECK(!ValidateClientCapacityCandidate(SerializeCapacityProof(proof), request, identity, chainman, now, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CAPACITY_IDENTITY_SIGNATURE");
}

BOOST_AUTO_TEST_CASE(provider_announcement_refresh_preserves_admitted_work_only)
{
    ProviderReadiness readiness;
    for (const auto& errors : std::vector<std::vector<std::string>>{
             {"PAYMASTER_SAFETY_LIMIT_EXHAUSTED"},
             {"PAYMASTER_OPERATIONAL_SLOT_MISSING"},
             {"PAYMASTER_SAFETY_LIMIT_EXHAUSTED", "PAYMASTER_OPERATIONAL_SLOT_MISSING"}}) {
        readiness.errors = errors;
        const ProviderServiceStatus status{ProviderAnnouncementFailureState(readiness), errors.front()};
        BOOST_CHECK(status.state == ProviderServiceState::DRAIN_ONLY);
        const auto work = PlanProviderWork(status, false, true);
        BOOST_CHECK(!work.new_capacity && work.request_continuations && work.submits);
        const auto syncing = PlanProviderWork(status, false, false);
        BOOST_CHECK(!syncing.new_capacity && !syncing.request_continuations && !syncing.submits);
    }

    // The displayed error can be an admission limit even when a later gate
    // blocks all work. A ready wallet whose actual publication failed also waits.
    for (const auto* error : {"PAYMASTER_WALLET_LOCKED", "PAYMASTER_REQUIRES_READY_TXINDEX",
                              "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED", "PAYMASTER_UNKNOWN_FAILURE"}) {
        readiness.errors = {"PAYMASTER_SAFETY_LIMIT_EXHAUSTED", error};
        const ProviderServiceStatus status{ProviderAnnouncementFailureState(readiness), readiness.errors.front()};
        BOOST_CHECK(status.state == ProviderServiceState::WAITING_FOR_READINESS);
        const auto work = PlanProviderWork(status, false, true);
        BOOST_CHECK(!work.new_capacity && !work.request_continuations && !work.submits);
    }
    readiness.errors.clear();
    BOOST_CHECK(ProviderAnnouncementFailureState(readiness) == ProviderServiceState::WAITING_FOR_READINESS);
    readiness.ready = true;
    BOOST_CHECK(ProviderAnnouncementFailureState(readiness) == ProviderServiceState::WAITING_FOR_READINESS);
}

BOOST_AUTO_TEST_CASE(provider_pending_setup_continues_admitted_work_only)
{
    const std::vector<ProviderServiceStatus> waiting{
        {ProviderServiceState::DRAIN_ONLY, {}},
        {ProviderServiceState::WAITING_FOR_READINESS, "PAYMASTER_POOL_PREPARATION_PENDING"},
        {ProviderServiceState::WAITING_FOR_READINESS, "PAYMASTER_AUTOMATIC_REPLENISHMENT_DISABLED"},
        {ProviderServiceState::WAITING_FOR_LIQUIDITY_CONFIRMATION, "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING"},
        {ProviderServiceState::WAITING_FOR_MAINTENANCE_APPROVAL, "PAYMASTER_MAINTENANCE_APPROVAL_REQUIRED"},
    };
    for (const auto& status : waiting) {
        const auto work = PlanProviderWork(status, false, true);
        BOOST_CHECK(!work.new_capacity);
        BOOST_CHECK(work.request_continuations);
        BOOST_CHECK(work.submits);
        const auto syncing = PlanProviderWork(status, true, false);
        BOOST_CHECK(!syncing.new_capacity && !syncing.request_continuations && !syncing.submits);
    }
    for (const auto& status : std::vector<ProviderServiceStatus>{
            {ProviderServiceState::WAITING_FOR_READINESS, "PAYMASTER_RESTORE_GUARD"},
            {ProviderServiceState::WAITING_FOR_READINESS, "PAYMASTER_UNKNOWN_FAILURE"},
            {ProviderServiceState::WAITING_FOR_UNLOCK, {}},
            {ProviderServiceState::FAULT, {}}, {ProviderServiceState::STOPPED, {}}}) {
        const auto work = PlanProviderWork(status, true, true);
        BOOST_CHECK(!work.new_capacity && !work.request_continuations && !work.submits);
    }
    const auto active = PlanProviderWork({ProviderServiceState::ACTIVE, {}}, true, true);
    BOOST_CHECK(active.new_capacity && active.request_continuations && active.submits);
    const auto drain = PlanProviderWork({ProviderServiceState::DRAIN_ONLY, {}}, true, true);
    BOOST_CHECK(!drain.new_capacity && drain.request_continuations && drain.submits);
}

BOOST_FIXTURE_TEST_CASE(provider_lifecycle_observation_matches_runtime_intent_without_authorizing_work, WalletTestingSetup)
{
    CWallet observed_wallet{m_node.chain.get(), "lifecycle-observation", CreateMockableWalletDatabase()};
    BOOST_REQUIRE(observed_wallet.LoadWallet() == DBErrors::LOAD_OK);
    const SecureString passphrase{"lifecycle observation fixture"};
    BOOST_REQUIRE(observed_wallet.EncryptWallet(passphrase));
    Manager manager{true};
    WalletContext context;
    context.paymaster = &manager;
    ProviderReadiness readiness;
    readiness.have_identity = readiness.have_settings = true;
    readiness.identity.provider_id = uint256S("a505");
    const auto records = GetMockableDatabase(observed_wallet).m_records;
    for (const bool locked : {true, false}) {
        if (!locked) BOOST_REQUIRE(observed_wallet.Unlock(passphrase));
        for (const bool enabled : {false, true}) {
            for (const bool autostart : {false, true}) {
                for (const bool requested : {false, true}) {
                    for (const bool running : {false, true}) {
                        manager.StopProvider(observed_wallet.GetName());
                        readiness.settings.enabled = enabled;
                        readiness.settings.autostart = autostart;
                        if (requested) {
                            ProviderWorkGuard guard{manager, observed_wallet.GetName(), readiness.identity.provider_id, false};
                            BOOST_REQUIRE(guard.Acquired());
                            BOOST_REQUIRE(manager.RequestProviderStart(observed_wallet.GetName(), readiness.identity.provider_id));
                        }
                        if (running) BOOST_REQUIRE(manager.StartProvider(observed_wallet.GetName(), readiness.identity.provider_id));
                        for (const auto mode : {ProviderOperationMode::AUTOMATIC, ProviderOperationMode::MANUAL}) {
                            readiness.settings.operation_mode = mode;
                            manager.SetProviderServiceStatus(observed_wallet.GetName(), ProviderServiceState::FAULT, "fixture fault");
                            const auto status = CaptureProviderLifecycleStatus(observed_wallet, context, readiness, false);
                            BOOST_CHECK_EQUAL(status.running, running);
                            BOOST_CHECK_EQUAL(status.start_requested, requested);
                            ProviderServiceState expected{ProviderServiceState::STOPPED};
                            if (enabled && running) {
                                expected = mode == ProviderOperationMode::MANUAL ? ProviderServiceState::MANUAL
                                    : locked ? ProviderServiceState::WAITING_FOR_UNLOCK : ProviderServiceState::FAULT;
                            } else if (enabled && (autostart || requested)) {
                                expected = locked ? ProviderServiceState::WAITING_FOR_UNLOCK : ProviderServiceState::WAITING_FOR_READINESS;
                            }
                            BOOST_CHECK(status.service.state == expected);
                            BOOST_CHECK(manager.GetProviderServiceStatus(observed_wallet.GetName()).state == ProviderServiceState::FAULT);
                        }
                    }
                }
            }
        }
    }
    BOOST_CHECK(GetMockableDatabase(observed_wallet).m_records == records);
    readiness.settings.enabled = true;
    readiness.settings.operation_mode = ProviderOperationMode::AUTOMATIC;
    readiness.ready = true;
    manager.SetProviderServiceStatus(observed_wallet.GetName(), ProviderServiceState::WAITING_FOR_READINESS, "PAYMASTER_PROVIDER_SYNCING");
    BOOST_CHECK(CaptureProviderLifecycleStatus(observed_wallet, context, readiness, false).service.state == ProviderServiceState::WAITING_FOR_READINESS);
    BOOST_CHECK(CaptureProviderLifecycleStatus(observed_wallet, context, readiness, true).service.state == ProviderServiceState::ACTIVE);
    context.paymaster = nullptr;
    BOOST_CHECK(CaptureProviderLifecycleStatus(observed_wallet, context, readiness, true).service.state == ProviderServiceState::STOPPED);
}

BOOST_FIXTURE_TEST_CASE(client_fallback_requires_an_available_successor, WalletTestingSetup)
{
    CKey recipient, provider;
    recipient.MakeNewKey(true);
    provider.MakeNewKey(true);
    const XOnlyPubKey identity{provider.GetPubKey()};
    const int64_t now{GetTime()};
    WalletContext context;
    PaymasterStore store{m_wallet};
    const auto allows = [](const ClientSessionView& view, const char* action) {
        return std::find(view.allowed_actions.begin(), view.allowed_actions.end(), action) != view.allowed_actions.end();
    };
    for (const auto& [limit, pinned] : {std::pair{3, false}, std::pair{1, false}, std::pair{3, true}}) {
        BOOST_TEST_CONTEXT("attempts " << limit << ", pinned " << pinned) {
            ClientPaymentOptions options;
            options.request_id = pinned ? "550e8400-e29b-41d4-a716-446655449501" :
                limit == 1 ? "550e8400-e29b-41d4-a716-446655449502" : "550e8400-e29b-41d4-a716-446655449503";
            options.maximum_attempts = limit;
            options.address = EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{recipient.GetPubKey()}});
            PaymentIntent intent;
            intent.request_id = options.request_id;
            intent.provider_id = GetPaymasterId(identity);
            intent.offer_id = GetRandHash();
            if (pinned) {
                options.preferred_provider = intent.provider_id;
                options.preferred_offer = intent.offer_id;
            }
            const COutPoint input{GetRandHash(), 0};
            const auto order = BuildClientPaymentOrder(options, DDCents{500}, {input});
            BOOST_REQUIRE(order);
            PaymentSession session;
            std::string error;
            BOOST_REQUIRE_MESSAGE(store.CreateOrJoinSession(options.request_id, order->canonical_request_hash,
                options.mode, now, session, error, &*order) == CreatePaymasterSessionResult::CREATED, error);
            intent.genesis_hash = order->genesis_hash;
            intent.session_id = session.session_id;
            intent.canonical_request_hash = session.canonical_request_hash;
            intent.client_nonce = GetRandHash();
            intent.user_dd_inputs = order->user_inputs;
            intent.recipient_script = order->recipient_script;
            intent.recipient_amount = order->requested_amount;
            intent.funding_model = FundingModel::SPONSORED;
            intent.sponsorship_scope = SponsorshipScope::PUBLIC;
            intent.policy_hash = GetRandHash();
            intent.expires_at = now + 30;
            ProviderAttempt attempt;
            attempt.attempt_id = GetRandHash();
            attempt.provider_id = intent.provider_id;
            attempt.provider_identity_key = identity;
            attempt.client_nonce = intent.client_nonce;
            attempt.unsigned_intent = SerializePaymentIntent(intent);
            attempt.created_at = attempt.updated_at = now;
            BOOST_REQUIRE_MESSAGE(store.PreparePaymentIntent(options.request_id, attempt, now, error), error);
            BOOST_REQUIRE(store.GetSessionByRequestId(options.request_id, session));
            const auto view = CaptureClientSession(store, session, "refresh").view;
            const bool eligible = !pinned && limit > 1;
            BOOST_CHECK_EQUAL(allows(view, "fallback"), eligible);
            BOOST_CHECK(allows(view, "resume"));
            BOOST_CHECK(allows(view, "abandon_unsigned"));
            ClientSessionView expired;
            BOOST_REQUIRE_MESSAGE(LoadClientSessionView(store, session, now + DEFAULT_RETRY_SECONDS, expired, error), error);
            BOOST_CHECK(!allows(expired, "fallback"));
            if (eligible) {
                const auto closed = ResolvePaymasterSession(context, m_wallet, options.request_id, "fallback", {});
                BOOST_CHECK(allows(closed.view, "resume"));
                BOOST_CHECK(!allows(closed.view, "fallback"));
            } else {
                BOOST_CHECK_EXCEPTION(ResolvePaymasterSession(context, m_wallet, options.request_id, "fallback", {}),
                    ApplicationError, [](const ApplicationError& failure) {
                        return failure.code == "PAYMASTER_SESSION_ACTION_NOT_ALLOWED";
                    });
            }
            ProviderAttempt saved;
            BOOST_REQUIRE(store.GetAttempt(attempt.attempt_id, saved));
            BOOST_CHECK(saved.state == (eligible ? AttemptState::REJECTED : AttemptState::CANDIDATE));
            BOOST_CHECK(saved.user_signed_psbt.empty() && saved.final_transaction.empty());
            BOOST_REQUIRE(store.GetSessionByRequestId(options.request_id, session));
            BOOST_CHECK(session.state == SessionState::INPUTS_RESERVED);
            BOOST_CHECK(session.attempt_ids == std::vector<uint256>{attempt.attempt_id});
            BOOST_CHECK(session.user_inputs == order->user_inputs);
            BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
            const auto canceled = ResolvePaymasterSession(context, m_wallet, options.request_id, "abandon_unsigned", {});
            BOOST_CHECK(canceled.view.unsigned_closed);
            BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, input));
        }
    }
}

BOOST_FIXTURE_TEST_CASE(client_order_replay_uses_persisted_terms_and_existing_hash, WalletTestingSetup)
{
    {
        LOCK(m_wallet.cs_wallet);
        const auto* tip = WITH_LOCK(::cs_main, return m_node.chainman->ActiveChain().Tip());
        BOOST_REQUIRE(tip);
        m_wallet.SetLastBlockProcessed(tip->nHeight, tip->GetBlockHash());
    }
    CKey key;
    key.MakeNewKey(true);
    ClientPaymentOptions original;
    original.request_id = "550e8400-e29b-41d4-a716-446655440021";
    original.address = EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    original.fee_cap = 57;
    original.maximum_attempts = 1;
    original.selection = SelectionMode::PRIVACY_WEIGHTED;
    const std::vector<COutPoint> inputs{{uint256S("01"), 3}, {uint256S("02"), 7}};
    auto order = BuildClientPaymentOrder(original, DDCents{325}, inputs);
    BOOST_REQUIRE(order);
    // Preserve the old exact tag, field order and widths across extraction.
    HashWriter before = TaggedHash("DigiByte Paymaster RPC Request v1");
    before << original.request_id << order->recipient_script << DDCents{325} << DDCents{57} << inputs
           << static_cast<uint8_t>(original.mode) << static_cast<uint8_t>(original.privacy)
           << static_cast<uint8_t>(original.selection) << original.maximum_attempts;
    BOOST_CHECK(before.GetSHA256() == order->canonical_request_hash);

    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    BOOST_CHECK(store.CreateOrJoinSession(original.request_id, order->canonical_request_hash,
        original.mode, GetTime(), session, error, &*order) == CreatePaymasterSessionResult::CREATED);
    BOOST_CHECK(session.user_inputs.empty()); // Replay metadata reserves/signs nothing.
    BOOST_CHECK(session.attempt_ids.empty());
    BOOST_CHECK(session.state == SessionState::CREATED);

    // Use fresh native accessors and the actual database codec/serializer,
    // never a mock that accepts arbitrary send options.
    PaymasterStore reopened{m_wallet};
    PaymentSession restored_session;
    BOOST_REQUIRE(reopened.GetSessionByRequestId(original.request_id, restored_session));
    auto snapshot = CaptureSessionSnapshot(restored_session, &reopened);
    BOOST_REQUIRE_MESSAGE(snapshot.resume_order, snapshot.resume_order_error);
    const auto valid_order = *snapshot.resume_order;
    const auto encoded = SessionToJSON(restored_session, &reopened);
    BOOST_REQUIRE(encoded.find_value("resume_order_available").isTrue());
    const auto& replay = encoded.find_value("resume_order");
    ClientPaymentOptions restored;
    restored.request_id = replay.find_value("request_id").get_str();
    restored.address = replay.find_value("to_address").get_str();
    restored.fee_cap = replay.find_value("maximum_paymaster_fee_cents").getInt<int64_t>();
    restored.maximum_attempts = replay.find_value("maximum_provider_attempts").getInt<int>();
    restored.selection = replay.find_value("selection").get_str() == "privacy_weighted"
        ? SelectionMode::PRIVACY_WEIGHTED : SelectionMode::LOWEST_TOTAL_COST;
    BOOST_CHECK_EQUAL(restored.fee_cap, 57);
    BOOST_CHECK_EQUAL(restored.maximum_attempts, 1);
    BOOST_CHECK(restored.selection == SelectionMode::PRIVACY_WEIGHTED);
    BOOST_CHECK_EQUAL(replay.find_value("selected_inputs")[0].find_value("vout").getInt<int>(), 3);
    BOOST_CHECK_EQUAL(replay.find_value("selected_inputs")[1].find_value("vout").getInt<int>(), 7);
    const auto replay_hash = CanonicalClientRequestHash(restored, DDCents{325}, inputs);
    BOOST_CHECK(replay_hash == restored_session.canonical_request_hash);
    BOOST_CHECK(reopened.CreateOrJoinSession(restored.request_id, replay_hash, restored.mode,
        GetTime(), restored_session, error) == CreatePaymasterSessionResult::JOINED);
    for (int field = 0; field < 3; ++field) {
        auto changed = restored;
        if (field == 0) changed.fee_cap = 100;
        if (field == 1) changed.maximum_attempts = 3;
        if (field == 2) changed.selection = SelectionMode::LOWEST_TOTAL_COST;
        BOOST_CHECK(reopened.CreateOrJoinSession(restored.request_id,
            CanonicalClientRequestHash(changed, DDCents{325}, inputs), changed.mode,
            GetTime(), restored_session, error) == CreatePaymasterSessionResult::CONFLICT);
        BOOST_CHECK_EQUAL(error, "PAYMASTER_REQUEST_ID_CONFLICT");
    }

    PaymentIntent intent;
    intent.genesis_hash = Params().GenesisBlock().GetHash();
    intent.request_id = session.request_id;
    intent.session_id = session.session_id;
    intent.canonical_request_hash = session.canonical_request_hash;
    intent.recipient_script = order->recipient_script;
    intent.user_dd_inputs = inputs;
    intent.requested_fee_mode = original.mode;
    intent.privacy_profile = original.privacy;
    intent.selection_mode = original.selection;
    BOOST_CHECK(ValidateClientPaymentOrder(*snapshot.resume_order, session, &intent,
        Params().GenesisBlock().GetHash(), error));
    intent.selection_mode = SelectionMode::LOWEST_TOTAL_COST;
    BOOST_CHECK(!ValidateClientPaymentOrder(*snapshot.resume_order, session, &intent,
        Params().GenesisBlock().GetHash(), error));

    const auto record_key = std::make_pair(DBKeys::PAYMASTER_CLIENT_ORDER, original.request_id);
    auto corrupt = *snapshot.resume_order;
    corrupt.maximum_service_fee = DDCents{100}; // Keep hash; invent different replay terms.
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(record_key, corrupt));
    snapshot = CaptureSessionSnapshot(session, &reopened);
    BOOST_CHECK(!snapshot.resume_order);
    BOOST_CHECK_EQUAL(snapshot.resume_order_error, "PAYMASTER_CLIENT_ORDER_BINDING_MISMATCH");
    BOOST_CHECK(ToJSON(snapshot).find_value("session_state").get_str() == "CREATED");
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(record_key, uint16_t{65535}));
    snapshot = CaptureSessionSnapshot(session, &reopened);
    BOOST_CHECK(!snapshot.resume_order);
    BOOST_CHECK_EQUAL(snapshot.resume_order_error, "PAYMASTER_CLIENT_ORDER_VERSION_UNSUPPORTED");
    BOOST_CHECK(snapshot.observation_requested); // Optional metadata never hides status.
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Erase(record_key));
    snapshot = CaptureSessionSnapshot(session, &reopened);
    BOOST_CHECK(!snapshot.resume_order);
    BOOST_CHECK_EQUAL(snapshot.resume_order_error, "PAYMASTER_CLIENT_ORDER_UNAVAILABLE");
    BOOST_CHECK(reopened.CreateOrJoinSession(restored.request_id, replay_hash, restored.mode,
        GetTime(), restored_session, error) == CreatePaymasterSessionResult::JOINED);

    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterClientOrder(valid_order));
    session.state = SessionState::FAILED;
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterSession(session));
    BOOST_REQUIRE_MESSAGE(reopened.PruneFinalSession(original.request_id, error), error);
    ClientPaymentOrder pruned_order;
    BOOST_CHECK(reopened.GetClientPaymentOrderWithStatus(original.request_id, pruned_order) == DatabaseReadStatus::NOT_FOUND);
    BOOST_REQUIRE(reopened.GetSessionByRequestId(original.request_id, restored_session));
    BOOST_CHECK(restored_session.canonical_request_hash == replay_hash); // Tombstone identity survives detail pruning.
    BOOST_REQUIRE(reopened.IsPrunedClientSession(restored_session, error));
    const auto closed = CaptureClientSession(reopened, restored_session, "refresh");
    BOOST_CHECK_EQUAL(closed.view.artifact, "pruned_session");
    BOOST_CHECK(closed.view.allowed_actions == std::vector<std::string>({"refresh", "dismiss"}));
    const auto encoded_closed = ToJSON(closed);
    BOOST_CHECK(!encoded_closed.find_value("session").exists("created_at"));
    BOOST_CHECK(!encoded_closed.find_value("session").exists("updated_at"));
    BOOST_CHECK(!encoded_closed.find_value("session").find_value("payment_confirmed").get_bool());
    auto invalid_closed = restored_session;
    invalid_closed.canonical_request_hash = uint256::ONE;
    BOOST_CHECK(!reopened.IsPrunedClientSession(invalid_closed, error));


    auto invented = valid_order;
    invented.request_id = "550e8400-e29b-41d4-a716-446655440022";
    BOOST_CHECK(store.CreateOrJoinSession(invented.request_id, invented.canonical_request_hash,
        original.mode, GetTime(), restored_session, error, &invented) == CreatePaymasterSessionResult::CONFLICT);
    BOOST_CHECK(!store.GetSessionByRequestId(invented.request_id, restored_session));
}

BOOST_FIXTURE_TEST_CASE(provider_first_replacement_binds_one_successor_to_closed_order, WalletTestingSetup)
{
    CKey key;
    key.MakeNewKey(true);
    ClientPaymentOptions original;
    original.signing_order = CollaborativeSigningOrder::PROVIDER_FIRST;
    original.request_id = "550e8400-e29b-41d4-a716-446655440025";
    original.address = EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    const std::vector<COutPoint> inputs{{uint256S("25"), 0}};
    const DDCents amount{325};
    PaymasterStore store{m_wallet};
    PaymentSession previous;
    std::string error;
    const auto old_order{BuildClientPaymentOrder(original, amount, inputs)};
    BOOST_REQUIRE(old_order);
    BOOST_REQUIRE(store.CreateOrJoinSession(original.request_id, old_order->canonical_request_hash, original.mode,
                    GetTime(), previous, error, &*old_order) == CreatePaymasterSessionResult::CREATED);
    ProviderAttempt previous_attempt;
    previous_attempt.version = ProviderAttempt::PROVIDER_FIRST_VERSION;
    previous_attempt.attempt_id = uint256S("26");
    previous_attempt.provider_id = uint256S("27");
    previous_attempt.session_id = previous.session_id;
    previous_attempt.state = AttemptState::QUOTED;
    previous.attempt_ids = {previous_attempt.attempt_id};
    previous.state = SessionState::AWAITING_USER_SIGNATURE;
    previous.user_inputs = inputs;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterAttempt(previous_attempt));
        BOOST_REQUIRE(batch.WritePaymasterSession(previous));
        InputReservation reservation;
        reservation.outpoint = inputs.front();
        reservation.request_id = previous.request_id;
        reservation.session_id = previous.session_id;
        reservation.created_at = previous.created_at;
        BOOST_REQUIRE(batch.WritePaymasterReservation(reservation));
    }

    ClientPaymentOptions replacement{original};
    replacement.request_id = "550e8400-e29b-41d4-a716-446655440028";
    replacement.previous_session_id = previous.session_id;
    replacement.preferred_provider = uint256S("28");
    replacement.preferred_offer = uint256S("29");
    replacement.maximum_attempts = 1;
    PaymentSession next;
    const auto create = [&](const ClientPaymentOptions& candidate) {
        const auto order{BuildClientPaymentOrder(candidate, amount, inputs)};
        BOOST_REQUIRE(order);
        return store.CreateOrJoinSession(candidate.request_id, order->canonical_request_hash,
            candidate.mode, GetTime(), next, error, &*order);
    };
    BOOST_CHECK(create(replacement) == CreatePaymasterSessionResult::CONFLICT);
    BOOST_REQUIRE_MESSAGE(store.AbandonUnsignedClientSession(original.request_id, GetTime(), error), error);
    auto same_provider{replacement};
    same_provider.preferred_provider = previous_attempt.provider_id;
    BOOST_CHECK(create(same_provider) == CreatePaymasterSessionResult::CONFLICT);

    auto& database{GetMockableDatabase(m_wallet)};
    const auto before{database.m_records};
    database.FailCommit();
    BOOST_CHECK(create(replacement) == CreatePaymasterSessionResult::DATABASE_ERROR);
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before);
    BOOST_REQUIRE_MESSAGE(create(replacement) == CreatePaymasterSessionResult::CREATED, error);
    const auto successor_id{next.session_id};
    BOOST_CHECK(create(replacement) == CreatePaymasterSessionResult::JOINED);
    BOOST_CHECK(next.session_id == successor_id);
    const auto snapshot{CaptureSessionSnapshot(next, &store)};
    BOOST_REQUIRE_MESSAGE(snapshot.resume_order, snapshot.resume_order_error);
    BOOST_CHECK(snapshot.resume_order->previous_session_id == previous.session_id);
    BOOST_CHECK(snapshot.resume_order->SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST);
    auto second_replacement{replacement};
    second_replacement.request_id = "550e8400-e29b-41d4-a716-446655440029";
    BOOST_CHECK(create(second_replacement) == CreatePaymasterSessionResult::DATABASE_ERROR);
    BOOST_CHECK(!store.GetSessionByRequestId(second_replacement.request_id, next));
}

BOOST_FIXTURE_TEST_CASE(client_selection_pair_survives_replay_and_rejects_changed_callers, WalletTestingSetup)
{
    {
        LOCK(m_wallet.cs_wallet);
        const auto* tip = WITH_LOCK(::cs_main, return m_node.chainman->ActiveChain().Tip());
        BOOST_REQUIRE(tip);
        m_wallet.SetLastBlockProcessed(tip->nHeight, tip->GetBlockHash());
    }
    CKey key;
    key.MakeNewKey(true);
    ClientPaymentOptions options;
    options.request_id = "550e8400-e29b-41d4-a716-446655440024";
    options.address = EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    options.preferred_provider = uint256S("11");
    options.preferred_offer = uint256S("12");
    const std::vector<COutPoint> inputs{{uint256S("13"), 0}};
    auto order = BuildClientPaymentOrder(options, DDCents{325}, inputs);
    BOOST_REQUIRE(order);
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    BOOST_REQUIRE(store.CreateOrJoinSession(options.request_id, order->canonical_request_hash,
        options.mode, GetTime(), session, error, &*order) == CreatePaymasterSessionResult::CREATED);
    const auto rows = GetMockableDatabase(m_wallet).m_records;
    auto snapshot = CaptureSessionSnapshot(session, &store);
    BOOST_REQUIRE(snapshot.resume_order);
    BOOST_CHECK(snapshot.resume_order->preferred_provider == *options.preferred_provider);
    BOOST_CHECK(snapshot.resume_order->preferred_offer == *options.preferred_offer);
    const auto json = SessionToJSON(session, &store).find_value("resume_order");
    BOOST_CHECK(json.find_value("selection_constraint_known").isTrue());
    BOOST_CHECK_EQUAL(json.find_value("preferred_provider_id").get_str(), options.preferred_provider->GetHex());
    BOOST_REQUIRE(LoadClientPaymentReplay(m_wallet, store, options, DDCents{325}, &inputs));
    for (int field{0}; field < 3; ++field) {
        auto changed = options;
        if (field == 0) changed.preferred_provider = uint256S("21");
        if (field == 1) changed.preferred_offer = uint256S("22");
        if (field == 2) { changed.preferred_provider.reset(); changed.preferred_offer.reset(); }
        BOOST_CHECK_EXCEPTION(LoadClientPaymentReplay(m_wallet, store, changed, DDCents{325}, &inputs),
            ApplicationError, [](const auto& e) { return e.code == "PAYMASTER_REQUEST_ID_CONFLICT"; });
        auto other = BuildClientPaymentOrder(changed, DDCents{325}, inputs);
        BOOST_REQUIRE(other);
        BOOST_CHECK(store.CreateOrJoinSession(options.request_id, other->canonical_request_hash,
            options.mode, GetTime(), session, error, &*other) == CreatePaymasterSessionResult::CONFLICT);
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == rows);
    }
    auto legacy = *snapshot.resume_order;
    legacy.version = 1;
    const auto record_key = std::make_pair(DBKeys::PAYMASTER_CLIENT_ORDER, options.request_id);
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Write(record_key, legacy));
    ClientPaymentOrder decoded;
    BOOST_REQUIRE(store.GetClientPaymentOrderWithStatus(options.request_id, decoded) == DatabaseReadStatus::FOUND);
    BOOST_CHECK_EQUAL(decoded.version, 1);
    BOOST_CHECK(decoded.preferred_provider.IsNull() && decoded.preferred_offer.IsNull());
    const auto legacy_rows = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(store.CreateOrJoinSession(options.request_id, order->canonical_request_hash,
        options.mode, GetTime(), session, error, &*order) == CreatePaymasterSessionResult::JOINED);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == legacy_rows);
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Erase(record_key));
    BOOST_CHECK(store.CreateOrJoinSession(options.request_id, order->canonical_request_hash,
        options.mode, GetTime(), session, error, &*order) == CreatePaymasterSessionResult::JOINED);
    BOOST_CHECK(store.GetClientPaymentOrderWithStatus(options.request_id, decoded) == DatabaseReadStatus::NOT_FOUND);
}

BOOST_FIXTURE_TEST_CASE(created_payment_resume_selects_original_unreserved_wallet_inputs, WalletTestingSetup)
{
    DigiDollarWallet dd_wallet{&m_wallet};
    CKey key;
    key.MakeNewKey(true);
    const CScript script = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    const auto add_confirmed_input = [&](const uint256& nonce, CAmount amount) {
        CMutableTransaction tx;
        tx.vin.emplace_back(COutPoint{nonce, 0});
        tx.vout.emplace_back(0, script);
        const auto transaction = MakeTransactionRef(std::move(tx));
        {
            LOCK(m_wallet.cs_wallet);
            const auto* tip = WITH_LOCK(::cs_main, return m_node.chainman->ActiveChain().Tip());
            BOOST_REQUIRE(tip);
            m_wallet.SetLastBlockProcessed(tip->nHeight, tip->GetBlockHash());
            m_wallet.AddToWallet(transaction, TxStateConfirmed{tip->GetBlockHash(), tip->nHeight, 0});
        }
        const COutPoint input{transaction->GetHash(), 0};
        dd_wallet.AddDDUTXO(input, amount);
        return input;
    };
    const auto first = add_confirmed_input(uint256S("21"), 1600);
    const auto second = add_confirmed_input(uint256S("22"), 1400);
    // Deliberately preserve the request's order rather than outpoint sorting.
    const std::vector<COutPoint> original_inputs{second, first};
    ClientPaymentOptions original;
    original.request_id = "550e8400-e29b-41d4-a716-446655440023";
    original.address = EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    original.subtract_fee = true;
    original.send_all = true;
    auto order = BuildClientPaymentOrder(original, DDCents{3000}, original_inputs);
    BOOST_REQUIRE(order);
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    BOOST_REQUIRE(store.CreateOrJoinSession(original.request_id, order->canonical_request_hash,
        original.mode, GetTime(), session, error, &*order) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(session.user_inputs.empty()); // Crash before ReserveInputs.
    const auto new_input = add_confirmed_input(uint256S("23"), 2000);
    BOOST_REQUIRE_EQUAL(dd_wallet.GetSpendableDDBalance().value(), 5000);
    std::vector<COutPoint> selected;
    std::vector<CAmount> amounts;
    CAmount total{0};
    // This is the same ordinary-wallet selection helper used by automatic
    // resume. It is a planner regression, not a signed/network payment fixture.
    auto replay = LoadClientPaymentReplay(m_wallet, store, original, DDCents{3000}, nullptr);
    BOOST_REQUIRE(replay);
    BOOST_REQUIRE_MESSAGE(SelectCreatedClientPaymentInputs(m_wallet, dd_wallet, replay->session,
        replay->original_inputs, DDCents{3000}, selected, total, &amounts, error), error);
    BOOST_CHECK(selected == original_inputs);
    BOOST_CHECK_EQUAL(total, 3000);
    BOOST_CHECK((amounts == std::vector<CAmount>{1400, 1600}));
    BOOST_CHECK(std::find(selected.begin(), selected.end(), new_input) == selected.end());
    BOOST_CHECK(CanonicalClientRequestHash(original, DDCents{3000}, selected) == session.canonical_request_hash);
    AutomaticPaymentParameters sweep;
    static_cast<ClientPaymentOptions&>(sweep) = original;
    sweep.amount = 3000;
    const auto joined_sweep = SelectOrJoinClientPaymentOrder(m_wallet, dd_wallet, sweep, DDCents{3000}, GetTime());
    BOOST_CHECK(joined_sweep.original_inputs == original_inputs);
    BOOST_CHECK(joined_sweep.session.session_id == session.session_id);
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, first));
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, second));
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(m_wallet.LockCoin(first));
    }
    BOOST_CHECK(!SelectCreatedClientPaymentInputs(m_wallet, dd_wallet, replay->session,
        replay->original_inputs, DDCents{3000}, selected, total, &amounts, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INPUT_LOCKED");
    BOOST_CHECK(selected.empty());
    BOOST_CHECK_EQUAL(total, 0);
    BOOST_CHECK(amounts.empty());
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(m_wallet.UnlockCoin(first));
    }
    PaymentSession other;
    BOOST_REQUIRE(store.CreateOrJoinSession("550e8400-e29b-41d4-a716-446655440024",
        uint256S("24"), FeeMode::PAYMASTER, GetTime(), other, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, other.request_id, {{first, ReservationRole::USER_DD}},
        FeeMode::PAYMASTER, GetTime(), error));
    BOOST_CHECK(!SelectCreatedClientPaymentInputs(m_wallet, dd_wallet, replay->session,
        replay->original_inputs, DDCents{3000}, selected, total, &amounts, error)); // Metadata cannot borrow another session's reservation.
    BOOST_CHECK(selected.empty());
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, first));
    BOOST_REQUIRE(store.GetSessionByRequestId(original.request_id, session));
    BOOST_CHECK(session.user_inputs.empty());
    BOOST_CHECK(session.attempt_ids.empty());
    BOOST_CHECK(session.state == SessionState::CREATED);
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ErasePaymasterClientOrder(original.request_id));
    BOOST_CHECK_EXCEPTION(LoadClientPaymentReplay(m_wallet, store, original, DDCents{3000}, nullptr),
        ApplicationError, [](const ApplicationError& failure) {
            return failure.code == "PAYMASTER_SESSION_DETAILS_UNAVAILABLE";
        });
    // Missing optional metadata preserves callers retaining exact original inputs.
    BOOST_REQUIRE(LoadClientPaymentReplay(m_wallet, store, original, DDCents{3000}, &original_inputs));

    // Ordinary orders use the same recovery from the pre-reservation gap.
    ClientPaymentOptions ordinary = original;
    ordinary.request_id = "550e8400-e29b-41d4-a716-446655440025";
    ordinary.subtract_fee = false;
    ordinary.send_all = false;
    const std::vector<COutPoint> ordinary_inputs{new_input};
    order = BuildClientPaymentOrder(ordinary, DDCents{500}, ordinary_inputs);
    BOOST_REQUIRE(order);
    BOOST_REQUIRE(store.CreateOrJoinSession(ordinary.request_id, order->canonical_request_hash,
        ordinary.mode, GetTime(), session, error, &*order) == CreatePaymasterSessionResult::CREATED);
    const auto smaller = add_confirmed_input(uint256S("25"), 600);
    BOOST_REQUIRE(dd_wallet.SelectDDCoins(500, selected, total, &amounts, &error));
    BOOST_CHECK(selected.front() == smaller); // Free selection would change request identity.
    replay = LoadClientPaymentReplay(m_wallet, store, ordinary, DDCents{500}, nullptr);
    BOOST_REQUIRE(replay);
    BOOST_REQUIRE_MESSAGE(SelectCreatedClientPaymentInputs(m_wallet, dd_wallet, replay->session,
        replay->original_inputs, DDCents{500}, selected, total, &amounts, error), error);
    BOOST_CHECK(selected == ordinary_inputs);
    BOOST_CHECK_EQUAL(total, 2000);
    BOOST_CHECK(CanonicalClientRequestHash(ordinary, DDCents{500}, selected) == session.canonical_request_hash);
}

BOOST_FIXTURE_TEST_CASE(client_order_selection_and_join_are_atomic_and_keep_original_inputs, WalletTestingSetup)
{
    for (const bool spare : {false, true}) {
        CWallet owner{m_node.chain.get(), "concurrent-order", CreateMockableWalletDatabase()};
        BOOST_REQUIRE(owner.LoadWallet() == DBErrors::LOAD_OK);
        DigiDollarWallet dd_wallet{&owner};
        CKey key;
        key.MakeNewKey(true);
        const auto script = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
        const auto add_input = [&](const uint256& nonce, CAmount value) {
            CMutableTransaction tx;
            tx.vin.emplace_back(COutPoint{nonce, 0});
            tx.vout.emplace_back(0, script);
            const auto ref = MakeTransactionRef(tx);
            const auto* tip = WITH_LOCK(cs_main, return m_node.chainman->ActiveChain().Tip());
            {
                LOCK(owner.cs_wallet);
                owner.SetLastBlockProcessed(tip->nHeight, tip->GetBlockHash());
                BOOST_REQUIRE(owner.AddToWallet(ref, TxStateConfirmed{tip->GetBlockHash(), tip->nHeight, 0}));
            }
            const COutPoint input{ref->GetHash(), 0};
            dd_wallet.AddDDUTXO(input, value);
            return input;
        };
        const auto first = add_input(uint256S("31"), 500);
        std::vector<COutPoint> other;
        if (spare) other.push_back(add_input(uint256S("32"), 600));
        AutomaticPaymentParameters input;
        input.request_id = "550e8400-e29b-41d4-a716-446655440031";
        input.address = EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
        input.amount = 500;
        auto& database = GetMockableDatabase(owner);
        DataStream session_key;
        session_key << std::make_pair(DBKeys::PAYMASTER_SESSION, input.request_id);
        std::optional<ClientPaymentReplay> result[2];
        std::exception_ptr failure[2];
        std::promise<void> started;
        auto ready = started.get_future();
        std::thread second;
        database.m_on_write = [&](Span<const std::byte> candidate) {
            if (second.joinable() || candidate.size() != session_key.size() ||
                !std::equal(candidate.begin(), candidate.end(), session_key.begin())) return;
            second = std::thread([&] {
                started.set_value();
                try { result[1] = SelectOrJoinClientPaymentOrder(owner, dd_wallet, input, DDCents{500}, GetTime()); }
                catch (...) { failure[1] = std::current_exception(); }
            });
            ready.wait(); // B is started; it must wait for A's local mutation.
        };
        try { result[0] = SelectOrJoinClientPaymentOrder(owner, dd_wallet, input, DDCents{500}, GetTime()); }
        catch (...) { failure[0] = std::current_exception(); }
        if (second.joinable()) second.join();
        database.m_on_write = {};
        BOOST_REQUIRE(!failure[0] && !failure[1]);
        BOOST_REQUIRE(result[0] && result[1]);
        BOOST_CHECK(result[0]->session.session_id == result[1]->session.session_id);
        BOOST_CHECK(result[0]->original_inputs == result[1]->original_inputs);
        BOOST_CHECK(result[0]->original_inputs == std::vector<COutPoint>{first});
        PaymasterStore store{owner};
        std::string error;
        BOOST_REQUIRE_MESSAGE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, input.request_id, {{first, ReservationRole::USER_DD}},
            FeeMode::PAYMASTER, GetTime(), error), error);
        const auto replay = SelectOrJoinClientPaymentOrder(owner, dd_wallet, input, DDCents{500}, GetTime());
        BOOST_CHECK(replay.original_inputs == result[0]->original_inputs);
        BOOST_CHECK(replay.session.state == SessionState::INPUTS_RESERVED);
        if (spare) {
            BOOST_CHECK_EXCEPTION(SelectOrJoinClientPaymentOrder(owner, dd_wallet, input, DDCents{500}, GetTime(), &other),
                ApplicationError, [](const ApplicationError& e) { return e.code == "PAYMASTER_REQUEST_ID_CONFLICT"; });
            for (int stage = 0; stage < 3; ++stage) {
                auto retried = input;
                retried.request_id.back() = static_cast<char>('2' + stage);
                const auto before = database.m_records;
                if (stage == 0) database.m_txn_pass = false;
                if (stage == 1) database.FailWriteAt(0);
                if (stage == 2) database.FailCommit();
                BOOST_CHECK_THROW(SelectOrJoinClientPaymentOrder(owner, dd_wallet, retried, DDCents{500}, GetTime()), ApplicationError);
                database.m_txn_pass = true;
                database.ClearFailureInjection();
                BOOST_CHECK(database.m_records == before);
                const auto repaired = SelectOrJoinClientPaymentOrder(owner, dd_wallet, retried, DDCents{500}, GetTime());
                const auto repeated = SelectOrJoinClientPaymentOrder(owner, dd_wallet, retried, DDCents{500}, GetTime());
                BOOST_CHECK(repaired.session.session_id == repeated.session.session_id);
                BOOST_CHECK(repaired.original_inputs == other);
            }
        }
    }
}

BOOST_FIXTURE_TEST_CASE(client_replay_conflicts_precede_preparation_and_preserve_reservations, WalletTestingSetup)
{
    CKey key, other_key;
    key.MakeNewKey(true);
    other_key.MakeNewKey(true);
    AutomaticPaymentParameters original;
    original.request_id = "550e8400-e29b-41d4-a716-446655440026";
    original.address = EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    original.amount = 500;
    original.fee_cap = 50;
    const std::vector<COutPoint> inputs{{uint256S("26"), 0}, {uint256S("27"), 1}};
    const auto order = BuildClientPaymentOrder(original, DDCents{original.amount}, inputs);
    BOOST_REQUIRE(order);
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    BOOST_REQUIRE(store.CreateOrJoinSession(original.request_id, order->canonical_request_hash,
        original.mode, GetTime(), session, error, &*order) == CreatePaymasterSessionResult::CREATED);
    // The same application guard is used by both public native entry points.
    // An unavailable transport cannot hide an earlier material-order conflict.
    WalletContext context;
    const auto is_conflict = [](const ApplicationError& failure) {
        return failure.code == "PAYMASTER_REQUEST_ID_CONFLICT";
    };
    const auto encode = [](const auto& record) {
        CDataStream stream{SER_DISK, CLIENT_VERSION};
        stream << record;
        return Hash(stream);
    };
    const auto check_retries = [&](const PaymentSession& expected) {
        const auto session_hash = encode(expected);
        std::optional<uint256> attempt_hash;
        if (!expected.attempt_ids.empty()) {
            ProviderAttempt attempt;
            BOOST_REQUIRE(store.GetAttempt(expected.attempt_ids.back(), attempt));
            attempt_hash = encode(attempt);
        }
        std::vector<InputReservation> reservations;
        for (const auto& input : expected.user_inputs) {
            InputReservation reservation;
            BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterReservation(input, reservation));
            reservations.push_back(reservation);
        }
        const auto reservation_hash = encode(reservations);
        for (int field = 0; field < 10; ++field) {
            auto changed = original;
            std::vector<COutPoint> changed_inputs = inputs;
            if (field == 0) ++changed.amount;
            if (field == 1) changed.address = EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{other_key.GetPubKey()}});
            if (field == 2) --changed.fee_cap;
            if (field == 3) changed.maximum_attempts = 1;
            if (field == 4) changed.selection = SelectionMode::PRIVACY_WEIGHTED;
            if (field == 5) { changed.privacy = PrivacyProfile::HIGH; changed.maximum_attempts = 1; }
            if (field == 6) changed.mode = FeeMode::AUTO;
            if (field == 7) changed.subtract_fee = true;
            if (field == 8) { changed.subtract_fee = true; changed.send_all = true; }
            if (field == 9) std::reverse(changed_inputs.begin(), changed_inputs.end());
            BOOST_CHECK_EXCEPTION(RequestAutomaticPaymasterPayment(context, m_wallet, changed,
                field == 9 ? &changed_inputs : nullptr), ApplicationError, is_conflict);
            QuoteParameters quote;
            static_cast<ClientPaymentOptions&>(quote) = changed;
            quote.provider_id = uint256S("28");
            quote.payment = changed.amount;
            quote.requested_amount = changed.amount;
            quote.inputs = changed_inputs;
            BOOST_CHECK_EXCEPTION(RequestPaymasterQuote(context, m_wallet, quote), ApplicationError, is_conflict);
            PaymentSession current;
            BOOST_REQUIRE(store.GetSessionByRequestId(original.request_id, current));
            BOOST_CHECK(encode(current) == session_hash);
            if (attempt_hash) {
                ProviderAttempt attempt;
                BOOST_REQUIRE(store.GetAttempt(expected.attempt_ids.back(), attempt));
                BOOST_CHECK(encode(attempt) == *attempt_hash);
            }
            std::vector<InputReservation> current_reservations;
            for (const auto& input : expected.user_inputs) {
                InputReservation reservation;
                BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterReservation(input, reservation));
                current_reservations.push_back(reservation);
                BOOST_CHECK(IsPaymasterInputReserved(m_wallet, input));
                BOOST_CHECK(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.IsLockedCoin(input)));
            }
            BOOST_CHECK(encode(current_reservations) == reservation_hash);
            BOOST_CHECK(!WalletBatch{m_wallet.GetDatabase()}.HasPaymasterClientFeeLedger());
        }
    };
    check_retries(session);
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveInputs(store, original.request_id,
        {{inputs[0], ReservationRole::USER_DD}, {inputs[1], ReservationRole::USER_DD}},
        original.mode, GetTime(), error));
    BOOST_REQUIRE(store.GetSessionByRequestId(original.request_id, session));
    check_retries(session);
    ProviderAttempt attempt;
    attempt.attempt_id = uint256S("29");
    attempt.session_id = session.session_id;
    attempt.provider_id = uint256S("28");
    attempt.created_at = attempt.updated_at = GetTime();
    session.attempt_ids = {attempt.attempt_id};
    for (const auto phase : {AttemptState::CANDIDATE, AttemptState::QUOTED,
                            AttemptState::REJECTED, AttemptState::QUOTE_EXPIRED}) {
        // These unsigned records deliberately have no accepted manifest. The
        // replay guard must reject changed parameters before interpreting or
        // modifying even incomplete/expired preparation artifacts.
        attempt.state = phase;
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterAttempt(attempt));
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterSession(session));
        check_retries(session);
    }

    std::array<bool, 2> joined{};
    std::array<std::thread, 2> workers;
    for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::thread{[&, i] {
            try {
                const auto replay = LoadClientPaymentReplay(m_wallet, store, original, DDCents{500}, nullptr);
                PaymentSession current;
                std::string failure;
                joined[i] = replay && replay->original_inputs == inputs &&
                    store.CreateOrJoinSession(original.request_id, order->canonical_request_hash,
                        original.mode, GetTime(), current, failure) == CreatePaymasterSessionResult::JOINED &&
                    encode(current) == encode(session);
            } catch (const std::exception&) {}
        }};
    }
    for (auto& worker : workers) worker.join();
    BOOST_CHECK(joined[0]);
    BOOST_CHECK(joined[1]);
}

BOOST_AUTO_TEST_CASE(retry_request_binding_preserves_historical_restricted_artifacts)
{
    CKey key;
    key.MakeNewKey(true);
    const XOnlyPubKey identity_key{key.GetPubKey()};
    const CScript recipient = GetScriptForDestination(WitnessV1Taproot{identity_key});
    const std::vector<COutPoint> inputs{{uint256S("01"), 0}, {uint256S("02"), 1}};
    ClientPaymentOptions options;
    options.request_id = "550e8400-e29b-41d4-a716-446655440001";
    options.address = EncodeDigiDollarAddress(WitnessV1Taproot{identity_key});
    options.fee_cap = 3;
    options.maximum_attempts = 1;
    options.identity_key = std::vector<unsigned char>{identity_key.begin(), identity_key.end()};
    RestrictedServiceDescriptor descriptor;
    descriptor.genesis_hash = Params().GenesisBlock().GetHash();
    descriptor.provider_id = GetPaymasterId(identity_key);
    descriptor.offer_id = uint256S("03");
    descriptor.policy_hash = uint256S("04");
    descriptor.sponsor_authorization_key = identity_key;
    descriptor.expires_at = 100;
    SponsorshipCapability capability;
    capability.genesis_hash = descriptor.genesis_hash;
    capability.provider_id = descriptor.provider_id;
    capability.offer_id = descriptor.offer_id;
    capability.policy_hash = descriptor.policy_hash;
    capability.recipient_script = recipient;
    capability.amount = DDCents{500};
    capability.payment_request_nonce = uint256S("05");
    capability.expires_at = 100;
    const auto encode = [](const auto& value) {
        CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
        stream << value;
        const auto bytes = MakeUCharSpan(stream);
        return std::vector<unsigned char>{bytes.begin(), bytes.end()};
    };
    options.descriptor = encode(descriptor);
    options.capability = encode(capability);
    const uint256 original = CanonicalClientRequestHash(
        options.request_id, recipient, DDCents{500}, DDCents{3}, inputs,
        options.mode, options.privacy, options.selection, options.maximum_attempts,
        false, false, identity_key, descriptor, capability);
    // Binding reconstruction neither validates an expired descriptor as a new
    // offer nor requires current Restricted issuance or provider policy.
    BOOST_CHECK(CanonicalClientRequestHash(options, DDCents{500}, inputs) == original);
    auto changed = options;
    ++changed.fee_cap;
    BOOST_CHECK(CanonicalClientRequestHash(changed, DDCents{500}, inputs) != original);
    changed = options;
    ++changed.maximum_attempts;
    BOOST_CHECK(CanonicalClientRequestHash(changed, DDCents{500}, inputs) != original);
    auto reversed_inputs = inputs;
    std::reverse(reversed_inputs.begin(), reversed_inputs.end());
    BOOST_CHECK(CanonicalClientRequestHash(options, DDCents{500}, reversed_inputs) != original);
    ++capability.expires_at;
    changed = options;
    changed.capability = encode(capability);
    BOOST_CHECK(CanonicalClientRequestHash(changed, DDCents{500}, inputs) != original);
    BOOST_CHECK(CanonicalClientRequestHash(options, DDCents{500}, inputs) == original);
}

BOOST_FIXTURE_TEST_CASE(active_tip_resolution_rejects_empty_unknown_and_inactive_locators,
                        TestChain100Setup)
{
    auto& chain = *m_node.chain;
    const CBlockLocator locator = chain.getTipLocator();
    const auto tip = ResolvePaymasterActiveTip(chain, locator);
    BOOST_REQUIRE(tip);
    BOOST_CHECK_EQUAL(tip->height, 100);
    BOOST_CHECK(tip->hash == locator.vHave.front());
    BOOST_CHECK(!ResolvePaymasterActiveTip(chain, CBlockLocator{}));

    CBlockLocator unknown = locator;
    unknown.vHave.front() = uint256::ONE;
    // Known ancestors following an unknown first entry grant no readiness.
    BOOST_CHECK(!ResolvePaymasterActiveTip(chain, unknown));

    const CBlockLocator genesis = WITH_LOCK(cs_main,
        return GetLocator(m_node.chainman->ActiveChain().Genesis()));
    const auto genesis_tip = ResolvePaymasterActiveTip(chain, genesis);
    BOOST_REQUIRE(genesis_tip);
    BOOST_CHECK_EQUAL(genesis_tip->height, 0);
    BOOST_CHECK(genesis_tip->hash == Params().GenesisBlock().GetHash());

    CBlockIndex* invalidated = WITH_LOCK(cs_main,
        return m_node.chainman->ActiveChain().Tip());
    BlockValidationState state;
    BOOST_REQUIRE(m_node.chainman->ActiveChainstate().InvalidateBlock(state, invalidated));
    // Reproduce a disconnect between locator capture and hash resolution.
    // The old first hash is known, but its still-active ancestors are no fallback.
    BOOST_CHECK(!ResolvePaymasterActiveTip(chain, locator));
    const auto shortened = ResolvePaymasterActiveTip(chain, chain.getTipLocator());
    BOOST_REQUIRE(shortened);
    BOOST_CHECK_EQUAL(shortened->height, tip->height - 1);
}

BOOST_FIXTURE_TEST_CASE(active_tip_resolution_handles_extension_and_same_height_replacement,
                        TestChain100Setup)
{
    auto& chain = *m_node.chain;
    const CBlockLocator original_locator = chain.getTipLocator();
    const auto original = ResolvePaymasterActiveTip(chain, original_locator);
    BOOST_REQUIRE(original);

    CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));
    // Extension leaves the captured block active without making it the latest tip.
    const auto retained = ResolvePaymasterActiveTip(chain, original_locator);
    BOOST_REQUIRE(retained);
    BOOST_CHECK(retained->hash == original->hash);
    BOOST_CHECK_EQUAL(retained->height, original->height);
    const CBlockLocator extended_locator = chain.getTipLocator();
    const auto extended = ResolvePaymasterActiveTip(chain, extended_locator);
    BOOST_REQUIRE(extended);
    BOOST_CHECK_EQUAL(extended->height, original->height + 1);
    BOOST_CHECK(extended->hash != retained->hash);

    CBlockIndex* invalidated = WITH_LOCK(cs_main,
        return m_node.chainman->ActiveChain().Tip());
    BlockValidationState state;
    BOOST_REQUIRE(m_node.chainman->ActiveChainstate().InvalidateBlock(state, invalidated));
    coinbaseKey.MakeNewKey(true);
    CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));
    const auto replacement = ResolvePaymasterActiveTip(chain, chain.getTipLocator());
    BOOST_REQUIRE(replacement);
    BOOST_CHECK_EQUAL(replacement->height, extended->height);
    BOOST_CHECK(replacement->hash != extended->hash);
    BOOST_CHECK(!ResolvePaymasterActiveTip(chain, extended_locator));
}

BOOST_FIXTURE_TEST_CASE(provider_readiness_requires_matching_wallet_and_index_tip,
                        TestChain100Setup)
{
    BOOST_REQUIRE(!g_txindex);
    struct IndexCleanup {
        ~IndexCleanup()
        {
            if (g_txindex) g_txindex->Interrupt();
            SyncWithValidationInterfaceQueue();
            if (g_txindex) g_txindex->Stop();
            g_txindex.reset();
        }
    } index_cleanup;
    CWallet wallet{m_node.chain.get(), "paymaster-readiness", CreateMockableWalletDatabase()};
    BOOST_REQUIRE(wallet.LoadWallet() == DBErrors::LOAD_OK);
    const auto tip = ResolvePaymasterActiveTip(*m_node.chain, m_node.chain->getTipLocator());
    BOOST_REQUIRE(tip);
    {
        LOCK(wallet.cs_wallet);
        wallet.SetLastBlockProcessed(tip->height, tip->hash);
    }
    BOOST_CHECK(!AutomaticProviderStateIsSynchronized(wallet));
    BOOST_CHECK(!ProviderTxIndexIsReady(wallet, false));
    BOOST_CHECK(!ProviderTxIndexIsReady(wallet, true));

    g_txindex = std::make_unique<TxIndex>(interfaces::MakeChain(m_node), 1 << 20, true);
    BOOST_REQUIRE(g_txindex->Init());
    BOOST_CHECK(!AutomaticProviderStateIsSynchronized(wallet));
    BOOST_CHECK(!ProviderTxIndexIsReady(wallet, false));
    BOOST_CHECK(!ProviderTxIndexIsReady(wallet, true));
    BOOST_REQUIRE(g_txindex->StartBackgroundSync());
    IndexWaitSynced(*g_txindex);
    BOOST_CHECK(AutomaticProviderStateIsSynchronized(wallet));
    BOOST_CHECK(ProviderTxIndexIsReady(wallet, false));
    BOOST_CHECK(ProviderTxIndexIsReady(wallet, true));

    // Exercise the automatic start caller, not only the bounded recovery API.
    // Repeated readiness attempts must advance pages instead of rescanning all
    // retained terminal history on every scheduler tick.
    {
        LOCK(wallet.cs_wallet);
        WalletBatch batch{wallet.GetDatabase()};
        BOOST_REQUIRE(batch.TxnBegin());
        for (size_t i{0}; i < 3 * PAYMASTER_BACKGROUND_SESSION_ROWS; ++i) {
            PaymentSession session;
            session.request_id = strprintf("550e8400-e29b-41d4-a716-%012u", i);
            session.session_id = uint256S(strprintf("%064x", i + 1));
            session.created_at = session.updated_at = 100;
            session.state = SessionState::FAILED;
            BOOST_REQUIRE(batch.WritePaymasterSession(session));
        }
        BOOST_REQUIRE(batch.TxnCommit());
    }
    WalletContext automatic_context;
    automatic_context.chain = m_node.chain.get();
    automatic_context.args = m_node.args;
    Manager automatic_manager{true};
    automatic_context.paymaster = &automatic_manager;
    const auto automatic_start = [&] {
        BOOST_CHECK_NO_THROW(StartPaymaster(automatic_context, wallet, false, ExecutionMode::AUTOMATIC));
        return GetPaymasterScanPosition(wallet.GetDatabase(), PaymasterScan::CLIENT_FINALS).request;
    };
    const auto first_page = automatic_start();
    BOOST_CHECK(!first_page.empty());
    BOOST_CHECK(automatic_start() > first_page);
    ForgetPaymasterSessionIndex(wallet.GetDatabase());

    {
        LOCK(wallet.cs_wallet);
        wallet.SetLastBlockProcessed(tip->height, uint256::ONE);
    }
    BOOST_CHECK(!AutomaticProviderStateIsSynchronized(wallet));
    BOOST_CHECK(ProviderTxIndexIsReady(wallet, false));
    {
        LOCK(wallet.cs_wallet);
        wallet.SetLastBlockProcessed(tip->height - 1, tip->hash);
    }
    BOOST_CHECK(!AutomaticProviderStateIsSynchronized(wallet));
    BOOST_CHECK(ProviderTxIndexIsReady(wallet, false));

    // Retain a real, synchronized index at the old tip. No timing assumption
    // about notification delivery can make the stale-index checks pass.
    SyncWithValidationInterfaceQueue();
    g_txindex->Stop();
    CBlockIndex* invalidated = WITH_LOCK(cs_main,
        return m_node.chainman->ActiveChain().Tip());
    BlockValidationState state;
    BOOST_REQUIRE(m_node.chainman->ActiveChainstate().InvalidateBlock(state, invalidated));
    coinbaseKey.MakeNewKey(true);
    CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));
    const auto replacement = ResolvePaymasterActiveTip(*m_node.chain, m_node.chain->getTipLocator());
    BOOST_REQUIRE(replacement);
    BOOST_REQUIRE_EQUAL(replacement->height, tip->height);
    BOOST_REQUIRE(replacement->hash != tip->hash);
    {
        LOCK(wallet.cs_wallet);
        wallet.SetLastBlockProcessed(replacement->height, replacement->hash);
    }
    const IndexSummary stale = g_txindex->GetSummary();
    BOOST_REQUIRE(stale.synced);
    BOOST_REQUIRE_EQUAL(stale.best_block_height, replacement->height);
    BOOST_REQUIRE(stale.best_block_hash == tip->hash);
    BOOST_CHECK(!AutomaticProviderStateIsSynchronized(wallet));
    BOOST_CHECK(!ProviderTxIndexIsReady(wallet, false));
}

BOOST_AUTO_TEST_CASE(maintenance_rpc_budget_matches_authorization_after_clock_rollback)
{
    CKey key;
    key.MakeNewKey(true);
    TaprootBuilder builder;
    builder.Finalize(XOnlyPubKey{key.GetPubKey()});
    ProviderMaintenanceOutput output;
    output.purpose = PoolPurpose::OPERATIONAL;
    output.asset = PoolAsset::DGB;
    output.script_pub_key = GetScriptForDestination(builder.GetOutput());
    output.dgb_value = DGBSatoshis{1000};

    ProviderReadiness readiness;
    readiness.have_liquidity_policy = true;
    readiness.have_maintenance_ledger = true;
    auto& policy = readiness.liquidity_policy;
    policy.paid_maintenance_approved = true;
    policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{100};
    policy.maximum_maintenance_fee_per_hour = DGBSatoshis{100};
    policy.maximum_maintenance_fee_per_day = DGBSatoshis{200};
    policy.updated_at = 100000;
    ProviderMaintenanceRecord confirmed;
    confirmed.operation_id = uint256S("01");
    confirmed.plan_id = uint256S("02");
    confirmed.outputs = {output};
    confirmed.maximum_fee = DGBSatoshis{100};
    confirmed.actual_fee = DGBSatoshis{100};
    confirmed.state = ProviderMaintenanceState::CONFIRMED;
    confirmed.transaction_id = uint256S("03");
    confirmed.created_at = confirmed.updated_at = 100000;
    readiness.maintenance_ledger.records = {confirmed};

    for (const int64_t high_water : {107200, 186401}) {
        BOOST_TEST_CONTEXT("accounting time floor " << high_water) {
            // A policy update advanced the durable clock; wall time then
            // moved backwards. The already confirmed spend is unchanged.
            readiness.maintenance_ledger.accounting_time_high_water = high_water;
            const auto status = ProviderLiquidityStatusToJSON(readiness, 100000);
            BOOST_CHECK_EQUAL(status.find_value("maintenance_fee_spent_last_hour_satoshis").getInt<int64_t>(), 0);
            BOOST_CHECK_EQUAL(status.find_value("maintenance_fee_spent_last_day_satoshis").getInt<int64_t>(),
                              high_water == 107200 ? 100 : 0);
            BOOST_CHECK_EQUAL(status.find_value("maintenance_fee_reserved_satoshis").getInt<int64_t>(), 0);

            auto candidate = confirmed;
            candidate.operation_id = uint256S("04");
            candidate.plan_id = uint256S("05");
            candidate.state = ProviderMaintenanceState::PLANNED;
            candidate.actual_fee = DGBSatoshis{0};
            candidate.transaction_id.SetNull();
            auto authorized_ledger = readiness.maintenance_ledger;
            std::string error;
            BOOST_REQUIRE(ReserveProviderMaintenanceBudget(authorized_ledger, policy, candidate, 100000, error));
            BOOST_CHECK_EQUAL(readiness.maintenance_ledger.records.size(), 1U);
            BOOST_CHECK_EQUAL(readiness.maintenance_ledger.records.front().updated_at, 100000);
            BOOST_CHECK_EQUAL(authorized_ledger.records.back().created_at, high_water);
        }
    }
}

BOOST_FIXTURE_TEST_CASE(payment_outcome_preserves_current_false_and_unknown_values, WalletTestingSetup)
{
    const auto* observation_tip = WITH_LOCK(::cs_main, return m_node.chainman->ActiveChain().Tip());
    BOOST_REQUIRE(observation_tip);
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.SetLastBlockProcessed(observation_tip->nHeight, observation_tip->GetBlockHash()));
    PaymasterStore store{m_wallet};
    PaymentSession session;
    std::string error;
    const std::string request_id = "11111111-1111-4111-8111-111111111111";
    BOOST_REQUIRE(store.CreateOrJoinSession(request_id, uint256::ONE, FeeMode::PAYMASTER,
        GetTime(), session, error) == CreatePaymasterSessionResult::CREATED);
    BOOST_REQUIRE(store.BindClientPaymentOrder(request_id, DDCents{900}, false, false, error));
    auto operation = CaptureClientPaymentOutcome(m_wallet, request_id);
    operation.queued = false;
    operation.service_fee_cents = DDCents{15};
    operation.authorization_commitment = uint256S("02");
    operation.authorization_accepted = true;
    operation.psbt = std::vector<unsigned char>{1, 2, 3};
    const auto current = CaptureClientPaymentOutcome(m_wallet, request_id, operation);
    BOOST_REQUIRE(current.requested_amount_cents);
    BOOST_CHECK_EQUAL(current.requested_amount_cents->value, 900);
    BOOST_REQUIRE(current.subtract_paymaster_fee_from_amount.has_value());
    BOOST_CHECK(!*current.subtract_paymaster_fee_from_amount);
    BOOST_REQUIRE(current.send_all_spendable_dd.has_value());
    BOOST_CHECK(!*current.send_all_spendable_dd);
    BOOST_REQUIRE(current.queued.has_value());
    BOOST_CHECK(!*current.queued);
    // An older operation cannot supply missing current authority or amounts.
    BOOST_CHECK(!current.service_fee_cents);
    BOOST_CHECK(!current.authorization_commitment);
    BOOST_CHECK(!current.authorization_accepted);
    BOOST_CHECK(!current.psbt);
    const auto json = ToJSON(current);
    BOOST_CHECK(!json.exists("service_fee_cents"));
    BOOST_CHECK(!json.find_value("subtract_paymaster_fee_from_amount").get_bool());
}

BOOST_AUTO_TEST_CASE(payment_rpc_preserves_units_false_values_and_artifacts)
{
    PaymentResult payment;
    payment.request_id = "11111111-1111-4111-8111-111111111111";
    payment.payment_cents = DDCents{12345};
    payment.service_fee_cents = DDCents{0};
    payment.user_total_cents = DDCents{12345};
    payment.funding_model = FundingModel::SPONSORED;
    payment.authorization_accepted = false;
    payment.processed = false;
    payment.queued = false;
    payment.psbt = std::vector<unsigned char>{0x70, 0x73, 0x62, 0x74, 0xff, 0x00};
    payment.txid = uint256S("01");
    const UniValue json = ToJSON(payment);
    BOOST_CHECK_EQUAL(json.find_value("payment_cents").getInt<int64_t>(), 12345);
    BOOST_CHECK_EQUAL(json.find_value("service_fee_cents").getInt<int64_t>(), 0);
    BOOST_CHECK_EQUAL(json.find_value("user_total_cents").getInt<int64_t>(), 12345);
    BOOST_CHECK_EQUAL(json.find_value("funding_model").get_str(), "sponsored");
    BOOST_CHECK(json.find_value("processed").isBool());
    BOOST_CHECK(!json.find_value("processed").get_bool());
    BOOST_CHECK(json.find_value("authorization_accepted").isBool());
    BOOST_CHECK(!json.find_value("authorization_accepted").get_bool());
    BOOST_CHECK(json.find_value("queued").isBool());
    BOOST_CHECK(!json.find_value("queued").get_bool());
    BOOST_CHECK(!json.exists("authorization_accepted_at"));
    BOOST_CHECK(!json.exists("broadcast"));
    BOOST_CHECK_EQUAL(json.find_value("psbt").get_str(), "cHNidP8A");
    BOOST_CHECK_EQUAL(json.find_value("txid").get_str(), uint256S("01").GetHex());
}

BOOST_AUTO_TEST_CASE(provider_start_and_deferred_work_keep_native_control_values)
{
    ProviderStartResult start;
    start.operation_mode = ProviderOperationMode::AUTOMATIC;
    start.service_state = ProviderServiceState::WAITING_FOR_READINESS;
    start.readiness_errors = {"PAYMASTER_INVALID_MAINTENANCE_LEDGER"};
    start.recovery.candidates = 2;
    start.recovery.recovered = 1;
    start.recovery.errors = {"PAYMASTER_RECOVERY_RETRY_REQUIRED"};
    const UniValue json = ToJSON(start);
    BOOST_CHECK(!start.running);
    BOOST_CHECK_EQUAL(json.find_value("running").get_bool(), start.running);
    BOOST_CHECK_EQUAL(json.find_value("readiness_errors")[0].get_str(), start.readiness_errors.front());
    BOOST_CHECK_EQUAL(json.find_value("service_state").get_str(), "waiting_for_readiness");
    BOOST_CHECK_EQUAL(json.find_value("recovery_candidates").getInt<int>(), 2);
    BOOST_CHECK_EQUAL(json.find_value("recovered_broadcasts").getInt<int>(), 1);
    BOOST_CHECK_EQUAL(json.find_value("expired_commits").getInt<int>(), 0);
    BOOST_CHECK(!json.exists("provider_id"));
    BOOST_CHECK(!json.exists("endpoint"));
    BOOST_CHECK(!json.exists("transport"));

    ProviderProcessingResult deferred;
    deferred.queued = false;
    deferred.disposition = ProviderProcessingDisposition::DEFERRED;
    deferred.message_type = "capacity";
    deferred.deferral_reason = "PAYMASTER_PROVIDER_BUSY";
    const UniValue response = ToJSON(deferred);
    BOOST_CHECK(deferred.IsDeferred());
    BOOST_CHECK(response.find_value("deferred").get_bool());
    BOOST_CHECK(!response.find_value("queued").get_bool());
    BOOST_CHECK(!response.exists("commit"));
    BOOST_CHECK(!response.exists("recovery"));
    BOOST_CHECK(!response.exists("txid"));
}

BOOST_AUTO_TEST_CASE(provider_processing_disposition_preserves_rpc_contract)
{
    for (const auto disposition : {ProviderProcessingDisposition::NO_MESSAGE,
                                  ProviderProcessingDisposition::PROCESSED,
                                  ProviderProcessingDisposition::REJECTED,
                                  ProviderProcessingDisposition::DEFERRED}) {
        ProviderProcessingResult result;
        result.disposition = disposition;
        result.rejection_reason = "PAYMASTER_INVALID_QUOTE_REQUEST";
        result.deferral_reason = "PAYMASTER_PROVIDER_BUSY";
        result.result_status = PaymasterResultStatus::REJECTED;
        for (const std::optional<bool> delivery : {std::optional<bool>{}, std::optional<bool>{false}, std::optional<bool>{true}}) {
            result.queued = delivery;
            const auto json = ToJSON(result);
            BOOST_CHECK_EQUAL(json.find_value("processed").get_bool(), disposition != ProviderProcessingDisposition::NO_MESSAGE);
            BOOST_CHECK_EQUAL(json.exists("rejected"), disposition == ProviderProcessingDisposition::REJECTED);
            BOOST_CHECK_EQUAL(json.exists("deferred"), disposition == ProviderProcessingDisposition::DEFERRED);
            BOOST_CHECK_EQUAL(json.exists("rejection_reason"), result.IsRejected());
            BOOST_CHECK_EQUAL(json.exists("deferral_reason"), result.IsDeferred());
            if (json.exists("rejected")) BOOST_CHECK(json.find_value("rejected").get_bool());
            if (json.exists("deferred")) BOOST_CHECK(json.find_value("deferred").get_bool());
            BOOST_CHECK_EQUAL(json.exists("queued"), delivery.has_value());
            if (delivery) BOOST_CHECK_EQUAL(json.find_value("queued").get_bool(), *delivery);
            BOOST_CHECK_EQUAL(json.find_value("result_status").get_str(), "rejected");
        }
    }
}

BOOST_AUTO_TEST_CASE(application_error_rpc_retains_disposition_and_absence)
{
    try {
        InvokePaymasterService([]() -> UniValue {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_NOT_FOUND",
                                   ErrorDisposition::RECONCILE, true);
        });
        BOOST_FAIL("application error was not propagated");
    } catch (const UniValue& error) {
        BOOST_CHECK_EQUAL(error.find_value("code").getInt<int>(), RPC_WALLET_ERROR);
        BOOST_CHECK_EQUAL(error.find_value("message").get_str(), "PAYMASTER_SESSION_NOT_FOUND");
        const auto& data = error.find_value("data");
        BOOST_CHECK_EQUAL(data.find_value("paymaster_code").get_str(), "PAYMASTER_SESSION_NOT_FOUND");
        BOOST_CHECK_EQUAL(data.find_value("disposition").get_str(),
                          ErrorDispositionName(ErrorDisposition::RECONCILE));
        BOOST_CHECK(data.find_value("session_absent").get_bool());
    }
}

BOOST_AUTO_TEST_CASE(native_finance_and_automation_json_preserve_complete_observations)
{
    ProviderFinanceStatus finance;
    finance.query.period = ProviderFinancePeriod::ALL;
    finance.provider_id = uint256::ONE;
    finance.report.metadata.revision = 7;
    finance.report.metadata.history_complete_from = 100;
    auto& total = finance.report.periods[size_t(ProviderFinancePeriod::ALL)];
    total.total.dd_income = DDCents{15};
    total.total.dgb_cost = DGBSatoshis{7};
    total.total.successful_transfers = total.total.user_paid_transfers = 3;
    total.income[0] = 15;
    total.cost[0] = 7;
    finance.average_service_fee[size_t(ProviderFinancePeriod::ALL)] = DDCents{5};
    UniValue json = ToJSON(finance);
    BOOST_CHECK_EQUAL(json.find_value("period").get_str(), "all");
    BOOST_CHECK_EQUAL(json.find_value("revision").getInt<uint64_t>(), 7U);
    BOOST_CHECK_EQUAL(json.find_value("service_fee_income_cents").getInt<int64_t>(), 15);
    BOOST_CHECK_EQUAL(json.find_value("dgb_operating_cost_satoshis").getInt<int64_t>(), 7);
    BOOST_CHECK_EQUAL(json.find_value("average_service_fee_cents").getInt<int64_t>(), 5);
    BOOST_CHECK(json.find_value("backup_required").isFalse());
    BOOST_CHECK_EQUAL(json.find_value("pool_capital").find_value("carrier_withdrawable_cents").getInt<int64_t>(), 0);
    BOOST_CHECK_EQUAL(json.find_value("period_summaries").find_value("today").find_value("successful_transfers").getInt<uint64_t>(), 0U);
    BOOST_CHECK_EQUAL(json.find_value("model_breakdown").find_value("public_sponsored").find_value("service_fee_income_cents").getInt<int64_t>(), 0);
    for (const auto* field : {"oracle_price_micro_usd", "valuation_time", "estimated_result_usd", "daily_totals", "events", "next_cursor"}) {
        BOOST_CHECK(!json.exists(field));
    }
    // Unknown valuation is omitted; a known zero estimate remains a number.
    finance.valuation = ProviderFinanceValuation{1000000, 12345, 0.0};
    finance.query.include_events = true;
    finance.report.next_cursor = "abcd";
    ProviderFinanceEvent event;
    event.event_id = uint256S("02");
    event.transaction_id = uint256S("03");
    event.kind = ProviderFinanceEventKind::TRANSFER;
    event.state = ProviderFinanceEventState::CONFIRMED;
    event.funding_model = FundingModel::SPONSORED;
    event.sponsorship_scope = SponsorshipScope::PUBLIC;
    event.created_at = 100;
    event.confirmed_at = 101;
    finance.report.events.push_back(event);
    json = ToJSON(finance);
    BOOST_CHECK(json.find_value("estimated_result_usd").isNum());
    BOOST_CHECK_EQUAL(json.find_value("estimated_result_usd").get_real(), 0.0);
    BOOST_CHECK_EQUAL(json.find_value("valuation_time").getInt<int64_t>(), 12345);
    BOOST_CHECK(json.find_value("daily_totals").isArray());
    BOOST_CHECK_EQUAL(json.find_value("events").size(), 1U);
    BOOST_CHECK_EQUAL(json.find_value("events")[0].find_value("funding_model").get_str(), "sponsored");
    BOOST_CHECK_EQUAL(json.find_value("events")[0].find_value("sponsorship_scope").get_str(), "public");
    BOOST_CHECK_EQUAL(json.find_value("next_cursor").get_str(), "abcd");

    ProviderAutomationSnapshot automation;
    json = ToJSON(automation);
    BOOST_CHECK(json.find_value("configured").isFalse());
    BOOST_CHECK(json.find_value("enabled").isFalse());
    BOOST_CHECK(json.find_value("paid_maintenance_approved").isFalse());
    BOOST_CHECK(json.find_value("pending_transaction").isFalse());
    for (const auto& [state, name] : std::vector<std::pair<ProviderAutomationState, const char*>>{
             {ProviderAutomationState::READY, "ready"}, {ProviderAutomationState::OFF, "off"},
             {ProviderAutomationState::BLOCKED, "blocked"}, {ProviderAutomationState::PAUSED, "paused"},
             {ProviderAutomationState::WAITING_CONFIRMATION, "waiting_confirmation"}, {ProviderAutomationState::WORKING, "working"}}) {
        automation.state = state;
        BOOST_CHECK_EQUAL(ToJSON(automation).find_value("state").get_str(), name);
    }
}

BOOST_FIXTURE_TEST_CASE(pool_refresh_uses_current_reservations_instead_of_caller_snapshot, WalletTestingSetup)
{
    LOCK(m_wallet.cs_wallet);
    CKey key;
    key.MakeNewKey(true);
    const CScript script = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256::ONE, 0});
    for (int i = 0; i < 3; ++i) funding.vout.emplace_back(MIN_ADMISSION_DGB_SATOSHIS, script);
    BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(funding),
        TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
    std::vector<ProviderPoolEntry> current;
    for (uint32_t i = 0; i < 2; ++i) {
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{funding.GetHash(), i};
        entry.script_pub_key = script;
        entry.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        entry.updated_at = 1000;
        current.push_back(entry);
    }
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(current));
    auto stale = current;
    // Interleave a new reservation and another pool insertion after status read.
    current.front().state = PoolEntryState::RESERVED;
    current.front().reservation_id = uint256S("ab");
    auto added = current.back();
    added.outpoint.n = 2;
    current.push_back(added);
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(current));
    std::string error;
    BOOST_REQUIRE_MESSAGE(RefreshPoolConfirmationHeights(m_wallet, stale, error), error);
    BOOST_REQUIRE_EQUAL(stale.size(), 3U);
    BOOST_CHECK(stale.front().state == PoolEntryState::RESERVED);
    BOOST_CHECK(stale.front().reservation_id == uint256S("ab"));
    BOOST_CHECK_EQUAL(stale.back().confirmation_height, 1);
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(current));
    BOOST_CHECK(current.front().state == PoolEntryState::RESERVED);
    BOOST_CHECK(current.front().reservation_id == uint256S("ab"));
    BOOST_REQUIRE_EQUAL(current.size(), 3U);
    stale.front().state = PoolEntryState::AVAILABLE;
    stale.front().reservation_id.SetNull();
    BOOST_REQUIRE(RefreshPoolConfirmationHeights(m_wallet, stale, error, false));
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(current));
    BOOST_CHECK(current.front().state == PoolEntryState::RESERVED);
}

BOOST_FIXTURE_TEST_CASE(maintenance_history_is_bounded_and_observes_later_wallet_transactions, WalletTestingSetup)
{
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
    CKey key;
    key.MakeNewKey(true);
    const CScript script = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    ProviderMaintenanceOutput output;
    output.script_pub_key = script;
    output.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
    ProviderMaintenanceRecord record;
    record.operation_id = uint256S("11");
    record.plan_id = uint256S("12");
    record.outputs = {output};
    record.maximum_fee = DGBSatoshis{100};
    record.created_at = record.updated_at = 1000;
    ProviderMaintenanceLedger ledger;
    ledger.records.push_back(record);
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    for (uint32_t i = 0; i < 600; ++i) {
        CMutableTransaction unrelated;
        unrelated.vin.emplace_back(COutPoint{uint256::ONE, i});
        unrelated.vout.emplace_back(1, CScript{} << OP_TRUE);
        BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(unrelated), TxStateInactive{}));
    }
    size_t recovered{0};
    std::string error;
    ProviderLiquidityPolicy policy;
    BOOST_CHECK(!RunAutomaticDGBReplenishment(m_wallet, policy, 0, 1, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_RECONCILING");
    BOOST_CHECK_EQUAL(recovered, 0U);
    BOOST_CHECK(!RunAutomaticCarrierReplenishment(m_wallet, policy, 0, 1, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_RECONCILING");
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    // A completed negative lookup is cheap until the wallet changes.
    BOOST_REQUIRE(ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_CHECK_EQUAL(recovered, 0U);
    // A rehash invalidates traversal order; restart instead of skipping history.
    m_wallet.mapWallet.rehash(m_wallet.mapWallet.bucket_count() * 2);
    BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_RECONCILING");
    BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    // AddToWallet can retain an in-memory insertion when WriteTx fails before
    // NotifyTransactionChanged. A matching bucket count cannot hide that change.
    CMutableTransaction unnotified;
    unnotified.vin.emplace_back(COutPoint{uint256S("14"), 0});
    unnotified.vout.emplace_back(1, CScript{} << OP_TRUE);
    m_wallet.mapWallet.try_emplace(unnotified.GetHash(), MakeTransactionRef(unnotified), TxStateInactive{});
    BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_RECONCILING");
    BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    CMutableTransaction completed;
    completed.vin.emplace_back(COutPoint{uint256S("13"), 0});
    completed.vout.emplace_back(output.dgb_value.value, script);
    BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(completed), TxStateInactive{}));
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    BOOST_CHECK_EQUAL(recovered, 1U);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK(ledger.records.front().transaction_id == completed.GetHash());
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::BROADCAST);
    BOOST_REQUIRE(ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_CHECK_EQUAL(recovered, 0U);
}

BOOST_FIXTURE_TEST_CASE(maintenance_inventory_pruning_preserves_spends_releases_and_atomic_history, WalletTestingSetup)
{
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetLastBlockProcessed(500, Params().GenesisBlock().GetHash());
    CKey key;
    key.MakeNewKey(true);
    const auto script = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    ProviderMaintenanceLedger ledger;
    std::vector<ProviderPoolEntry> all;
    CMutableTransaction spending;
    const int64_t now = GetTime();
    for (uint32_t group{0}; group < 10; ++group) {
        CMutableTransaction transaction;
        transaction.vin.emplace_back(COutPoint{uint256::ONE, group});
        ProviderMaintenanceRecord record;
        record.operation_id = (HashWriter{} << std::string{"maintenance"} << group).GetHash();
        record.plan_id = record.operation_id;
        record.state = ProviderMaintenanceState::CONFIRMED;
        record.maximum_fee = record.actual_fee = DGBSatoshis{100};
        record.created_at = record.updated_at = now;
        for (uint32_t n{0}; n < 30; ++n) {
            CKey output_key;
            output_key.MakeNewKey(true);
            ProviderMaintenanceOutput output;
            output.script_pub_key = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{output_key.GetPubKey()}});
            output.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS + n};
            record.outputs.push_back(output);
            transaction.vout.emplace_back(output.dgb_value.value, output.script_pub_key);
        }
        record.transaction_id = transaction.GetHash();
        BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(transaction), TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
        for (uint32_t n{0}; n < 30; ++n) {
            ProviderPoolEntry entry;
            entry.outpoint = COutPoint{record.transaction_id, n};
            entry.state = all.size() < 280 ? PoolEntryState::SPENT : PoolEntryState::AVAILABLE;
            entry.purpose = record.outputs[n].purpose;
            entry.script_pub_key = record.outputs[n].script_pub_key;
            entry.dgb_value = record.outputs[n].dgb_value;
            entry.origin_commit_key = record.operation_id;
            entry.confirmation_height = 1;
            entry.updated_at = now;
            if (all.size() < 280) spending.vin.emplace_back(entry.outpoint);
            all.push_back(entry);
        }
        ledger.records.push_back(record);
    }
    spending.vout.emplace_back(1, CScript{} << OP_TRUE);
    BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(spending), TxStateInactive{}));
    WalletBatch batch{m_wallet.GetDatabase()};
    std::vector<ProviderPoolEntry> pool(all.begin() + 44, all.end());
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(pool));
    std::string error;
    BOOST_REQUIRE_MESSAGE(ValidateProviderMaintenanceLedger(ledger, error), error);
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    size_t recovered{0};
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    BOOST_CHECK_EQUAL(pool.size(), 256U);
    BOOST_CHECK_EQUAL(std::count_if(pool.begin(), pool.end(), [](const auto& entry) { return IsActiveProviderPoolState(entry.state); }), 20);

    // Source retirement can occur before the changed working row was ever
    // persisted: protect its full committed before-image through pruning.
    CWallet protected_wallet{m_node.chain.get(), "retired-protected-source", CreateMockableWalletDatabase()};
    WalletBatch protected_batch{protected_wallet.GetDatabase()};
    auto full = pool;
    for (auto& entry : full) { entry.state = PoolEntryState::AVAILABLE; entry.reservation_id.SetNull(); }
    full.front().state = PoolEntryState::COMMITTED;
    full.front().reservation_id = uint256::ONE;
    const auto protected_source = full.front();
    BOOST_REQUIRE(protected_wallet.AddToWallet(m_wallet.GetWalletTx(protected_source.outpoint.hash)->tx, TxStateInactive{}));
    BOOST_REQUIRE(protected_batch.WritePaymasterProviderPool(full));
    full.front().state = PoolEntryState::SPENT;
    BOOST_REQUIRE_MESSAGE(paymaster_store::internal::MakeProviderPoolRoom(full, 1, error), error);
    BOOST_REQUIRE(protected_batch.WritePaymasterProviderPool(full));
    ProviderPoolEntry before_image;
    BOOST_REQUIRE(protected_batch.ReadPaymasterPoolHistoryWithStatus(protected_source.outpoint, before_image) == DatabaseReadStatus::FOUND);
    BOOST_CHECK(before_image.state == PoolEntryState::COMMITTED);
    BOOST_CHECK(before_image.reservation_id == protected_source.reservation_id);
    BOOST_CHECK(before_image.script_pub_key == protected_source.script_pub_key);
    BOOST_CHECK(IsPaymasterInputReserved(protected_wallet, protected_source.outpoint));

    const auto released = pool.back().outpoint;
    pool.back().state = PoolEntryState::RELEASED;
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(pool));
    pool.pop_back();
    BOOST_REQUIRE(batch.TxnBegin());
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(pool));
    ProviderPoolEntry history;
    BOOST_CHECK(batch.ReadPaymasterPoolHistoryWithStatus(released, history) == DatabaseReadStatus::FOUND);
    BOOST_REQUIRE(batch.TxnAbort());
    BOOST_CHECK(batch.ReadPaymasterPoolHistoryWithStatus(released, history) == DatabaseReadStatus::NOT_FOUND);
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(pool));
    BOOST_REQUIRE(batch.ReadPaymasterPoolHistoryWithStatus(released, history) == DatabaseReadStatus::FOUND);
    BOOST_CHECK(history.state == PoolEntryState::RELEASED);
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    BOOST_CHECK(std::none_of(pool.begin(), pool.end(), [&](const auto& entry) { return entry.outpoint == released; }));
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, released));
    // History failures cannot be interpreted as an absent release decision.
    auto raw = m_wallet.GetDatabase().MakeBatch();
    BOOST_REQUIRE(raw->Write(std::make_pair(std::string{"pmpoolhistory"}, released), uint16_t{ProviderPoolEntry::CURRENT_VERSION + 1}));
    BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_POOL_HISTORY_READ");
    auto reenrolled = pool;
    reenrolled.push_back(history);
    reenrolled.back().state = PoolEntryState::AVAILABLE;
    const auto future_entry_rows = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!batch.WritePaymasterProviderPool(reenrolled));
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == future_entry_rows);
    BOOST_REQUIRE(raw->Write(std::make_pair(std::string{"pmpoolhistory"}, released), history));
    BOOST_REQUIRE(raw->Write(std::string{"pmpoolhistoryversion"}, uint16_t{2}));
    const auto future_rows = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!batch.WritePaymasterProviderPool(pool));
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == future_rows);
    BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_POOL_HISTORY_READ");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == future_rows);
}

BOOST_FIXTURE_TEST_CASE(maintenance_history_never_recovers_an_ambiguous_match, WalletTestingSetup)
{
    LOCK(m_wallet.cs_wallet);
    CKey key;
    key.MakeNewKey(true);
    const CScript script = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    ProviderMaintenanceOutput output;
    output.script_pub_key = script;
    output.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
    ProviderMaintenanceRecord record;
    record.operation_id = uint256S("21");
    record.plan_id = uint256S("22");
    record.outputs = {output};
    record.maximum_fee = DGBSatoshis{100};
    record.created_at = record.updated_at = 1000;
    ProviderMaintenanceLedger ledger;
    ledger.records.push_back(record);
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    for (uint32_t i = 0; i < 3; ++i) {
        CMutableTransaction candidate;
        candidate.vin.emplace_back(COutPoint{uint256::ONE, i});
        candidate.vout.emplace_back(output.dgb_value.value, script);
        BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(candidate), TxStateInactive{}));
    }
    size_t recovered{0};
    std::string error;
    BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_TRANSACTION_AMBIGUOUS");
    BOOST_CHECK_EQUAL(recovered, 0U);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK(ledger.records.front().transaction_id.IsNull());
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::PLANNED);
    // Only two candidates are retained. Removing one must rescan for the
    // omitted third candidate before any remaining match can become authority.
    for (size_t remaining = 2; remaining > 0; --remaining) {
        const uint256 deleted = m_wallet.mapWallet.begin()->first;
        m_wallet.mapWallet.erase(deleted);
        m_wallet.NotifyTransactionChanged(deleted, CT_DELETED);
        BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_RECONCILING");
        if (remaining == 2) {
            BOOST_CHECK(!ReconcileProviderMaintenance(m_wallet, recovered, error));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_TRANSACTION_AMBIGUOUS");
        } else {
            BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
            BOOST_CHECK_EQUAL(recovered, 1U);
            BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
            BOOST_CHECK(ledger.records.front().transaction_id == m_wallet.mapWallet.begin()->first);
        }
    }
}

BOOST_FIXTURE_TEST_CASE(concurrent_replenishment_retains_one_current_budget_plan, WalletTestingSetup)
{
    // Automatic refill plans only for a wallet at the active tip with a
    // ready transaction index.
    BOOST_REQUIRE(!g_txindex);
    struct IndexCleanup {
        ~IndexCleanup()
        {
            if (g_txindex) g_txindex->Interrupt();
            SyncWithValidationInterfaceQueue();
            if (g_txindex) g_txindex->Stop();
            g_txindex.reset();
        }
    } index_cleanup;
    g_txindex = std::make_unique<TxIndex>(interfaces::MakeChain(m_node), 1 << 20, true);
    BOOST_REQUIRE(g_txindex->Init());
    BOOST_REQUIRE(g_txindex->StartBackgroundSync());
    IndexWaitSynced(*g_txindex);
    {
        const auto tip = ResolvePaymasterActiveTip(*m_node.chain, m_node.chain->getTipLocator());
        BOOST_REQUIRE(tip);
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(tip->height, tip->hash);
    }
    BOOST_REQUIRE(AutomaticProviderStateIsSynchronized(m_wallet));
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetBroadcastTransactions(true);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
        ProviderPolicy offer;
        offer.funding_models = FUNDING_MODEL_SPONSORED;
        offer.min_payment = DDCents{100};
        offer.max_payment = DDCents{MAX_DD_OUTPUT_CENTS};
        offer.maximum_network_fee = DGBSatoshis{20000000};
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterPolicy(offer));
    }
    ProviderLiquidityPolicy policy;
    policy.paid_maintenance_approved = true;
    policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{10000000};
    policy.maximum_maintenance_fee_per_hour = DGBSatoshis{20000000};
    policy.maximum_maintenance_fee_per_day = DGBSatoshis{30000000};
    policy.updated_at = 1000;
    // This operation consumes a previously approved policy/ledger pair; it
    // must never initialize missing financial authority from a planning call.
    ProviderMaintenanceLedger initial;
    initial.accounting_time_high_water = GetTime();
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterLiquidityPolicy(policy));
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterMaintenanceLedger(initial));

    std::string mode_error;
    BOOST_CHECK(!RunAutomaticDGBReplenishment(m_wallet, policy, 0, 1, mode_error));
    BOOST_CHECK_EQUAL(mode_error, "PAYMASTER_PROVIDER_SETTINGS_NOT_FOUND");
    ProviderMaintenanceLedger unchanged;
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterMaintenanceLedger(unchanged));
    BOOST_CHECK(unchanged.records.empty());
    ProviderPolicy saved_offer;
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterPolicy(saved_offer));
    ProviderSettings settings;
    settings.enabled = true;
    settings.operation_mode = ProviderOperationMode::AUTOMATIC;
    settings.policy_hash = GetProviderPolicyHash(saved_offer);
    settings.updated_at = GetTime();
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterSettings(settings));

    std::array<bool, 2> results{};
    std::array<std::string, 2> errors;
    std::array<std::thread, 2> workers;
    std::atomic<int> ready{0};
    for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::thread([&, i] {
            ++ready;
            while (ready.load() != 2) std::this_thread::yield();
            results[i] = RunAutomaticDGBReplenishment(m_wallet, policy, 0, 1, errors[i]);
        });
    }
    for (auto& worker : workers) worker.join();
    for (size_t i = 0; i < results.size(); ++i) {
        BOOST_CHECK(!results[i]);
        BOOST_CHECK_EQUAL(errors[i], "PAYMASTER_POOL_WAITING_DGB");
    }
    LOCK(m_wallet.cs_wallet);
    ProviderMaintenanceLedger ledger;
    BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE_EQUAL(ledger.records.size(), 1U);
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::PLANNED);
    BOOST_CHECK(ledger.records.front().transaction_id.IsNull());
    ProviderMaintenanceBudgetUsage usage;
    std::string error;
    BOOST_REQUIRE(SummarizeProviderMaintenanceBudget(ledger, GetTime(), usage, error));
    BOOST_CHECK_EQUAL(usage.reserved_fee.value, policy.maximum_maintenance_fee_per_transaction.value);
}

BOOST_FIXTURE_TEST_CASE(withdrawal_preview_replacement_preserves_independent_signed_evidence, WalletTestingSetup)
{
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    const auto script = [&] {
        const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "withdrawal release");
        BOOST_REQUIRE(destination);
        return GetScriptForDestination(*destination);
    };
    const int64_t now = GetTime();
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{GetRandHash(), 0});
    funding.vout.emplace_back(0, script());
    const auto parent = MakeTransactionRef(funding);
    BOOST_REQUIRE(m_wallet.AddToWallet(parent, TxStateInactive{}));
    ProviderMaintenanceOutput output;
    output.asset = PoolAsset::DD_CARRIER;
    output.purpose = PoolPurpose::OPERATIONAL;
    output.script_pub_key = script();
    output.carrier_value = DDCents{100};
    ProviderCarrierWithdrawalPlan previous;
    previous.plan_id = GetRandHash();
    previous.operation_id = GetRandHash();
    previous.mode = CarrierWithdrawalMode::ALL_EXCESS;
    previous.source_carriers = {{parent->GetHash(), 0}};
    previous.replacement_carriers = {output};
    previous.excess_script_pub_key = script();
    previous.excess_amount = DDCents{100};
    previous.estimated_fee = DGBSatoshis{10000000};
    previous.liquidity_policy_updated_at = previous.created_at = now;
    previous.expires_at = now + 600;
    ProviderMaintenanceRecord record;
    record.operation_id = previous.operation_id;
    record.plan_id = previous.plan_id;
    record.kind = ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS;
    record.outputs = previous.replacement_carriers;
    record.source_inputs = previous.source_carriers;
    record.withdrawal_excess_script_pub_key = previous.excess_script_pub_key;
    record.withdrawal_excess_amount = previous.excess_amount;
    record.maximum_fee = previous.estimated_fee;
    record.created_at = record.updated_at = now;
    ProviderMaintenanceLedger ledger;
    ledger.records = {record};
    ProviderPoolEntry carrier;
    carrier.outpoint = previous.source_carriers.front();
    carrier.asset = PoolAsset::DD_CARRIER;
    carrier.purpose = PoolPurpose::OPERATIONAL;
    carrier.script_pub_key = parent->vout.front().scriptPubKey;
    carrier.carrier_value = DDCents{200};
    carrier.state = PoolEntryState::RESERVED;
    carrier.reservation_id = record.operation_id;
    carrier.updated_at = now;
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({carrier}));
    BOOST_REQUIRE(batch.WritePaymasterCarrierWithdrawalPlan(previous));
    auto next = previous;
    next.plan_id = GetRandHash();
    next.operation_id = GetRandHash();
    std::string error;
    // Deliberately exceed a maintenance-history page. Release must prove absence
    // itself rather than interpret an incomplete derived observation as absence.
    for (int i = 0; i < 260; ++i) {
        CMutableTransaction unrelated;
        unrelated.vin.emplace_back(COutPoint{GetRandHash(), 0});
        unrelated.vout.emplace_back(1, CScript() << OP_TRUE);
        BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(unrelated), TxStateInactive{}));
    }
    for (int mutation = 0; mutation < 3; ++mutation) {
        CMutableTransaction signed_work;
        signed_work.vin.emplace_back(mutation == 2 ? COutPoint{GetRandHash(), 0} : carrier.outpoint);
        signed_work.vin.front().scriptWitness.stack = {std::vector<unsigned char>(64, 1)};
        signed_work.vout.emplace_back(0, mutation == 0 ? output.script_pub_key : previous.excess_script_pub_key);
        const auto tx = MakeTransactionRef(signed_work);
        BOOST_REQUIRE(m_wallet.AddToWallet(tx, mutation == 1 ? TxState{TxStateConflicted{Params().GenesisBlock().GetHash(), 0}} : TxState{TxStateInactive{true}}));
        const auto before = GetMockableDatabase(m_wallet).m_records;
        BOOST_CHECK(!SaveCarrierWithdrawalPreview(m_wallet, next, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
        std::vector<uint256> remove{tx->GetHash()}, removed;
        BOOST_REQUIRE(m_wallet.ZapSelectTx(remove, removed) == DBErrors::LOAD_OK);
        BOOST_REQUIRE_EQUAL(removed.size(), 1U);
    }
    const auto before = GetMockableDatabase(m_wallet).m_records;
    GetMockableDatabase(m_wallet).FailWriteAt(0);
    BOOST_CHECK(!SaveCarrierWithdrawalPreview(m_wallet, next, error));
    GetMockableDatabase(m_wallet).ClearFailureInjection();
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    BOOST_REQUIRE_MESSAGE(SaveCarrierWithdrawalPreview(m_wallet, next, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::RELEASED);
    std::vector<ProviderPoolEntry> pool;
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    BOOST_CHECK(pool.front().state == PoolEntryState::AVAILABLE);
    BOOST_CHECK(pool.front().reservation_id.IsNull());
}

BOOST_FIXTURE_TEST_CASE(closed_client_transport_retires_payment_and_recovery_without_capacity_leak, WalletTestingSetup)
{
    auto& connman = static_cast<ConnmanTestMsg&>(*m_node.connman);
    CConnman::Options options;
    options.m_msgproc = m_node.peerman.get();
    options.nLocalServices = ServiceFlags{NODE_NETWORK | NODE_P2P_V2};
    options.nMaxConnections = 3;
    options.m_max_outbound_full_relay = 1;
    options.paymaster_outbound = 1;
    connman.Init(options);
    const auto endpoint = LookupNumeric("8.8.8.8", 12025);
    PaymentSession unresolved;
    unresolved.session_id = uint256S("f00");
    unresolved.state = SessionState::PENDING_PROVIDER;
    const auto retained = PaymentChannelKey(m_wallet, unresolved, uint256::ONE);
    BOOST_REQUIRE(connman.RequestPaymasterConnection(retained, endpoint, false).state == DirectState::QUEUED);
    const DirectKey other_wallet{"other-wallet", retained.operation, false, retained.provider_id};
    BOOST_REQUIRE(connman.RequestPaymasterConnection(other_wallet, endpoint, false).state == DirectState::QUEUED);
    BOOST_CHECK(!connman.ClaimPaymasterTestConnection(DirectNow() + DIRECT_WAIT_MS + 1));
    const auto before = GetMockableDatabase(m_wallet).m_records;
    for (unsigned index = 1; index <= 301; ++index) {
        PaymentSession session;
        session.session_id = uint256S(strprintf("%064x", index));
        session.state = SessionState::PENDING_PROVIDER;
        AlternativeRecoveryRecord recovery;
        recovery.session_id = session.session_id;
        recovery.recovery_id = uint256S(strprintf("%064x", index + 1000));
        recovery.recovery_provider_id = uint256::ONE;
        const auto payment = PaymentChannelKey(m_wallet, session, uint256::ONE);
        const auto recovery_key = RecoveryChannelKey(m_wallet, recovery);
        BOOST_REQUIRE(connman.RequestPaymasterConnection(payment, endpoint, false).state == DirectState::QUEUED);
        BOOST_REQUIRE(connman.RequestPaymasterConnection(recovery_key, endpoint, false).state == DirectState::QUEUED);
        BOOST_CHECK(!connman.ClaimPaymasterTestConnection(DirectNow() + DIRECT_WAIT_MS + 1));
        ReleaseClosedClientConnections(m_wallet, session);
        BOOST_CHECK(connman.RequestPaymasterConnection(payment, endpoint, false).state == DirectState::EXPIRED);
        BOOST_CHECK(connman.RequestPaymasterConnection(recovery_key, endpoint, false).state == DirectState::EXPIRED);
        if (index == 301) {
            session.state = SessionState::CONFLICTED;
            session.final_txid = uint256::ONE;
            session.created_at = 1;
            session.attempt_ids = {uint256::ONE};
            ReleaseClosedClientConnections(m_wallet, session);
            BOOST_CHECK(connman.RequestPaymasterConnection(payment, endpoint, false).state == DirectState::EXPIRED);
            BOOST_CHECK(connman.RequestPaymasterConnection(recovery_key, endpoint, false).state == DirectState::EXPIRED);
            session.created_at = 0;
            session.attempt_ids.clear();
        } else {
            session.state = index % 2 ? SessionState::CONFIRMED : SessionState::CANCELED_SAFE;
        }
        ReleaseClosedClientConnections(m_wallet, session);
        ReleaseClosedClientConnections(m_wallet, session); // Idempotent terminal delivery.
        BOOST_REQUIRE(connman.RequestPaymasterConnection(payment, endpoint, false).state == DirectState::QUEUED);
        BOOST_REQUIRE(connman.RequestPaymasterConnection(recovery_key, endpoint, false).state == DirectState::QUEUED);
        ReleaseClosedClientConnections(m_wallet, session);
    }
    BOOST_CHECK(connman.RequestPaymasterConnection(retained, endpoint, false).state == DirectState::EXPIRED);
    BOOST_CHECK(connman.RequestPaymasterConnection(other_wallet, endpoint, false).state == DirectState::EXPIRED);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before); // No financial side effects.
}

BOOST_AUTO_TEST_SUITE_END()
} // namespace
} // namespace wallet
