// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#include <boost/test/unit_test.hpp>
#include <common/args.h>
#include <paymaster/cli.h>
#include <paymaster/directory.h>
#include <paymaster/provider.h>
#include <paymaster/setup.h>
#include <paymaster/txbuilder.h>
#include <consensus/amount.h>
#include <array>
#include <iostream>
#include <stdexcept>
#include <sstream>
#include <algorithm>

using namespace DigiDollar::Paymaster;
namespace {
UniValue Snapshot()
{
    UniValue snapshot{UniValue::VOBJ}, provider{UniValue::VOBJ};
    snapshot.pushKV("schema_version", 1);
    snapshot.pushKV("network", "regtest");
    snapshot.pushKV("wallet", "provider");
    snapshot.pushKV("wallet_generation", "first-load");
    for (const auto& key : {"wallet_eligible", "wallet_locked", "settings_present", "enabled", "running", "autostart", "ready", "pool_ready"})
        provider.pushKV(key, std::string{key} == "wallet_eligible");
    provider.pushKV("readiness_errors", UniValue{UniValue::VARR});
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("safety", UniValue{UniValue::VOBJ});
    return snapshot;
}
SetupChoices Choices()
{
    SetupChoices choices;
    choices.display_name = "Provider";
    choices.policy = SetupDefaultPolicy();
    choices.safety = SetupDefaultSafety(20000000, true, false, false);
    choices.liquidity = SetupDefaultLiquidity(true);
    choices.pool = SetupCliDefaults(Snapshot()).pool;
    choices.pool.pushKV("execute", false);
    return choices;
}

UniValue WorkflowFunding()
{
    UniValue preview{UniValue::VOBJ};
    preview.pushKV("plan_id", std::string(64, 'a'));
    preview.pushKV("executed", false);
    preview.pushKV("accepted", false);
    preview.pushKV("cancelled", false);
    preview.pushKV("preparation", UniValue{UniValue::VARR});
    for (const auto* key : {"admission_dgb_slots", "missing_admission_dgb_slots", "admission_carrier_slots", "missing_admission_carrier_slots"}) preview.pushKV(key, 3);
    for (const auto* key : {"operational_dgb_slots", "missing_operational_dgb_slots", "operational_carrier_slots", "missing_operational_carrier_slots"}) preview.pushKV(key, 1);
    for (const auto* key : {"admission_dgb_satoshis_each", "operational_dgb_satoshis_each", "maximum_fee_satoshis"}) preview.pushKV(key, 20000000);
    preview.pushKV("carrier_cents_each", 100);
    preview.pushKV("total_output_satoshis", 80000000);
    preview.pushKV("total_carrier_cents", 400);
    preview.pushKV("maximum_total_fee_satoshis", 40000000);
    return preview;
}

// Simulate only the external effects of setup RPCs. The reducer must still
// require its separate reply and saved-observation boundaries.
UniValue SaveWorkflowStep(const SetupStep& step, UniValue& snapshot)
{
    auto provider = snapshot.find_value("provider");
    UniValue reply = step.expected;
    if (step.method == "createpaymasteridentity") {
        reply.pushKV("provider_id", std::string(64, 'b'));
        reply.pushKV("identity_key", std::string(64, 'c'));
        reply.pushKV("created_at", 1);
        provider.pushKV("provider_id", reply.find_value("provider_id"));
        provider.pushKV("display_name", reply.find_value("display_name"));
    } else if (step.method == "setpaymasterpolicy") {
        reply.pushKV("policy_hash", std::string(64, 'd'));
        provider.pushKV("policy", reply);
    } else if (step.method == "setpaymastersafetypolicy") {
        auto safety = snapshot.find_value("safety");
        safety.pushKV("policy", step.expected);
        snapshot.pushKV("safety", safety);
    } else if (step.method == "setpaymasterliquiditypolicy") {
        UniValue liquidity{UniValue::VOBJ};
        liquidity.pushKV("policy", step.expected);
        provider.pushKV("liquidity", liquidity);
    } else {
        for (const auto& key : step.expected.getKeys()) provider.pushKV(key, step.expected.find_value(key));
        if (step.method == "stoppaymaster") {
            provider.pushKV("enabled", false);
            provider.pushKV("autostart", false);
        }
    }
    snapshot.pushKV("provider", provider);
    return reply;
}

void AdvanceWorkflowToFunding(SetupWorkflow& workflow, UniValue& snapshot)
{
    for (size_t count{0}; count < 32; ++count) {
        const auto effect = workflow.Next();
        if (effect.kind == SetupWorkflow::EffectKind::PREVIEW_FUNDING) return;
        if (effect.kind == SetupWorkflow::EffectKind::OBSERVE) workflow.Observe(snapshot);
        else if (effect.kind == SetupWorkflow::EffectKind::CALL) workflow.AcceptReply(SaveWorkflowStep(effect.call, snapshot));
        else BOOST_FAIL("Unexpected setup effect before funding");
    }
    BOOST_FAIL("Setup did not reach its bounded funding step");
}
} // namespace
BOOST_AUTO_TEST_SUITE(paymaster_setup_tests)
BOOST_AUTO_TEST_CASE(workflow_checks_context_replies_and_saved_state_before_advancing)
{
    auto snapshot = Snapshot();
    SetupWorkflow workflow{snapshot, Choices()};
    BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::OBSERVE);
    auto other_wallet = snapshot;
    other_wallet.pushKV("wallet_generation", "replacement-load");
    BOOST_CHECK_THROW(workflow.Observe(other_wallet), std::runtime_error);
    workflow.Observe(snapshot);
    const auto identity = workflow.Next();
    BOOST_CHECK(identity.kind == SetupWorkflow::EffectKind::CALL);
    BOOST_CHECK_EQUAL(identity.call.method, "createpaymasteridentity");
    BOOST_CHECK_THROW(workflow.AcceptReply(UniValue{UniValue::VOBJ}), std::runtime_error);
    auto saved = snapshot;
    const auto reply = SaveWorkflowStep(identity.call, saved);
    workflow.AcceptReply(reply);
    BOOST_CHECK_EQUAL(workflow.StepIndex(), 0U);
    BOOST_CHECK_THROW(workflow.Observe(snapshot), std::runtime_error);
    workflow.Retry();
    workflow.Observe(saved);
    BOOST_CHECK_EQUAL(workflow.StepIndex(), 1U);
    const auto policy = workflow.Next();
    BOOST_CHECK_EQUAL(policy.call.method, "setpaymasterpolicy");
    BOOST_REQUIRE_EQUAL(policy.call.params.size(), 2U);
    BOOST_CHECK_EQUAL(policy.call.params[1].get_str(), std::string(64, '0'));
    workflow.AcceptReply(policy.call.expected);
    BOOST_CHECK_THROW(workflow.Observe(saved), std::runtime_error);
    SaveWorkflowStep(policy.call, saved);
    workflow.Observe(saved);
    BOOST_CHECK_EQUAL(workflow.StepIndex(), 2U);
}

BOOST_AUTO_TEST_CASE(workflow_reconciles_a_lost_successful_reply_without_repeating_the_call)
{
    auto snapshot = Snapshot();
    SetupWorkflow workflow{snapshot, Choices()};
    workflow.Observe(snapshot);
    const auto identity = workflow.Next();
    SaveWorkflowStep(identity.call, snapshot); // RPC committed, reply lost.
    workflow.Retry();
    BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::OBSERVE);
    workflow.Observe(snapshot);
    BOOST_CHECK_EQUAL(workflow.StepIndex(), 1U);
    const auto policy = workflow.Next();
    SaveWorkflowStep(policy.call, snapshot); // Same boundary for a policy write.
    workflow.Retry();
    workflow.Observe(snapshot);
    BOOST_CHECK_EQUAL(workflow.StepIndex(), 2U);
    const auto safety = workflow.Next();
    workflow.Retry(); // Failed before commit: only that same reviewed step may run.
    workflow.Observe(snapshot);
    BOOST_CHECK_EQUAL(workflow.Next().call.method, safety.call.method);
    BOOST_CHECK_EQUAL(workflow.Next().call.params.write(), safety.call.params.write());
}

BOOST_AUTO_TEST_CASE(workflow_funding_needs_exact_approval_and_rejects_changed_or_declined_scope)
{
    auto snapshot = Snapshot();
    const auto reviewed = WorkflowFunding();
    SetupWorkflow workflow{snapshot, Choices(), reviewed};
    AdvanceWorkflowToFunding(workflow, snapshot);
    auto reduced = reviewed;
    reduced.pushKV("plan_id", std::string(64, 'd'));
    reduced.pushKV("missing_admission_dgb_slots", 2);
    reduced.pushKV("total_output_satoshis", 60000000);
    workflow.AcceptFundingPreview(reduced);
    const auto execute = workflow.Next();
    BOOST_CHECK(execute.kind == SetupWorkflow::EffectKind::CALL && execute.call.unlock);
    BOOST_CHECK(execute.call.params[0].find_value("execute").isTrue());
    BOOST_CHECK_EQUAL(execute.call.params[0].find_value("plan_id").get_str(), std::string(64, 'd'));
    UniValue forged{UniValue::VOBJ};
    forged.pushKV("accepted", true);
    forged.pushKV("plan_id", std::string(64, 'e'));
    BOOST_CHECK_THROW(workflow.AcceptReply(forged), std::runtime_error);
    workflow.Retry();
    workflow.Observe(snapshot);
    workflow.AcceptFundingPreview(reduced);
    BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::REVIEW_FUNDING);
    BOOST_CHECK_THROW(workflow.ReviewFunding(false), std::runtime_error);
    BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::OBSERVE);
    workflow.Retry();
    workflow.Observe(snapshot);
    auto larger = reviewed;
    larger.pushKV("total_output_satoshis", 80000001);
    BOOST_CHECK(!SetupFundingWithinApproval(reviewed, larger));
    workflow.AcceptFundingPreview(larger);
    BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::REVIEW_FUNDING);
    workflow.ReviewFunding(true);
    forged.pushKV("plan_id", larger.find_value("plan_id"));
    workflow.AcceptReply(forged);
    BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::OBSERVE);
    workflow.Observe(snapshot);
    BOOST_CHECK_EQUAL(workflow.Next().call.method, "setpaymasterruntimesettings");
}

BOOST_AUTO_TEST_CASE(refill_approval_follows_finite_setup_funding)
{
    auto choices = Choices();
    choices.liquidity.pushKV("automatic_replenishment", true);
    choices.liquidity.pushKV("paid_maintenance_approved", true);
    const auto plan = BuildSetupPlan(Snapshot(), choices);
    size_t pool{plan.size()};
    std::vector<size_t> liquidity;
    for (size_t index{0}; index < plan.size(); ++index) {
        if (plan[index].method == "preparepaymasterpool") pool = index;
        if (plan[index].method == "setpaymasterliquiditypolicy") liquidity.push_back(index);
    }
    BOOST_REQUIRE(pool < plan.size());
    BOOST_REQUIRE_EQUAL(liquidity.size(), 2U);
    BOOST_CHECK(liquidity[0] < pool && pool < liquidity[1]);
    BOOST_CHECK(plan[liquidity[0]].params[0].find_value("automatic_replenishment").isFalse());
    BOOST_CHECK(plan[liquidity[0]].params[0].find_value("paid_maintenance_approved").isFalse());
    BOOST_CHECK(plan[liquidity[1]].params[0].find_value("automatic_replenishment").isTrue());
    BOOST_CHECK(plan[liquidity[1]].params[0].find_value("paid_maintenance_approved").isTrue());

    // Declining the exact funding review must not leave refill approved:
    // recurring refill would otherwise create the declined initial pool.
    auto snapshot = Snapshot();
    SetupWorkflow workflow{snapshot, choices};
    AdvanceWorkflowToFunding(workflow, snapshot);
    workflow.AcceptFundingPreview(WorkflowFunding());
    BOOST_REQUIRE(workflow.Next().kind == SetupWorkflow::EffectKind::REVIEW_FUNDING);
    BOOST_CHECK_THROW(workflow.ReviewFunding(false), std::runtime_error);
    const auto& saved = snapshot.find_value("provider").find_value("liquidity").find_value("policy");
    BOOST_CHECK(saved.find_value("automatic_replenishment").isFalse());
    BOOST_CHECK(saved.find_value("paid_maintenance_approved").isFalse());
}

BOOST_AUTO_TEST_CASE(workflow_retains_reviewed_funding_through_earlier_step_and_preview_retries)
{
    for (const bool committed : {false, true}) {
        auto snapshot = Snapshot();
        const auto reviewed = WorkflowFunding();
        SetupWorkflow workflow{snapshot, Choices(), reviewed};
        for (size_t count{0}; count < 8; ++count) {
            const auto effect = workflow.Next();
            if (effect.kind == SetupWorkflow::EffectKind::CALL && effect.call.method == "setpaymastersafetypolicy") break;
            if (effect.kind == SetupWorkflow::EffectKind::OBSERVE) workflow.Observe(snapshot);
            else {
                BOOST_REQUIRE(effect.kind == SetupWorkflow::EffectKind::CALL);
                workflow.AcceptReply(SaveWorkflowStep(effect.call, snapshot));
            }
        }
        const auto safety = workflow.Next();
        BOOST_REQUIRE_EQUAL(safety.call.method, "setpaymastersafetypolicy");
        if (committed) SaveWorkflowStep(safety.call, snapshot);
        workflow.Retry(); // Configuration failed, or committed with its reply lost.
        workflow.Observe(snapshot);
        AdvanceWorkflowToFunding(workflow, snapshot);
        workflow.Retry(); // A read-only funding preview failed before its reply.
        workflow.Observe(snapshot);
        BOOST_REQUIRE(workflow.Next().kind == SetupWorkflow::EffectKind::PREVIEW_FUNDING);
        auto reduced = reviewed;
        reduced.pushKV("plan_id", std::string(64, 'd'));
        reduced.pushKV("missing_admission_dgb_slots", 2);
        reduced.pushKV("total_output_satoshis", 60000000);
        workflow.AcceptFundingPreview(reduced);
        const auto effect = workflow.Next();
        BOOST_REQUIRE(effect.kind == SetupWorkflow::EffectKind::CALL);
        BOOST_CHECK(effect.call.unlock);
        BOOST_CHECK_EQUAL(effect.call.method, "preparepaymasterpool");
        BOOST_CHECK(effect.call.params[0].find_value("execute").isTrue());
        BOOST_CHECK_EQUAL(effect.call.params[0].find_value("plan_id").get_str(), std::string(64, 'd'));
    }
}

BOOST_AUTO_TEST_CASE(workflow_lost_funding_reply_resumes_only_the_saved_exact_plan)
{
    for (const bool same_plan : {false, true}) {
        auto snapshot = Snapshot();
        SetupWorkflow workflow{snapshot, Choices()};
        AdvanceWorkflowToFunding(workflow, snapshot);
        auto preview = WorkflowFunding();
        workflow.AcceptFundingPreview(preview);
        workflow.ReviewFunding(true);
        workflow.Retry(); // Exact execution may have committed; no reply exists.
        workflow.Observe(snapshot);
        UniValue preparation{UniValue::VARR};
        for (const auto* asset : {"dgb", "dd_carrier"}) {
            UniValue record{UniValue::VOBJ};
            record.pushKV("asset", asset);
            record.pushKV("state", "pending_creation");
            record.pushKV("plan_id", std::string(64, same_plan ? 'a' : 'f'));
            record.pushKV("maximum_fee_satoshis", preview.find_value("maximum_fee_satoshis"));
            preparation.push_back(record);
        }
        preview.pushKV("preparation", preparation);
        workflow.AcceptFundingPreview(preview);
        if (same_plan) {
            BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::OBSERVE);
            workflow.Observe(snapshot);
            BOOST_CHECK_EQUAL(workflow.Next().call.method, "setpaymasterruntimesettings");
        } else {
            BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::REVIEW_FUNDING);
        }
    }
}

BOOST_AUTO_TEST_CASE(workflow_rejects_incomplete_funding_and_completes_only_observed_steps)
{
    auto snapshot = Snapshot();
    SetupWorkflow workflow{snapshot, Choices()};
    AdvanceWorkflowToFunding(workflow, snapshot);
    auto malformed = WorkflowFunding();
    malformed.pushKV("accepted", true);
    BOOST_CHECK_THROW(workflow.AcceptFundingPreview(malformed), std::runtime_error);
    malformed.pushKV("accepted", false);
    malformed.pushKV("maximum_fee_satoshis", UniValue{});
    BOOST_CHECK_THROW(workflow.AcceptFundingPreview(malformed), std::runtime_error);
    auto no_funding = WorkflowFunding();
    for (const auto* key : {"missing_admission_dgb_slots", "missing_operational_dgb_slots", "missing_admission_carrier_slots", "missing_operational_carrier_slots"}) no_funding.pushKV(key, 0);
    for (const auto* key : {"total_output_satoshis", "total_carrier_cents", "maximum_total_fee_satoshis"}) no_funding.pushKV(key, 0);
    workflow.AcceptFundingPreview(no_funding);
    for (size_t count{0}; count < 8 && workflow.Next().kind != SetupWorkflow::EffectKind::COMPLETE; ++count) {
        const auto effect = workflow.Next();
        if (effect.kind == SetupWorkflow::EffectKind::OBSERVE) workflow.Observe(snapshot);
        else {
            BOOST_REQUIRE(effect.kind == SetupWorkflow::EffectKind::CALL);
            workflow.AcceptReply(SaveWorkflowStep(effect.call, snapshot));
        }
    }
    BOOST_CHECK(workflow.Next().kind == SetupWorkflow::EffectKind::COMPLETE);
    BOOST_CHECK(snapshot.find_value("provider").find_value("enabled").isTrue());
    BOOST_CHECK_EQUAL(workflow.Snapshot().write(), snapshot.write());
}
BOOST_AUTO_TEST_CASE(guided_setup_preserves_the_saved_network_fee_mode)
{
    auto snapshot = Snapshot();
    BOOST_CHECK(!SetupCliDefaults(snapshot).policy.exists("estimate_network_fee"));
    auto provider = snapshot.find_value("provider");
    auto policy = SetupDefaultPolicy();
    policy.pushKV("estimate_network_fee", true);
    provider.pushKV("policy", policy);
    snapshot.pushKV("provider", provider);
    auto draft = SetupCliDefaults(snapshot).policy;
    BOOST_CHECK(draft.find_value("estimate_network_fee").isTrue());
    draft.pushKV("quote_ttl", 75);
    BOOST_CHECK(ProjectSetupProviderPolicy(draft).find_value("estimate_network_fee").isTrue());

    ProviderPolicy expected;
    expected.version = ProviderPolicy::ESTIMATED_VERSION;
    expected.maximum_network_fee = DGBSatoshis{20000000};
    const auto payment = MinimumProviderOperationalDGBValue(expected);
    BOOST_REQUIRE_GT(payment, expected.maximum_network_fee.value);
    const auto saved = CalculateSetupCapital(ReadSetupNetworkFee(draft), 3, 2, 3, 2);
    BOOST_REQUIRE(saved);
    BOOST_CHECK_EQUAL(saved->dgb_satoshis, 3 * MIN_ADMISSION_DGB_SATOSHIS + 2 * payment);
    expected.maximum_network_fee = DGBSatoshis{50000000};
    const auto edited = CalculateSetupCapital(ReadSetupNetworkFee(draft, expected.maximum_network_fee.value), 3, 1, 0, 0);
    BOOST_REQUIRE(edited);
    BOOST_CHECK_EQUAL(edited->dgb_satoshis, 3 * MIN_ADMISSION_DGB_SATOSHIS + MinimumProviderOperationalDGBValue(expected));
    BOOST_CHECK(!CalculateSetupCapital(ReadSetupNetworkFee(draft, MAX_MONEY - 30000000), 3, 1, 0, 0));
    BOOST_CHECK(!CalculateSetupCapital(ReadSetupNetworkFee(draft, MAX_MONEY), 3, 1, 0, 0));
    draft.pushKV("estimate_network_fee", "unknown");
    BOOST_CHECK(!CalculateSetupCapital(ReadSetupNetworkFee(draft), 3, 1, 0, 0));
    BOOST_CHECK(!CalculateSetupCapital(ReadSetupNetworkFee(draft, 20000000), 3, 1, 0, 0));
}

BOOST_AUTO_TEST_CASE(edited_sponsored_proposal_preserves_the_fee_draft_and_raw_validation)
{
    auto draft = SetupDefaultPolicy();
    draft.pushKV("fee_rate_bps", 120);
    draft.pushKV("maximum_user_paid_service_fee_cents", 37);
    const auto original = draft.write();
    BOOST_CHECK_EQUAL(ProjectSetupProviderPolicy(draft).write(), original);
    UniValue models{UniValue::VARR};
    models.push_back("sponsored");
    draft.pushKV("funding_models", models);
    const auto sponsored_draft = draft.write();
    auto choices = Choices();
    choices.policy = draft;
    choices.safety = SetupDefaultSafety(20000000, false, true, false);
    choices.liquidity = SetupDefaultLiquidity(false);
    choices.pool.pushKV("admission_carrier_slots", 0);
    choices.pool.pushKV("operational_carrier_slots", 0);
    BOOST_CHECK_THROW(CheckSetupChoices(choices), std::exception);
    choices.policy = ProjectSetupProviderPolicy(draft);
    BOOST_CHECK_EQUAL(choices.policy.find_value("fee_rate_bps").getInt<int>(), 0);
    BOOST_CHECK_EQUAL(choices.policy.find_value("maximum_user_paid_service_fee_cents").getInt<int>(), 0);
    BOOST_CHECK_EQUAL(draft.write(), sponsored_draft);
    for (const auto& key : draft.getKeys()) {
        if (key != "fee_rate_bps" && key != "maximum_user_paid_service_fee_cents")
            BOOST_CHECK_EQUAL(choices.policy.find_value(key).write(), draft.find_value(key).write());
    }
    BOOST_CHECK_NO_THROW(CheckSetupChoices(choices));
    models.push_back("user_paid");
    draft.pushKV("funding_models", models);
    BOOST_CHECK_EQUAL(ProjectSetupProviderPolicy(draft).write(), draft.write());
    models.push_back("user_paid");
    draft.pushKV("funding_models", models);
    BOOST_CHECK_THROW(ProjectSetupProviderPolicy(draft), std::invalid_argument);
    for (const auto& invalid : {UniValue{UniValue::VARR}, UniValue{UniValue::VSTR, "sponsored"}}) {
        draft.pushKV("funding_models", invalid);
        BOOST_CHECK_THROW(ProjectSetupProviderPolicy(draft), std::invalid_argument);
    }
    models = UniValue{UniValue::VARR};
    models.push_back("future_model");
    draft.pushKV("funding_models", models);
    BOOST_CHECK_THROW(ProjectSetupProviderPolicy(draft), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(target_capital_requires_a_known_fee_and_checks_money_range)
{
    const auto capital = CalculateSetupCapital({50000000}, 3, 1, 3, 1);
    BOOST_REQUIRE(capital);
    BOOST_CHECK_EQUAL(capital->dgb_satoshis, 80000000);
    BOOST_CHECK_EQUAL(capital->carrier_cents, 400);
    BOOST_CHECK(SetupCarrierTargetCents(3, 1, 3, 1) == 400);
    BOOST_CHECK(SetupCarrierTargetCents(3, 1, 0, 0) == 0);
    BOOST_CHECK(!CalculateSetupCapital({}, 3, 1, 3, 1));
    const auto minimum = CalculateSetupCapital({1}, 3, 1, 3, 1);
    BOOST_REQUIRE(minimum);
    BOOST_CHECK_EQUAL(minimum->dgb_satoshis, 40000000);
    const auto limit = CalculateSetupCapital({MAX_MONEY - 30000000}, 3, 1, 0, 0);
    BOOST_REQUIRE(limit);
    BOOST_CHECK_EQUAL(limit->dgb_satoshis, MAX_MONEY);
    BOOST_CHECK(!CalculateSetupCapital({MAX_MONEY - 29999999}, 3, 1, 0, 0));
    BOOST_CHECK(!CalculateSetupCapital({MAX_MONEY}, 3, 16, 3, 16));
    // Just above the executable fee a slot also needs standard BIP86 change,
    // exactly as readiness and funding require.
    const int64_t ceiling{MIN_PAYMASTER_TX_FEE + 1};
    const auto change = CalculateSetupCapital({ceiling}, 3, 1, 0, 0);
    BOOST_REQUIRE(change);
    const int64_t payment_slot{change->dgb_satoshis - 3 * MIN_ADMISSION_DGB_SATOSHIS};
    BOOST_CHECK_EQUAL(payment_slot, MinimumProviderOperationalDGBValue(DGBSatoshis{ceiling}));
    BOOST_CHECK_GT(payment_slot, ceiling);
    // Capital is only shown for targets the wallet could store: the shared
    // rule needs three admission slots and paired carriers.
    for (const auto& counts : {std::array<int64_t, 4>{0, 1, 0, 0}, {2, 1, 3, 1}, {3, 1, 0, 1},
             {3, 1, 2, 1}, {3, 1, 1, 0}, {int64_t{1} << 40, 1, 0, 0}}) {
        BOOST_CHECK(!SetupCarrierTargetCents(counts[0], counts[1], counts[2], counts[3]));
        BOOST_CHECK(!CalculateSetupCapital({50000000}, counts[0], counts[1], counts[2], counts[3]));
    }
    std::string error;
    BOOST_CHECK(CheckSetupTargets(3, 1, 3, 1, /*user_paid=*/true, error));
    BOOST_CHECK(!CheckSetupTargets(3, 1, 3, 0, /*user_paid=*/true, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_USER_PAID_REQUIRES_CARRIER_POOL");
    BOOST_CHECK(CheckSetupTargets(3, 1, 0, 0, /*user_paid=*/false, error));
    BOOST_CHECK(!CheckSetupTargets(3, 1, 3, 1, /*user_paid=*/false, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_SPONSORED_POOL_HAS_CARRIERS");
    BOOST_CHECK(!CheckSetupTargets(3, 1, 0, 1, /*user_paid=*/false, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_POOL_TARGET");
    for (const int64_t fee : {int64_t{-1}, int64_t{0}, MAX_MONEY + 1})
        BOOST_CHECK(!CalculateSetupCapital({fee}, 3, 1, 3, 1));
    BOOST_CHECK(!CalculateSetupCapital({50000000}, -1, 1, 3, 1));
    BOOST_CHECK(!CalculateSetupCapital({50000000}, 3, 0, 3, 1));
    BOOST_CHECK(!CalculateSetupCapital({50000000}, 3, 17, 3, 1));
    BOOST_CHECK(!CalculateSetupCapital({50000000}, 3, 1, 17, 1));
}

BOOST_AUTO_TEST_CASE(offer_fee_conflicts_are_model_specific_and_read_only)
{
    auto policy = SetupDefaultPolicy();
    auto safety = SetupDefaultSafety(20000000, true, false, false);
    BOOST_CHECK(OperatorFeeLimitConflicts(policy, safety).empty());
    policy.pushKV("maximum_network_fee_dgb_satoshis", 50000000);
    BOOST_CHECK(OperatorFeeLimitConflicts(policy, safety).empty());
    safety = SetupDefaultSafety(5000000, true, false, false);
    const auto before = safety.write();
    auto conflicts = OperatorFeeLimitConflicts(policy, safety);
    BOOST_REQUIRE_EQUAL(conflicts.size(), 1U);
    BOOST_CHECK_EQUAL(conflicts[0].find_value("model").get_str(), "user_paid");
    BOOST_CHECK_EQUAL(conflicts[0].find_value("offer_fee_ceiling_satoshis").getInt<int64_t>(), 50000000);
    BOOST_CHECK_EQUAL(conflicts[0].find_value("payment_fee_limit_satoshis").getInt<int64_t>(), 5000000);
    const auto message = DescribeOperatorFeeLimitConflicts(conflicts);
    BOOST_CHECK(message.find("0.50000000 DGB") != std::string::npos);
    BOOST_CHECK(message.find("0.05000000 DGB") != std::string::npos);
    BOOST_CHECK(message.find("waiting for a rolling budget does not resolve") != std::string::npos);
    BOOST_CHECK_EQUAL(safety.write(), before);

    UniValue models{UniValue::VARR}; models.push_back("user_paid"); models.push_back("sponsored");
    policy.pushKV("funding_models", models);
    auto sponsored = SetupDefaultSafety(50000000, false, true, false).find_value("public_sponsored");
    safety.pushKV("public_sponsored", sponsored);
    BOOST_CHECK_EQUAL(OperatorFeeLimitConflicts(policy, safety).size(), 1U); // Only user paid is blocked.
    models = UniValue{UniValue::VARR}; models.push_back("sponsored");
    policy.pushKV("funding_models", models);
    BOOST_CHECK(OperatorFeeLimitConflicts(policy, safety).empty()); // Inactive smaller budget is harmless.
    policy.pushKV("maximum_network_fee_dgb_satoshis", 10000000);
    safety.pushKV("user_paid", SetupDefaultSafety(20000000, true, false, false).find_value("user_paid"));
    conflicts = OperatorFeeLimitConflicts(policy, safety);
    BOOST_REQUIRE_EQUAL(conflicts.size(), 2U); // Core also checks inactive stored caps above the ceiling.
    BOOST_CHECK(conflicts[0].find_value("offered").isFalse());
    auto invalid = policy;
    invalid.pushKV("maximum_network_fee_dgb_satoshis", UniValue{UniValue::VNUM, "9223372036854775808"});
    BOOST_CHECK(OperatorFeeLimitConflicts(invalid, safety).empty()); // Invalid data is not a known numeric conflict.
    BOOST_CHECK(OperatorFeeLimitConflicts(UniValue{}, safety).empty());
    BOOST_CHECK(OperatorFeeLimitConflicts(policy, UniValue{}).empty());
}

BOOST_AUTO_TEST_CASE(cli_status_uses_the_selected_wallet_without_mutations)
{
    ArgsManager args;
    args.ForceSetArg("-rpcwallet", "provider");
    std::ostringstream output;
    struct CaptureOutput {
        std::streambuf* previous;
        explicit CaptureOutput(std::ostream& target) : previous(std::cout.rdbuf(target.rdbuf())) {}
        ~CaptureOutput() { std::cout.rdbuf(previous); }
    } capture{output};
    int calls{0};
    auto snapshot = Snapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("service_state", "stopped");
    UniValue liquidity{UniValue::VOBJ};
    liquidity.pushKV("maintenance_state", "ready");
    liquidity.pushKV("policy", SetupDefaultLiquidity(true));
    for (const auto* key : {"maintenance_fee_reserved_satoshis", "maintenance_fee_spent_last_hour_satoshis", "maintenance_fee_spent_last_day_satoshis"})
        liquidity.pushKV(key, 0);
    provider.pushKV("liquidity", liquidity);
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("diagnostics", UniValue{UniValue::VARR});
    auto policy = SetupDefaultPolicy();
    policy.pushKV("maximum_network_fee_dgb_satoshis", 50000000);
    provider.pushKV("policy", policy);
    snapshot.pushKV("provider", provider);
    UniValue safety{UniValue::VOBJ};
    safety.pushKV("policy", SetupDefaultSafety(5000000, true, false, false));
    UniValue usage{UniValue::VOBJ};
    for (const auto* key : {"reserved_network_fee_satoshis", "spent_network_fee_last_hour_satoshis", "spent_network_fee_last_day_satoshis"}) usage.pushKV(key, 0);
    for (const auto* model : {"user_paid", "public_sponsored", "restricted_sponsored"}) safety.pushKV(model, usage);
    snapshot.pushKV("safety", safety);
    const CliRpc rpc = [&](const std::string& method, const UniValue& params, const std::optional<std::string>& wallet) {
        ++calls;
        BOOST_CHECK_EQUAL(method, "getpaymasteroperatorinfo");
        BOOST_CHECK(params.isArray() && params.empty());
        BOOST_REQUIRE(wallet.has_value());
        BOOST_CHECK_EQUAL(*wallet, "provider");
        return snapshot;
    };
    BOOST_CHECK_EQUAL(RunCli(false, args, "127.0.0.1", rpc), 0);
    BOOST_CHECK_EQUAL(calls, 1);
    BOOST_CHECK_EQUAL(output.str(), "RPC node: 127.0.0.1 (configured RPC port)\n" + OperatorSummary(snapshot));
    BOOST_CHECK(output.str().find("Configuration conflict (user_paid)") != std::string::npos);
    BOOST_CHECK(output.str().find("0.50000000 DGB; per-payment safety limit 0.05000000 DGB") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(cli_rejects_ambiguous_input_and_does_not_retry_failed_status)
{
    ArgsManager args;
    int calls{0};
    const CliRpc rpc = [&](const std::string&, const UniValue&, const std::optional<std::string>&) -> UniValue {
        ++calls;
        throw std::runtime_error("status reply unavailable");
    };
    BOOST_CHECK_EXCEPTION(RunCli(false, args, "127.0.0.1", rpc), std::runtime_error,
        [](const auto& error) { return std::string{error.what()} == "Select the wallet explicitly with -rpcwallet"; });
    args.ForceSetArg("-rpcwallet", "provider");
    for (const auto* option : {"-named", "-stdin", "-stdinwalletpassphrase"}) {
        args.ForceSetArg(option, "1");
        BOOST_CHECK_EXCEPTION(RunCli(false, args, "127.0.0.1", rpc), std::runtime_error,
            [](const auto& error) { return std::string{error.what()}.find("cannot be combined") != std::string::npos; });
        args.ForceSetArg(option, "0");
    }
    BOOST_CHECK_EQUAL(calls, 0);
    BOOST_CHECK_EXCEPTION(RunCli(false, args, "127.0.0.1", rpc), std::runtime_error,
        [](const auto& error) { return std::string{error.what()} == "status reply unavailable"; });
    BOOST_CHECK_EQUAL(calls, 1);
}

BOOST_AUTO_TEST_CASE(cli_setup_opens_existing_wallets_without_creation_or_blind_retry)
{
    for (int scenario{0}; scenario < 9; ++scenario) {
        BOOST_TEST_CONTEXT("wallet opening " << scenario) {
            bool loaded = scenario == 0;
            int observations{0}, loads{0}, directories{0};
            std::istringstream input{scenario == 3 ? "\n" : "yes\n"};
            std::ostringstream output;
            const CliRpc rpc = [&](const std::string& method, const UniValue& params,
                                   const std::optional<std::string>& wallet) -> UniValue {
                BOOST_CHECK(!wallet.has_value()); // Inventory/load use the node endpoint.
                if (method == "listwallets") {
                    BOOST_CHECK(params.isArray() && params.empty());
                    if (++observations == 2 && scenario == 6) loaded = true; // concurrent operator load
                    UniValue result{UniValue::VARR};
                    if (loaded) result.push_back("provider");
                    return result;
                }
                if (method == "listwalletdir") {
                    ++directories;
                    BOOST_CHECK(params.isArray() && params.empty());
                    if (scenario == 7) throw std::runtime_error("directory unavailable");
                    UniValue result{UniValue::VOBJ}, entries{UniValue::VARR}, entry{UniValue::VOBJ};
                    if (scenario != 1) {
                        entry.pushKV("name", "provider");
                        entries.push_back(entry);
                    }
                    if (scenario != 8) result.pushKV("wallets", entries);
                    return result;
                }
                BOOST_CHECK_EQUAL(method, "loadwallet");
                BOOST_REQUIRE(params.isArray() && params.size() == 1);
                BOOST_CHECK_EQUAL(params[0].get_str(), "provider");
                ++loads;
                loaded = scenario != 5;
                if (scenario == 4 || scenario == 5) throw std::runtime_error("load reply lost");
                return UniValue{UniValue::VOBJ};
            };
            if (scenario == 5 || scenario == 7 || scenario == 8) {
                BOOST_CHECK_THROW(OpenSetupWallet(input, output, "provider", rpc), std::runtime_error);
            } else {
                const auto expected = scenario == 1 ? SetupWalletOpenResult::MISSING :
                    scenario == 3 ? SetupWalletOpenResult::CANCELLED : SetupWalletOpenResult::LOADED;
                BOOST_CHECK(OpenSetupWallet(input, output, "provider", rpc) == expected);
            }
            BOOST_CHECK_EQUAL(loads, scenario == 2 || scenario == 4 || scenario == 5 ? 1 : 0);
            BOOST_CHECK_EQUAL(directories, scenario == 0 ? 0 : 1);
            if (loads) BOOST_CHECK(output.str().find("autostart") != std::string::npos);
        }
    }
}

BOOST_AUTO_TEST_CASE(finite_profiles_do_not_authorize_maintenance)
{
    const auto ordinary = SetupSafetyProfile(false, 20000000);
    const auto conservative = SetupSafetyProfile(true, 20000000);
    BOOST_CHECK_EQUAL(ordinary.per_day, 1000000000);
    BOOST_CHECK_EQUAL(conservative.per_day, 200000000);
    const auto liquidity = SetupDefaultLiquidity(true);
    BOOST_CHECK(liquidity.find_value("paid_maintenance_approved").isFalse());
    BOOST_CHECK(liquidity.find_value("automatic_replenishment").isFalse());
    BOOST_CHECK_EQUAL(liquidity.find_value("target_admission_carriers").getInt<int>(), 3);
    BOOST_CHECK_EQUAL(SetupDefaultLiquidity(false).find_value("target_operational_carriers").getInt<int>(), 0);
    const auto safety = SetupDefaultSafety(20000000, true, false, false);
    BOOST_CHECK_EQUAL(safety.find_value("public_sponsored").find_value("maximum_network_fee_per_day_satoshis").getInt<int64_t>(), 0);
}
BOOST_AUTO_TEST_CASE(cli_proposals_support_continuous_operation_without_overwriting_saved_limits)
{
    const auto snapshot = Snapshot();
    const auto defaults = SetupCliDefaults(snapshot);
    BOOST_CHECK(defaults.enabled);
    BOOST_REQUIRE(defaults.autostart.has_value());
    BOOST_CHECK(*defaults.autostart);
    BOOST_CHECK_EQUAL(defaults.operation_mode, "automatic");
    BOOST_CHECK(defaults.liquidity.find_value("automatic_replenishment").isTrue());
    BOOST_CHECK(defaults.liquidity.find_value("paid_maintenance_approved").isTrue());
    BOOST_CHECK_EQUAL(defaults.pool.find_value("maximum_fee_satoshis").getInt<int64_t>(), 50000000);
    BOOST_CHECK_EQUAL(defaults.liquidity.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>(), 50000000);
    BOOST_CHECK(SetupMatches(snapshot, Snapshot())); // A proposal has no side effects.
    auto saved = snapshot;
    auto provider = saved.find_value("provider");
    provider.pushKV("settings_present", true);
    provider.pushKV("operation_mode", "manual");
    provider.pushKV("autostart", false);
    provider.pushKV("enabled", false);
    auto policy = defaults.policy;
    policy.pushKV("fee_rate_bps", 120);
    provider.pushKV("policy", policy);
    auto liquidity = SetupDefaultLiquidity(true);
    liquidity.pushKV("maximum_maintenance_fee_per_transaction_satoshis", 1234567);
    UniValue liquidity_status{UniValue::VOBJ};
    liquidity_status.pushKV("policy_configured", true);
    liquidity_status.pushKV("policy", liquidity);
    provider.pushKV("liquidity", liquidity_status);
    saved.pushKV("provider", provider);
    UniValue safety{UniValue::VOBJ};
    auto limits = defaults.safety;
    auto paid = limits.find_value("user_paid");
    paid.pushKV("maximum_network_fee_per_day_satoshis", int64_t{9007199254740993});
    limits.pushKV("user_paid", paid);
    safety.pushKV("policy", limits);
    saved.pushKV("safety", safety);
    const auto retained = SetupCliDefaults(saved);
    BOOST_CHECK(!retained.enabled && !*retained.autostart);
    BOOST_CHECK_EQUAL(retained.operation_mode, "manual");
    BOOST_CHECK(SetupMatches(retained.policy, policy));
    BOOST_CHECK(SetupMatches(retained.safety, limits));
    BOOST_CHECK(SetupMatches(retained.liquidity, liquidity));
    const auto plan = BuildSetupPlan(snapshot, defaults);
    BOOST_CHECK(plan[plan.size() - 2].params[0].find_value("autostart").isTrue());
    auto declined = defaults;
    declined.autostart = false;
    const auto without_autostart = BuildSetupPlan(snapshot, declined);
    BOOST_CHECK(without_autostart[without_autostart.size() - 2].params[0].find_value("autostart").isFalse());
}
BOOST_AUTO_TEST_CASE(capacity_presets_pair_reserves_and_keep_spending_explicit)
{
    for (bool user_paid : {true, false}) {
        for (int capacity : {1, 3, 6, 16}) {
            const auto profile = SetupLiquidityPreset(user_paid, capacity);
            BOOST_CHECK(profile.find_value("automatic_replenishment").isFalse());
            BOOST_CHECK(profile.find_value("paid_maintenance_approved").isFalse());
            BOOST_CHECK_EQUAL(profile.find_value("target_admission_dgb").getInt<int>(), 3);
            BOOST_CHECK_EQUAL(profile.find_value("target_operational_dgb").getInt<int>(), capacity);
            BOOST_CHECK_EQUAL(profile.find_value("target_admission_carriers").getInt<int>(), user_paid ? 3 : 0);
            BOOST_CHECK_EQUAL(profile.find_value("target_operational_carriers").getInt<int>(), user_paid ? capacity : 0);
            const auto per_transaction = profile.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>();
            BOOST_CHECK_GE(per_transaction, 50000000);
            BOOST_CHECK_EQUAL(profile.find_value("maximum_maintenance_fee_per_hour_satoshis").getInt<int64_t>(), 4 * per_transaction);
            BOOST_CHECK_EQUAL(profile.find_value("maximum_maintenance_fee_per_day_satoshis").getInt<int64_t>(), 20 * per_transaction);
            auto choices = Choices();
            UniValue models{UniValue::VARR};
            models.push_back(user_paid ? "user_paid" : "sponsored");
            choices.policy.pushKV("funding_models", models);
            choices.policy.pushKV("fee_rate_bps", user_paid ? 50 : 0);
            choices.safety = SetupDefaultSafety(20000000, user_paid, !user_paid, false);
            choices.liquidity = profile;
            for (const auto& names : {std::pair{"admission_dgb_slots", "target_admission_dgb"}, {"operational_dgb_slots", "target_operational_dgb"}, {"admission_carrier_slots", "target_admission_carriers"}, {"operational_carrier_slots", "target_operational_carriers"}})
                choices.pool.pushKV(names.first, profile.find_value(names.second));
            BOOST_CHECK_NO_THROW(CheckSetupChoices(choices));
        }
    }
    BOOST_CHECK_THROW(SetupLiquidityPreset(true, 0), std::invalid_argument);
    BOOST_CHECK_THROW(SetupLiquidityPreset(false, 17), std::invalid_argument);
    BOOST_CHECK(SetupMatches(SetupDefaultLiquidity(true), SetupLiquidityPreset(true, 1)));
}
BOOST_AUTO_TEST_CASE(cli_menus_retry_and_confirmation_never_approves_an_empty_answer)
{
    const std::vector<SetupMenuItem> items{{"automatic", "Automatic", "Processes requests without manual queue steps."}, {"manual", "Manual", "Requires explicit queue processing."}};
    std::ostringstream output;
    std::istringstream defaults{"?\nbad selection\n\n"};
    BOOST_CHECK_EQUAL(SetupSelect(defaults, output, "Processing", items, "automatic"), "automatic");
    BOOST_CHECK(output.str().find("earlier choices are retained") != std::string::npos);
    std::istringstream number{"2\n"};
    BOOST_CHECK_EQUAL(SetupSelect(number, output, "Processing", items, "automatic"), "manual");
    std::istringstream named{" AUTOMATIC \n"};
    BOOST_CHECK_EQUAL(SetupSelect(named, output, "Processing", items, "manual"), "automatic");
    std::istringstream blank{"\n"}, typo{"yess\nno\n"}, approve{"yes\n"}, eof;
    BOOST_CHECK(!SetupConfirm(blank, output, "Apply"));
    BOOST_CHECK(!SetupConfirm(typo, output, "Apply"));
    BOOST_CHECK(SetupConfirm(approve, output, "Apply"));
    BOOST_CHECK_THROW(SetupConfirm(eof, output, "Apply"), std::runtime_error);
    BOOST_CHECK_THROW(SetupSelect(eof, output, "Processing", items, "automatic"), std::runtime_error);
}
BOOST_AUTO_TEST_CASE(cli_legacy_model_requires_an_explicit_supported_selection)
{
    const std::vector<SetupMenuItem> items{{"user_paid", "User paid", "DD fee"}, {"sponsored", "Public sponsored", "No DD fee"}, {"both", "Both", "Separate budgets"}};
    std::ostringstream output;
    std::istringstream input{"\nrestricted\n?\n2\n"};
    BOOST_CHECK_EQUAL(SetupSelect(input, output, "Replace unsupported saved model", items, ""), "sponsored");
    BOOST_CHECK(output.str().find("explicit choice is required") != std::string::npos);
    BOOST_CHECK(output.str().find("[selected]") == std::string::npos);
    std::istringstream cancelled{"\n"};
    BOOST_CHECK_THROW(SetupSelect(cancelled, output, "Model", items, ""), std::runtime_error);
    BOOST_CHECK_THROW(SetupSelect(cancelled, output, "Model", items, "invalid"), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(recovery_protection_blocks_setup_before_a_pause_or_policy_write)
{
    for (const auto* code : {"PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED", "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED", "PAYMASTER_PROVIDER_CHECKPOINT_RETIRED", "PAYMASTER_PROVIDER_CHECKPOINT_INCOMPLETE_OPERATION"}) {
        auto snapshot = Snapshot();
        auto provider = snapshot.find_value("provider");
        UniValue errors{UniValue::VARR};
        errors.push_back("PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED");
        errors.push_back(code);
        provider.pushKV("readiness_errors", errors);
        snapshot.pushKV("provider", provider);
        BOOST_CHECK_EQUAL(SetupRecoveryIssue(provider), code);
        BOOST_CHECK_EXCEPTION(BuildSetupPlan(snapshot, Choices()), std::runtime_error,
            [&](const auto& error) { return std::string{error.what()}.find(code) == 0; });
        provider.pushKV("readiness_errors", UniValue{UniValue::VARR});
        provider.pushKV("last_service_error", code);
        BOOST_CHECK_EQUAL(SetupRecoveryIssue(provider), code);
    }
}

BOOST_AUTO_TEST_CASE(cli_backup_adoption_requires_review_and_never_retries_uncertain_execution)
{
    for (const auto& scenario : {"accept", "cancel", "cancel_stop", "stop_then_cancel", "stop_then_accept", "checkpoint", "bad_preview", "provider_changed", "wallet_changed", "restarted", "lost_reply", "wrong_receipt", "failed_readback"}) {
        BOOST_TEST_CONTEXT(scenario) {
            auto snapshot = Snapshot();
            auto provider = snapshot.find_value("provider");
            provider.pushKV("provider_id", std::string(64, 'a'));
            const std::string fault{scenario};
            const bool needs_stop = fault == "cancel_stop" || fault == "stop_then_cancel" || fault == "stop_then_accept";
            for (const auto* key : {"enabled", "running", "autostart"}) provider.pushKV(key, needs_stop);
            UniValue errors{UniValue::VARR};
            errors.push_back(fault == "checkpoint" ? "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED" : "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED");
            provider.pushKV("readiness_errors", errors);
            snapshot.pushKV("provider", provider);
            auto live = snapshot;
            UniValue preview{UniValue::VOBJ};
            preview.pushKV("provider_id", std::string(64, 'a'));
            preview.pushKV("plan_id", std::string(64, 'b'));
            preview.pushKV("executed", false);
            preview.pushKV("provider_stopped", true);
            preview.pushKV("pool_entries", 4);
            preview.pushKV("dgb_satoshis", 50000000);
            preview.pushKV("dd_cents", 400);
            preview.pushKV("network_fee_satoshis", 0);
            if (fault == "bad_preview") preview.pushKV("pool_entries", "invalid");
            if (fault == "provider_changed") preview.pushKV("provider_id", std::string(64, 'c'));
            int reads{0}, stops{0}, previews{0}, executions{0};
            const CliRpc rpc = [&](const std::string& method, const UniValue& params, const std::optional<std::string>& wallet) {
                BOOST_REQUIRE(wallet.has_value());
                BOOST_CHECK_EQUAL(*wallet, "provider");
                if (method == "getpaymasteroperatorinfo") {
                    ++reads;
                    if (fault == "wallet_changed" && reads == 2) live.pushKV("wallet_generation", "reloaded");
                    if (fault == "restarted" && reads == 2) {
                        auto p = live.find_value("provider"); p.pushKV("running", true); live.pushKV("provider", p);
                    }
                    if (fault == "failed_readback" && executions) throw std::runtime_error("lost status");
                    return live;
                }
                if (method == "stoppaymaster") {
                    ++stops;
                    BOOST_CHECK(params[0].find_value("persistent").isTrue());
                    BOOST_CHECK(params[0].find_value("pause_setup").isTrue());
                    auto p = live.find_value("provider");
                    for (const auto* key : {"enabled", "running", "autostart"}) p.pushKV(key, false);
                    live.pushKV("provider", p);
                    return p;
                }
                if (method != "adoptpaymasterbackup") throw std::runtime_error("Unexpected mutation: " + method);
                if (params.empty()) { ++previews; return preview; }
                ++executions;
                BOOST_CHECK(params[0].find_value("execute").isTrue());
                BOOST_CHECK(params[0].find_value("independent_checkpoint").isTrue());
                BOOST_CHECK_EQUAL(params[0].find_value("plan_id").get_str(), std::string(64, 'b'));
                auto p = live.find_value("provider"); p.pushKV("readiness_errors", UniValue{UniValue::VARR}); live.pushKV("provider", p);
                if (fault == "lost_reply") throw std::runtime_error("reply lost after commit");
                auto result = preview;
                result.pushKV("executed", true);
                if (fault == "wrong_receipt") result.pushKV("plan_id", std::string(64, 'c'));
                return result;
            };
            const bool cancelled = fault == "cancel" || fault == "cancel_stop" || fault == "stop_then_cancel";
            const bool accepted = fault == "accept" || fault == "stop_then_accept";
            std::istringstream input{fault == "stop_then_cancel" ? "yes\n\n" : cancelled ? "\n" : "yes\nyes\n"};
            std::ostringstream output;
            if (cancelled || accepted) BOOST_CHECK_EQUAL(RunBackupAdoption(input, output, "provider", snapshot, rpc), accepted);
            else BOOST_CHECK_THROW(RunBackupAdoption(input, output, "provider", snapshot, rpc), std::runtime_error);
            const bool sent = accepted || fault == "lost_reply" || fault == "wrong_receipt" || fault == "failed_readback";
            BOOST_CHECK_EQUAL(executions, sent ? 1 : 0);
            BOOST_CHECK_EQUAL(stops, fault == "stop_then_cancel" || fault == "stop_then_accept" ? 1 : 0);
            BOOST_CHECK_EQUAL(previews, fault == "checkpoint" || fault == "cancel_stop" ? 0 : 1);
            if (accepted) {
                BOOST_CHECK(output.str().find("0.50000000 DGB and 4.00 DD") != std::string::npos);
                BOOST_CHECK(live.find_value("provider").find_value("running").isFalse());
            }
        }
    }
}
BOOST_AUTO_TEST_CASE(cli_currency_and_percentage_inputs_are_exact_and_retry_invalid_values)
{
    const auto field = [](const std::string& key) -> SetupField {
        const auto& fields = SetupFields();
        return *std::find_if(fields.begin(), fields.end(), [&](const auto& item) { return item.key == key; });
    };
    std::ostringstream output;
    std::istringstream dd{"1.001\n0.99\n1,25\n"};
    BOOST_CHECK_EQUAL(SetupReadNumber(dd, output, field("min_amount_cents"), 100), 125);
    std::istringstream service_fee_cap{"0\n1.00\n"};
    BOOST_CHECK_EQUAL(SetupReadNumber(
                          service_fee_cap, output,
                          field("maximum_user_paid_service_fee_cents"), 0),
                      0);
    BOOST_CHECK_EQUAL(SetupReadNumber(
                          service_fee_cap, output,
                          field("maximum_user_paid_service_fee_cents"), 0),
                      100);
    std::istringstream fee{"0.55\n0.60\n"};
    BOOST_CHECK_EQUAL(SetupReadNumber(fee, output, field("fee_rate_bps"), 50), 60);
    std::istringstream dgb{"1e2\n1,000.00\n-1\n0.000000001\n0.00000001\n"};
    BOOST_CHECK_EQUAL(SetupReadNumber(dgb, output, field("maximum_fee_satoshis"), 50000000), 1);
    std::istringstream exact{"90071992.54740993\n"};
    BOOST_CHECK_EQUAL(SetupReadNumber(exact, output, field("maximum_fee_satoshis"), 50000000), int64_t{9007199254740993});
    BOOST_CHECK_EQUAL(SetupFormatNumber(9007199254740993, 8), "90071992.54740993");
    std::istringstream ttl{"61\n0\n60\n"};
    BOOST_CHECK_EQUAL(SetupReadNumber(ttl, output, field("quote_ttl"), 60), 60);
    std::istringstream slots{"17\n2\n3\n"};
    BOOST_CHECK_EQUAL(SetupReadNumber(slots, output, field("target_admission_dgb"), 3), 3);
    BOOST_CHECK(output.str().find("Please try again") != std::string::npos);
}
BOOST_AUTO_TEST_CASE(reviewed_offer_remains_bound_through_setup_pause_and_retry)
{
    auto snapshot = Snapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("settings_present", true);
    provider.pushKV("provider_id", std::string(64, 'a'));
    auto previous = SetupDefaultPolicy();
    previous.pushKV("fee_rate_bps", 75);
    provider.pushKV("policy", previous);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK_THROW(BuildSetupPlan(snapshot, Choices()), std::runtime_error);
    for (const auto& malformed : {std::string(64, '0'), std::string(64, 'x'), std::string(63, 'a')}) {
        previous.pushKV("policy_hash", malformed);
        BOOST_CHECK(!ReviewedProviderPolicyHash(previous));
    }

    previous.pushKV("policy_hash", std::string(64, 'b'));
    provider.pushKV("policy", previous);
    snapshot.pushKV("provider", provider);
    SetupWorkflow workflow{snapshot, Choices()};
    auto changed = snapshot;
    previous.pushKV("policy_hash", std::string(64, 'c'));
    previous.pushKV("fee_rate_bps", 90);
    provider.pushKV("policy", previous);
    changed.pushKV("provider", provider);
    const auto stale = [](const std::runtime_error& error) {
        return std::string{error.what()} == "PAYMASTER_PROVIDER_POLICY_CHANGED";
    };
    BOOST_CHECK_EXCEPTION(workflow.Observe(changed), std::runtime_error, stale);
    workflow.Observe(snapshot);
    const auto pause = workflow.Next().call;
    BOOST_REQUIRE_EQUAL(pause.method, "stoppaymaster");
    workflow.AcceptReply(SaveWorkflowStep(pause, snapshot));
    BOOST_CHECK_EXCEPTION(workflow.Observe(changed), std::runtime_error, stale);
    workflow.Observe(snapshot);
    const auto write = workflow.Next().call;
    BOOST_REQUIRE_EQUAL(write.method, "setpaymasterpolicy");
    BOOST_REQUIRE_EQUAL(write.params.size(), 2U);
    BOOST_CHECK_EQUAL(write.params[1].get_str(), std::string(64, 'b'));
    workflow.Retry();
    BOOST_CHECK_EXCEPTION(workflow.Observe(changed), std::runtime_error, stale);
    // A lost successful reply must be reconciled despite the new hash.
    SaveWorkflowStep(write, snapshot);
    workflow.Observe(snapshot);
    const auto safety = workflow.Next().call;
    BOOST_REQUIRE_EQUAL(safety.method, "setpaymastersafetypolicy");
    workflow.AcceptReply(SaveWorkflowStep(safety, snapshot));
    auto latest = snapshot.find_value("provider");
    auto estimated = latest.find_value("policy");
    estimated.pushKV("policy_hash", std::string(64, 'e'));
    estimated.pushKV("estimate_network_fee", true);
    latest.pushKV("policy", estimated);
    snapshot.pushKV("provider", latest);
    BOOST_CHECK_THROW(workflow.Observe(snapshot), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(merchant_offers_require_rpc_before_guided_setup_can_pause_or_change_them)
{
    const auto requires_rpc = [](const std::runtime_error& error) {
        return std::string{error.what()} == "PAYMASTER_MERCHANT_SETUP_REQUIRES_RPC";
    };
    for (bool voucher : {true, false}) {
        auto snapshot = Snapshot();
        auto provider = snapshot.find_value("provider");
        provider.pushKV("settings_present", true);
        provider.pushKV("operation_mode", "automatic");
        provider.pushKV("running", true);
        auto policy = SetupDefaultPolicy();
        UniValue models{UniValue::VARR};
        models.push_back(voucher ? "sponsored" : "user_paid");
        policy.pushKV("funding_models", models);
        policy.pushKV("sponsorship_scope", voucher ? "merchant_voucher" : "merchant_discount");
        if (voucher) policy.pushKV("fee_rate_bps", 0);
        provider.pushKV("policy", policy);
        snapshot.pushKV("provider", provider);
        const auto defaults = SetupCliDefaults(snapshot);
        BOOST_CHECK(IsMerchantProviderPolicy(defaults.policy));
        BOOST_CHECK_EQUAL(UsesRestrictedSponsorshipBudget(defaults.policy), voucher);
        const auto& active = defaults.safety.find_value(voucher ? "restricted_sponsored" : "user_paid");
        BOOST_CHECK_GT(active.find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>(), 0);
        BOOST_CHECK_EQUAL(defaults.safety.find_value("public_sponsored").find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>(), 0);
        BOOST_CHECK_EXCEPTION(CheckSetupChoices(defaults), std::runtime_error, requires_rpc);
        BOOST_CHECK_EXCEPTION(BuildSetupPlan(snapshot, Choices()), std::runtime_error, requires_rpc);
        SetupWorkflow reviewed{Snapshot(), Choices()};
        BOOST_CHECK_EXCEPTION(reviewed.Observe(snapshot), std::runtime_error, requires_rpc);
    }
}

BOOST_AUTO_TEST_CASE(restricted_setup_is_disabled_before_any_mutation)
{
    auto snapshot = Snapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("settings_present", true);
    provider.pushKV("running", true);
    snapshot.pushKV("provider", provider);
    auto choices = Choices();
    choices.policy.pushKV("sponsorship_scope", "restricted");
    const auto restricted_error = [](const std::runtime_error& error) {
        return std::string{error.what()} == "PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED";
    };
    // Reject before a plan can pause the existing provider or change budgets.
    BOOST_CHECK_EXCEPTION(BuildSetupPlan(snapshot, choices), std::runtime_error, restricted_error);
    UniValue models{UniValue::VARR};
    models.push_back("sponsored");
    choices.policy.pushKV("funding_models", models);
    BOOST_CHECK_EXCEPTION(BuildSetupPlan(snapshot, choices), std::runtime_error, restricted_error);
    choices.policy.pushKV("fee_rate_bps", 0);
    choices.safety = SetupDefaultSafety(20000000, false, true, true);
    choices.liquidity = SetupDefaultLiquidity(false);
    choices.pool.pushKV("admission_carrier_slots", 0);
    choices.pool.pushKV("operational_carrier_slots", 0);
    BOOST_CHECK_EXCEPTION(BuildSetupPlan(snapshot, choices), std::runtime_error, restricted_error);
    models.push_back("user_paid");
    choices.policy.pushKV("funding_models", models);
    BOOST_CHECK_EXCEPTION(BuildSetupPlan(snapshot, choices), std::runtime_error, restricted_error);
    choices.policy.pushKV("sponsorship_scope", "public");
    choices.policy.pushKV("fee_rate_bps", 50);
    choices.safety = SetupDefaultSafety(20000000, true, true, false);
    choices.liquidity = SetupDefaultLiquidity(true);
    choices.pool.pushKV("admission_carrier_slots", 3);
    choices.pool.pushKV("operational_carrier_slots", 1);
    BOOST_CHECK_NO_THROW(BuildSetupPlan(snapshot, choices));
}
BOOST_AUTO_TEST_CASE(setup_checks_core_policy_budgets_and_pool_before_writes)
{
    const auto good = Choices();
    const auto rejects = [&](const SetupChoices& choices, const std::string& expected) {
        BOOST_CHECK_EXCEPTION(BuildSetupPlan(Snapshot(), choices), std::runtime_error,
            [&](const std::runtime_error& error) { return std::string{error.what()} == expected; });
    };
    auto bad = good;
    bad.policy.pushKV("fee_rate_bps", 55);
    rejects(bad, "PAYMASTER_INVALID_RATE");
    bad = good;
    bad.policy.pushKV("max_amount_cents", 99);
    rejects(bad, "PAYMASTER_INVALID_PAYMENT_RANGE");
    bad = good;
    bad.policy.pushKV("quote_ttl", 61);
    rejects(bad, "PAYMASTER_INVALID_QUOTE_TTL");
    bad = good;
    bad.policy.pushKV("maximum_user_paid_service_fee_cents", -1);
    rejects(bad, "PAYMASTER_INVALID_SERVICE_FEE_CAP");
    bad = good;
    bad.safety = SetupDefaultSafety(30000000, true, true, false);
    auto paid = good.safety.find_value("user_paid");
    bad.safety.pushKV("user_paid", paid);
    rejects(bad, "PAYMASTER_INVALID_SAFETY_LIMITS"); // Inactive class exceeds the offer.
    bad = good;
    bad.safety.pushKV("maximum_active_quotes_per_recipient", 17);
    rejects(bad, "PAYMASTER_INVALID_SAFETY_QUOTE_LIMITS");
    bad = good;
    bad.liquidity.pushKV("paid_maintenance_approved", true);
    bad.liquidity.pushKV("maximum_maintenance_fee_per_hour_satoshis", 1);
    rejects(bad, "PAYMASTER_INVALID_LIQUIDITY_POLICY");
    bad = good;
    bad.pool.pushKV("maximum_fee_satoshis", MAX_MONEY / 2 + 1);
    rejects(bad, "PAYMASTER_POOL_INVALID_FEE_LIMIT");
    bad.pool.pushKV("maximum_fee_satoshis", MAX_MONEY / 2);
    BOOST_CHECK_NO_THROW(CheckSetupChoices(bad));
    bad = good;
    bad.pool.pushKV("operational_dgb_slots", 17);
    rejects(bad, "PAYMASTER_INVALID_POOL_TARGET");
    for (const auto* field : {"admission_dgb_slots", "operational_dgb_slots", "admission_carrier_slots", "operational_carrier_slots"}) {
        for (const int count : {-1, 17}) {
            bad = good;
            bad.pool.pushKV(field, count);
            rejects(bad, "PAYMASTER_INVALID_POOL_TARGET");
        }
    }
    bad = good;
    UniValue sponsored{UniValue::VARR}; sponsored.push_back("sponsored");
    bad.policy.pushKV("funding_models", sponsored);
    bad.policy.pushKV("fee_rate_bps", 0);
    bad.safety = SetupDefaultSafety(20000000, false, true, false);
    rejects(bad, "PAYMASTER_SPONSORED_POOL_HAS_CARRIERS");
    bad.pool.pushKV("admission_carrier_slots", 0);
    bad.pool.pushKV("operational_carrier_slots", 0);
    // The plan always saves these liquidity targets; the Core setter refuses
    // carriers for a sponsored-only offer, so setup refuses them before any write.
    rejects(bad, "PAYMASTER_SPONSORED_POOL_HAS_CARRIERS");
    bad.liquidity.pushKV("target_admission_carriers", 0);
    bad.liquidity.pushKV("target_operational_carriers", 0);
    BOOST_CHECK_NO_THROW(CheckSetupChoices(bad));
    bad = good;
    bad.display_name = "invalid/name";
    rejects(bad, "PAYMASTER_INVALID_DISPLAY_NAME");
    bad.display_name.clear();
    BOOST_CHECK_NO_THROW(BuildSetupPlan(Snapshot(), bad));
    const auto& fields = SetupFields();
    const auto field = std::find_if(fields.begin(), fields.end(), [](const auto& item) { return item.key == "maximum_network_fee_per_day_satoshis"; });
    std::istringstream maximum{SetupFormatNumber(MAX_MONEY, 8) + "\n"};
    std::ostringstream output;
    BOOST_CHECK_EQUAL(SetupReadNumber(maximum, output, *field, 0), MAX_MONEY);
}
BOOST_AUTO_TEST_CASE(plan_stops_before_changes_and_preserves_saved_autostart)
{
    auto snapshot = Snapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("settings_present", true);
    provider.pushKV("enabled", true);
    provider.pushKV("autostart", true);
    provider.pushKV("provider_id", "existing");
    snapshot.pushKV("provider", provider);
    const auto plan = BuildSetupPlan(snapshot, Choices());
    BOOST_CHECK_EQUAL(plan.front().method, "stoppaymaster");
    BOOST_CHECK(plan.front().params[0].find_value("persistent").isTrue());
    BOOST_CHECK(plan.front().params[0].find_value("pause_setup").isTrue());
    BOOST_CHECK_EQUAL(plan.back().method, "setpaymasterenabled");
    BOOST_CHECK(plan[plan.size() - 2].params[0].find_value("autostart").isTrue());
    for (const auto& step : plan)
        BOOST_CHECK(step.method != "createpaymasteridentity" && step.method != "startpaymaster");
    const auto fresh = BuildSetupPlan(Snapshot(), Choices());
    BOOST_CHECK(fresh[fresh.size() - 2].params[0].find_value("autostart").isFalse());
}
BOOST_AUTO_TEST_CASE(reload_and_incomplete_state_fail_before_writes)
{
    const auto initial = Snapshot();
    auto changed = initial;
    changed.pushKV("wallet_generation", "reloaded");
    BOOST_CHECK_THROW(CheckSetupContext(initial, changed), std::runtime_error);
    changed = initial;
    changed.pushKV("network", "main");
    BOOST_CHECK_THROW(CheckSetupContext(initial, changed), std::runtime_error);
    changed = initial;
    changed.pushKV("provider", UniValue{UniValue::VOBJ});
    BOOST_CHECK_THROW(BuildSetupPlan(changed, Choices()), std::runtime_error);
    changed = initial;
    changed.pushKV("schema_version", 2);
    BOOST_CHECK_THROW(BuildSetupPlan(changed, Choices()), std::runtime_error);
}
BOOST_AUTO_TEST_CASE(safety_bridge_does_not_forward_readonly_metadata)
{
    auto prior = SetupDefaultSafety(20000000, true, false, false);
    prior.pushKV("updated_at", 123);
    const auto target = SetupDefaultSafety(10000000, false, true, false);
    const auto bridge = SetupSafetyBridge(prior, target, 20000000, 10000000);
    BOOST_CHECK(bridge.find_value("updated_at").isNull());
    BOOST_CHECK_EQUAL(bridge.find_value("user_paid").find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>(), 10000000);
    BOOST_CHECK_EQUAL(bridge.find_value("public_sponsored").find_value("maximum_network_fee_per_transaction_satoshis").getInt<int64_t>(), 10000000);
    BOOST_CHECK_EQUAL(bridge.find_value("restricted_sponsored").find_value("maximum_network_fee_per_day_satoshis").getInt<int64_t>(), 0);
}
BOOST_AUTO_TEST_CASE(exact_replies_and_separate_reachability)
{
    const auto plan = BuildSetupPlan(Snapshot(), Choices());
    BOOST_CHECK_EQUAL(plan.front().method, "createpaymasteridentity");
    UniValue forged{UniValue::VOBJ};
    forged.pushKV("display_name", "Provider");
    BOOST_CHECK_THROW(CheckSetupReply(plan.front(), forged), std::runtime_error);
    forged.pushKV("provider_id", std::string(64, 'a'));
    forged.pushKV("identity_key", std::string(64, 'b'));
    forged.pushKV("created_at", 1);
    BOOST_CHECK_NO_THROW(CheckSetupReply(plan.front(), forged));
    forged.pushKV("display_name", "Other");
    BOOST_CHECK_THROW(CheckSetupReply(plan.front(), forged), std::runtime_error);
    const auto diagnostics = OperatorDiagnostics(Snapshot().find_value("provider"), 0, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("code").get_str(), "PAYMASTER_LOCAL_READY");
    BOOST_CHECK_EQUAL(diagnostics[1].find_value("state").get_str(), "unknown");
    BOOST_CHECK_EQUAL(diagnostics[1].find_value("action").get_str(), "check_external");
}
BOOST_AUTO_TEST_CASE(budget_remaining_clamps_without_overflow)
{
    BOOST_CHECK_EQUAL(OperatorRemaining(100, 20, 30), 50);
    BOOST_CHECK_EQUAL(OperatorRemaining(100, 120, 30), 0);
    BOOST_CHECK_EQUAL(OperatorRemaining(INT64_MAX, INT64_MAX, INT64_MAX), 0);
    BOOST_CHECK_THROW(OperatorRemaining(1, -1, 0), std::runtime_error);
    BOOST_CHECK_EQUAL(OperatorAmount(123456789), "1.23456789");
}
BOOST_AUTO_TEST_CASE(saved_state_is_checked_after_rpc_success)
{
    const auto choices = Choices();
    const auto plan = BuildSetupPlan(Snapshot(), choices);
    const auto policy_step = plan[1];
    auto snapshot = Snapshot();
    BOOST_CHECK_THROW(CheckSetupSaved(policy_step, snapshot), std::runtime_error);
    auto provider = snapshot.find_value("provider");
    auto policy = choices.policy;
    provider.pushKV("policy", policy);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK_THROW(CheckSetupSaved(policy_step, snapshot), std::runtime_error);
    policy.pushKV("policy_hash", std::string(64, 'd'));
    provider.pushKV("policy", policy);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK_NO_THROW(CheckSetupSaved(policy_step, snapshot));
    policy.pushKV("fee_rate_bps", 75);
    provider.pushKV("policy", policy);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK_THROW(CheckSetupSaved(policy_step, snapshot), std::runtime_error);
}
BOOST_AUTO_TEST_CASE(unknown_errors_and_disabled_index_are_not_waiting_success)
{
    auto provider = Snapshot().find_value("provider");
    UniValue errors{UniValue::VARR};
    errors.push_back("PAYMASTER_REQUIRES_TXINDEX");
    errors.push_back("FUTURE_DIAGNOSTIC");
    provider.pushKV("readiness_errors", errors);
    const auto diagnostics = OperatorDiagnostics(provider, 140, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "configure_node");
    BOOST_CHECK_EQUAL(diagnostics[1].find_value("state").get_str(), "error");
    BOOST_CHECK_EQUAL(diagnostics[1].find_value("code").get_str(), "FUTURE_DIAGNOSTIC");
    BOOST_CHECK_EQUAL(diagnostics[2].find_value("action").get_str(), "review_unlock");
}
BOOST_AUTO_TEST_CASE(operator_distinguishes_capacity_wait_from_errors)
{
    auto provider = Snapshot().find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("service_state", "waiting_for_liquidity_confirmation");
    provider.pushKV("last_service_error", "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING");
    UniValue errors{UniValue::VARR};
    errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    provider.pushKV("readiness_errors", errors);
    auto diagnostics = OperatorDiagnostics(provider, 0, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("state").get_str(), "waiting");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "wait");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("severity").get_str(), "info");

    // A known wait must not mask unrelated errors or grant readiness.
    errors.push_back("PAYMASTER_INVALID_MAINTENANCE_LEDGER");
    provider.pushKV("readiness_errors", errors);
    diagnostics = OperatorDiagnostics(provider, 0, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");
    errors = UniValue{UniValue::VARR};
    errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    provider.pushKV("readiness_errors", errors);
    provider.pushKV("service_state", "error");
    diagnostics = OperatorDiagnostics(provider, 0, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");
    provider.pushKV("service_state", "waiting_for_liquidity_confirmation");
    provider.pushKV("running", false);
    diagnostics = OperatorDiagnostics(provider, 0, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");
    provider.pushKV("running", true);
    provider.pushKV("last_service_error", "PAYMASTER_FUTURE_CONFIRMATION_ERROR");
    diagnostics = OperatorDiagnostics(provider, 0, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");

    for (const auto* reason : {"PAYMASTER_MAINTENANCE_APPROVAL_REQUIRED", "PAYMASTER_MAINTENANCE_LIMIT_EXHAUSTED"}) {
        provider.pushKV("readiness_errors", UniValue{UniValue::VARR});
        provider.pushKV("last_service_error", reason);
        provider.pushKV("service_state", "waiting_for_maintenance_approval");
        diagnostics = OperatorDiagnostics(provider, 0, 100);
        BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "review_budget");
    }
    provider.pushKV("service_state", "replenishing_liquidity");
    provider.pushKV("last_service_error", "PAYMASTER_MAINTENANCE_FEE_EXCEEDED");
    diagnostics = OperatorDiagnostics(provider, 0, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("state").get_str(), "action_required");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "review_liquidity");
    provider.pushKV("last_service_error", "PAYMASTER_MAINTENANCE_FEE_CHANGED");
    diagnostics = OperatorDiagnostics(provider, 0, 100);
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");
    for (const auto* reason : {"PAYMASTER_POOL_WAITING_DGB", "PAYMASTER_POOL_WAITING_FUNDS"}) {
        provider.pushKV("last_service_error", reason);
        diagnostics = OperatorDiagnostics(provider, 0, 100);
        BOOST_CHECK_EQUAL(diagnostics[0].find_value("state").get_str(), "action_required");
        BOOST_CHECK_EQUAL(diagnostics[0].find_value("area").get_str(), "liquidity");
        BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "review_liquidity");
        // Missing capital is actionable, but must never hide a genuine fault.
        provider.pushKV("service_state", "error");
        diagnostics = OperatorDiagnostics(provider, 0, 100);
        BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");
        provider.pushKV("service_state", "replenishing_liquidity");
    }
}
BOOST_AUTO_TEST_CASE(operator_work_transitions_preserve_real_errors)
{
    auto provider = Snapshot().find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("ready", true);
    provider.pushKV("service_state", "active");
    UniValue activity{UniValue::VOBJ}, pool{UniValue::VOBJ}, liquidity{UniValue::VOBJ};
    for (const auto* key : {"active_payments", "capacity_requests", "reserved_outputs", "pending_confirmations"}) activity.pushKV(key, 0);
    // Historical committed outputs must not keep a completed payment active.
    pool.pushKV("reserved", 12);
    for (const auto* asset : {"admission_dgb", "operational_dgb", "admission_carriers", "operational_carriers"}) {
        UniValue slots{UniValue::VOBJ};
        slots.pushKV("missing", 0);
        liquidity.pushKV(asset, slots);
    }
    provider.pushKV("liquidity", liquidity);
    const auto observe = [&] {
        pool.pushKV("activity", activity);
        provider.pushKV("pool", pool);
        return OperatorDiagnostics(provider, 0, 100);
    };
    auto diagnostics = observe();
    BOOST_CHECK_EQUAL(OperatorWorkPhase(provider), "idle");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("state").get_str(), "ready");
    // Local readiness alone must not disguise a scheduler admission pause.
    provider.pushKV("service_state", "drain_only");
    provider.pushKV("last_service_error", "");
    diagnostics = observe();
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("code").get_str(), "PAYMASTER_PROVIDER_DRAIN_ONLY");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "wait");
    provider.pushKV("last_service_error", "PAYMASTER_SAFETY_LIMIT_EXHAUSTED");
    diagnostics = observe();
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "review_budget");
    provider.pushKV("last_service_error", "PAYMASTER_UNKNOWN_FAILURE");
    diagnostics = observe();
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");
    provider.pushKV("service_state", "active");
    provider.pushKV("last_service_error", "");
    activity.pushKV("capacity_requests", 1);
    diagnostics = observe();
    BOOST_CHECK_EQUAL(OperatorWorkPhase(provider), "capacity");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("area").get_str(), "payments");
    activity.pushKV("capacity_requests", 0);
    activity.pushKV("active_payments", 1);
    activity.pushKV("reserved_outputs", 2);
    diagnostics = observe();
    BOOST_CHECK_EQUAL(OperatorWorkPhase(provider), "payment");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "wait");
    liquidity.pushKV("maintenance_state", "ready");
    liquidity.pushKV("policy", SetupDefaultLiquidity(true));
    for (const auto* field : {"maintenance_fee_reserved_satoshis", "maintenance_fee_spent_last_hour_satoshis", "maintenance_fee_spent_last_day_satoshis"}) liquidity.pushKV(field, 0);
    provider.pushKV("liquidity", liquidity);
    auto snapshot = Snapshot();
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("diagnostics", diagnostics);
    const auto summary = OperatorSummary(snapshot);
    BOOST_CHECK(summary.find("Payment work: payment") != std::string::npos);
    BOOST_CHECK(summary.find("Next action: Wait for the current payment") != std::string::npos);
    provider.pushKV("service_state", "drain_only");
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("diagnostics", observe());
    BOOST_CHECK(OperatorSummary(snapshot).find("New requests are paused; Core automatically rechecks readiness within the saved limits") != std::string::npos);
    provider.pushKV("service_state", "active");
    provider.pushKV("ready", false);
    UniValue errors{UniValue::VARR};
    errors.push_back("PAYMASTER_OPERATIONAL_SLOT_MISSING");
    provider.pushKV("readiness_errors", errors);
    diagnostics = observe();
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("area").get_str(), "payments");
    auto missing = liquidity.find_value("operational_dgb");
    missing.pushKV("missing", 1);
    liquidity.pushKV("operational_dgb", missing);
    provider.pushKV("liquidity", liquidity);
    diagnostics = observe();
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "review_liquidity");
    errors.push_back("PAYMASTER_SUBMIT_BINDING_MISMATCH");
    provider.pushKV("readiness_errors", errors);
    diagnostics = observe();
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");
    provider.pushKV("readiness_errors", UniValue{UniValue::VARR});
    activity.pushKV("active_payments", 0);
    activity.pushKV("reserved_outputs", 0);
    activity.pushKV("pending_confirmations", 2);
    provider.pushKV("last_service_error", "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING");
    diagnostics = observe();
    BOOST_CHECK_EQUAL(OperatorWorkPhase(provider), "confirmation");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("area").get_str(), "liquidity");
    activity.pushKV("pending_confirmations", 0);
    provider.pushKV("ready", true);
    diagnostics = observe();
    BOOST_CHECK_EQUAL(OperatorWorkPhase(provider), "idle");
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("state").get_str(), "ready");
    // Even a known pending reason must not excuse a faulted scheduler.
    provider.pushKV("service_state", "error");
    diagnostics = observe();
    BOOST_CHECK_EQUAL(diagnostics[0].find_value("action").get_str(), "inspect_error");
}

BOOST_AUTO_TEST_CASE(operator_sync_wait_and_activity_validation)
{
    auto provider = Snapshot().find_value("provider");
    provider.pushKV("running", true);
    provider.pushKV("service_state", "waiting_for_readiness");
    for (const auto* code : {"PAYMASTER_PROVIDER_SYNCING", "PAYMASTER_TXINDEX_NOT_READY", "PAYMASTER_HISTORY_SCAN_PENDING"}) {
        provider.pushKV("last_service_error", code);
        const auto diagnostics = OperatorDiagnostics(provider, 0, 100);
        BOOST_CHECK_EQUAL(diagnostics[0].find_value("area").get_str(), "node");
        BOOST_CHECK_EQUAL(diagnostics[0].find_value("state").get_str(), "waiting");
    }
    provider.pushKV("service_state", "error");
    BOOST_CHECK_EQUAL(OperatorDiagnostics(provider, 0, 100)[0].find_value("action").get_str(), "inspect_error");
    UniValue activity{UniValue::VOBJ}, pool{UniValue::VOBJ};
    for (const auto* key : {"active_payments", "capacity_requests", "reserved_outputs", "pending_confirmations"}) activity.pushKV(key, 0);
    for (const auto& invalid : {UniValue{-1}, UniValue{true}, UniValue{"unknown"}, UniValue{}}) {
        activity.pushKV("active_payments", invalid);
        pool.pushKV("activity", activity);
        provider.pushKV("pool", pool);
        BOOST_CHECK_THROW(OperatorWorkPhase(provider), std::runtime_error);
    }
}

BOOST_AUTO_TEST_CASE(capacity_selection_retains_approvals_and_requires_no_mutation)
{
    auto current = SetupLiquidityPreset(true, 2);
    current.pushKV("maximum_maintenance_fee_per_transaction_satoshis", 12345678);
    current.pushKV("automatic_replenishment", true);
    for (const bool paid : {false, true}) {
        for (const bool approved : {false, true}) {
            current.pushKV("paid_maintenance_approved", approved);
            const auto before = current.write();
            std::ostringstream output;
            std::istringstream keep{"\n"};
            BOOST_CHECK_EQUAL(SetupSelectLiquidity(keep, output, current, paid).write(), before);
            for (const auto& preset : {std::pair{"small", 1}, {"standard", 3}, {"large", 6}}) {
                std::istringstream input{std::string{preset.first} + "\n"};
                const auto selected = SetupSelectLiquidity(input, output, current, paid);
                BOOST_CHECK_EQUAL(selected.find_value("target_operational_dgb").getInt<int>(), preset.second);
                BOOST_CHECK_EQUAL(selected.find_value("target_operational_carriers").getInt<int>(), paid ? preset.second : 0);
                BOOST_CHECK_EQUAL(selected.find_value("target_admission_dgb").getInt<int>(), 3);
                BOOST_CHECK_EQUAL(selected.find_value("target_admission_carriers").getInt<int>(), paid ? 3 : 0);
                BOOST_CHECK(selected.find_value("automatic_replenishment").isTrue());
                BOOST_CHECK_EQUAL(selected.find_value("paid_maintenance_approved").get_bool(), approved);
                BOOST_CHECK_EQUAL(current.write(), before);
            }
            BOOST_CHECK(output.str().find("does not release") != std::string::npos);
        }
    }
}

BOOST_AUTO_TEST_CASE(funding_diagnostics_distinguish_capital_fees_and_confirmation)
{
    UniValue dd, dgb;
    BOOST_REQUIRE(dd.read(R"({"asset":"dd_carrier","state":"pending_creation","error":"PAYMASTER_POOL_WAITING_FUNDS",
        "required_output_cents":600,"confirmed_available_cents":100,"capital_shortfall_cents":500,"pending_cents":500,
        "confirmed_available_satoshis":5000000,"maximum_fee_satoshis":75000000})"));
    BOOST_REQUIRE(dgb.read(R"({"asset":"dgb","state":"pending_creation","error":"PAYMASTER_POOL_WAITING_DGB",
        "required_output_satoshis":180000000,"confirmed_available_satoshis":5000000,"capital_shortfall_satoshis":175000000,
        "available_including_unconfirmed_satoshis":6000000,"maximum_fee_satoshis":75000000})"));
    UniValue records{UniValue::VARR}; records.push_back(dd); records.push_back(dgb);
    const auto before = records.write();
    const auto text = DescribeSetupFunding(records, true);
    for (const auto* expected : {"Required capital: 6.00 DD", "confirmed available: 1.00 DD", "missing capital: 5.00 DD",
             "Awaiting confirmation: 5.00 DD", "Incoming funds may cover", "0.05000000 DGB", "missing capital: 1.75000000 DGB",
             "Receive the missing capital", "0.75000000 DGB (not an estimate)", "exclude protected reserves", "shared across pending steps", "On Regtest"}) {
        BOOST_CHECK_MESSAGE(text.find(expected) != std::string::npos, expected);
    }
    BOOST_CHECK_EQUAL(records.write(), before);
    BOOST_CHECK(DescribeSetupFunding(records, false).find("On Regtest") == std::string::npos);
    // Funding arriving since the last recorded attempt removes the capital gap,
    // but does not establish input eligibility, fee sufficiency or readiness.
    dd.pushKV("confirmed_available_cents", 600);
    dd.pushKV("capital_shortfall_cents", 0);
    records = UniValue{UniValue::VARR}; records.push_back(dd);
    BOOST_CHECK(DescribeSetupFunding(records, false).find("Capital is covered; Core still checks") != std::string::npos);
    for (const auto* state : {"complete", "cancelled", "pending_confirmation", "conflict"}) {
        dd.pushKV("state", state);
        dd.pushKV("confirmations", 0);
        dd.pushKV("required_confirmations", 1);
        records = UniValue{UniValue::VARR}; records.push_back(dd);
        const auto status = DescribeSetupFunding(records, false);
        BOOST_CHECK(status.find("Required capital") == std::string::npos);
        if (std::string{state} == "pending_confirmation") BOOST_CHECK(status.find("(0/1)") != std::string::npos);
    }
    dd.pushKV("state", "pending_creation");
    for (const auto* invalid : {"null", "-1", "2.5", "\"600\"", "9223372036854775808"}) {
        UniValue value; BOOST_REQUIRE(value.read(invalid));
        dd.pushKV("confirmed_available_cents", value);
        records = UniValue{UniValue::VARR}; records.push_back(dd);
        const auto unknown = DescribeSetupFunding(records, false);
        BOOST_CHECK(unknown.find("amounts are unavailable") != std::string::npos);
        BOOST_CHECK(unknown.find("Capital is covered") == std::string::npos);
    }
    BOOST_CHECK(DescribeSetupFunding(UniValue{}, false).find("does not mean zero") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(setup_waits_for_funding_confirmations_and_actual_start)
{
    auto snapshot = Snapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("enabled", true);
    provider.pushKV("service_state", "waiting_for_readiness");
    UniValue work{UniValue::VARR}, step{UniValue::VOBJ};
    step.pushKV("state", "pending_creation");
    step.pushKV("error", "PAYMASTER_POOL_WAITING_FUNDS: insufficient DD");
    work.push_back(step);
    provider.pushKV("active_operations", work);
    snapshot.pushKV("provider", provider);
    snapshot.pushKV("diagnostics", UniValue{UniValue::VARR});
    auto progress = InspectSetupProgress(snapshot, true);
    BOOST_CHECK(!progress.complete && !progress.blocked);
    BOOST_CHECK(progress.message.find("incoming") != std::string::npos);
    // Old journal lock/disable reasons can outlive an explicit unlock/enable
    // until Core's next pass. They must not terminate the funding monitor.
    for (const auto* stale : {"PAYMASTER_WALLET_LOCKED", "PAYMASTER_PROVIDER_DISABLED"}) {
        step.pushKV("error", stale);
        work = UniValue{UniValue::VARR};
        work.push_back(step);
        provider.pushKV("active_operations", work);
        snapshot.pushKV("provider", provider);
        progress = InspectSetupProgress(snapshot, true);
        BOOST_CHECK(!progress.complete && !progress.blocked && !progress.needs_unlock);
    }
    provider.pushKV("enabled", false);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK(InspectSetupProgress(snapshot, true).blocked);
    provider.pushKV("enabled", true);
    step.pushKV("state", "pending_confirmation");
    step.pushKV("error", "");
    step.pushKV("confirmations", 0);
    step.pushKV("required_confirmations", 1);
    work = UniValue{UniValue::VARR}; work.push_back(step);
    provider.pushKV("active_operations", work);
    snapshot.pushKV("provider", provider);
    progress = InspectSetupProgress(snapshot, true);
    BOOST_CHECK(!progress.complete && !progress.blocked);
    BOOST_CHECK(progress.message.find("0/1") != std::string::npos);
    step.pushKV("required_confirmations", 0);
    work = UniValue{UniValue::VARR};
    work.push_back(step);
    provider.pushKV("active_operations", work);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK_THROW(InspectSetupProgress(snapshot, true), std::runtime_error);
    step.pushKV("required_confirmations", 1);
    step.pushKV("error", "PAYMASTER_POOL_FEE_LIMIT");
    work = UniValue{UniValue::VARR}; work.push_back(step);
    provider.pushKV("active_operations", work);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK(InspectSetupProgress(snapshot, true).blocked);
    provider.pushKV("active_operations", UniValue{UniValue::VARR});
    provider.pushKV("ready", true);
    provider.pushKV("pool_ready", true);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK(!InspectSetupProgress(snapshot, true).complete);
    BOOST_CHECK(InspectSetupProgress(snapshot, false).complete);
    provider.pushKV("running", true);
    provider.pushKV("service_state", "active");
    snapshot.pushKV("provider", provider);
    BOOST_CHECK(InspectSetupProgress(snapshot, true).complete);
    provider.pushKV("wallet_locked", true);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK(InspectSetupProgress(snapshot, true).needs_unlock);
    BOOST_CHECK(!InspectSetupProgress(snapshot, true).complete);
    provider.pushKV("service_state", "future_state");
    snapshot.pushKV("provider", provider);
    BOOST_CHECK(InspectSetupProgress(snapshot, true).blocked);
}
BOOST_AUTO_TEST_CASE(pool_preview_must_be_complete_before_approval)
{
    UniValue preview{UniValue::VOBJ};
    BOOST_CHECK_THROW(SetupPoolNeeded(preview), std::runtime_error);
    preview.pushKV("plan_id", std::string(64, 'a'));
    for (const auto& key : {"total_output_satoshis", "total_carrier_cents", "maximum_fee_satoshis", "maximum_total_fee_satoshis", "missing_admission_dgb_slots", "missing_operational_dgb_slots", "missing_admission_carrier_slots", "missing_operational_carrier_slots"})
        preview.pushKV(key, 0);
    BOOST_CHECK(!SetupPoolNeeded(preview));
    preview.pushKV("missing_operational_dgb_slots", 1);
    BOOST_CHECK(SetupPoolNeeded(preview));
    preview.pushKV("maximum_total_fee_satoshis", -1);
    BOOST_CHECK_THROW(SetupPoolNeeded(preview), std::runtime_error);
}
BOOST_AUTO_TEST_CASE(node_prerequisites_preserve_suitable_existing_budgets)
{
    UniValue current{UniValue::VOBJ}, snapshot{UniValue::VOBJ};
    for (const auto& key : {"digidollar", "paymaster", "txindex", "v2transport"})
        current.pushKV(key, 1);
    current.pushKV("prune", 0);
    current.pushKV("maxconnections", 48);
    current.pushKV("paymastermaxoutbound", 4);
    current.pushKV("paymastermaxinbound", 16);
    current.pushKV("ordinary_outbound_target", 19);
    snapshot.pushKV("node_settings", current);
    BOOST_CHECK(SetupNodePrerequisites(snapshot).empty());
    current.pushKV("maxconnections", 20);
    current.pushKV("txindex", 0);
    snapshot.pushKV("node_settings", current);
    const auto repair = SetupNodePrerequisites(snapshot);
    BOOST_CHECK_EQUAL(repair.find_value("maxconnections").getInt<int>(), 125);
    BOOST_CHECK_EQUAL(repair.find_value("txindex").getInt<int>(), 1);
    BOOST_CHECK(repair.find_value("paymastermaxoutbound").isNull());
}
BOOST_AUTO_TEST_CASE(existing_provider_setup_refuses_open_funding_plan_before_any_mutation)
{
    auto snapshot = Snapshot();
    auto provider = snapshot.find_value("provider");
    provider.pushKV("settings_present", true);
    provider.pushKV("enabled", true);
    provider.pushKV("autostart", true);
    provider.pushKV("provider_id", "existing");
    provider.pushKV("preparation", UniValue{UniValue::VARR});
    snapshot.pushKV("provider", provider);
    // No open plan: the ordinary re-setup starts with its pause step.
    BOOST_CHECK_EQUAL(BuildSetupPlan(snapshot, Choices()).front().method, "stoppaymaster");

    UniValue record{UniValue::VOBJ}, records{UniValue::VARR};
    record.pushKV("state", "pending_creation");
    record.pushKV("maximum_fee_satoshis", 123456);
    records.push_back(record);
    provider.pushKV("preparation", records);
    snapshot.pushKV("provider", provider);
    const auto pending = [](const std::runtime_error& error) {
        return std::string{error.what()}.rfind("PAYMASTER_SETUP_PREPARATION_PENDING", 0) == 0;
    };
    // Refused while building the plan, so neither frontend pauses the provider
    // or saves new policy before the funding review would fail.
    BOOST_CHECK_EXCEPTION(BuildSetupPlan(snapshot, Choices()), std::runtime_error, pending);
    BOOST_CHECK_EXCEPTION((SetupWorkflow{snapshot, Choices()}), std::runtime_error, pending);

    provider.pushKV("preparation", "unavailable");
    snapshot.pushKV("provider", provider);
    BOOST_CHECK_EXCEPTION(BuildSetupPlan(snapshot, Choices()), std::runtime_error, [](const std::runtime_error& error) {
        return std::string{error.what()} == "PAYMASTER_SETUP_STATUS_INCOMPLETE";
    });
}

BOOST_AUTO_TEST_CASE(resume_preserves_approved_setup_fee)
{
    auto snapshot = Snapshot();
    UniValue record{UniValue::VOBJ}, records{UniValue::VARR};
    record.pushKV("maximum_fee_satoshis", 123456);
    records.push_back(record);
    auto provider = snapshot.find_value("provider");
    provider.pushKV("preparation", records);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK_EQUAL(SetupFundingFee(snapshot), 123456);
    const auto plan = BuildSetupPlan(snapshot, SetupCliDefaults(snapshot));
    for (const auto& step : plan)
        if (step.method == "preparepaymasterpool") BOOST_CHECK_EQUAL(step.params[0].find_value("maximum_fee_satoshis").getInt<int64_t>(), 123456);
    record.pushKV("maximum_fee_satoshis", 222222);
    records.push_back(record);
    provider.pushKV("preparation", records);
    snapshot.pushKV("provider", provider);
    BOOST_CHECK_THROW(SetupFundingFee(snapshot), std::runtime_error);
}
BOOST_AUTO_TEST_SUITE_END()
