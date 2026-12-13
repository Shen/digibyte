// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#ifndef DIGIBYTE_PAYMASTER_SETUP_H
#define DIGIBYTE_PAYMASTER_SETUP_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <univalue.h>
#include <vector>

namespace DigiDollar::Paymaster {
struct SetupSafetyLimits {
    int64_t per_transaction, reserved, per_hour, per_day;
    int completed_per_hour, completed_per_day;
};
SetupSafetyLimits SetupSafetyProfile(bool conservative, int64_t advertised_fee);
UniValue SetupDefaultPolicy();
/** Guided setup edits the fee ceiling, not the node's fee estimation mode. */
void RetainSetupNetworkFeeMode(UniValue& draft, const UniValue& saved);
/** Project an explicitly edited draft for review without changing its saved
 * inactive fee controls. Raw RPC policy validation remains strict. */
UniValue ProjectSetupProviderPolicy(const UniValue& draft);
UniValue SetupDefaultSafety(int64_t advertised_fee, bool user_paid, bool sponsored, bool restricted);
/** Capacity and finite refill ceilings proposed for review, never an approval.
 * Admission uses three independent proofs; payment reserves scale with capacity. */
UniValue SetupLiquidityPreset(bool user_paid, int capacity);
UniValue SetupDefaultLiquidity(bool user_paid);
/** The fee ceiling alone does not determine the per-payment reserve. */
struct SetupNetworkFee {
    int64_t maximum_satoshis{0};
    bool estimate{false};
};
SetupNetworkFee ReadSetupNetworkFee(const UniValue& policy, std::optional<int64_t> draft_ceiling = std::nullopt);
struct SetupCapital {
    int64_t dgb_satoshis{0};
    int64_t carrier_cents{0};
};
/** Operator view of CheckProviderTargets(CONFIGURATION): the rule the wallet
 * applies before storing liquidity targets or funding a pool. */
bool CheckSetupTargets(int64_t admission_dgb, int64_t operational_dgb,
    int64_t admission_carriers, int64_t operational_carriers, bool user_paid, std::string& error);
/** DD reserve targets are independent of the DGB fee. An amount here
 * alone never suffices for paid refill approval. */
std::optional<int64_t> SetupCarrierTargetCents(int64_t admission_dgb, int64_t operational_dgb,
    int64_t admission_carriers, int64_t operational_carriers);
/** Minimum reserve capital at a known provider fee ceiling. Counts outside
 * CheckProviderTargets(STRUCTURE), an unknown/nonpositive ceiling and totals
 * outside MoneyRange have no value. */
std::optional<SetupCapital> CalculateSetupCapital(SetupNetworkFee network_fee,
    int64_t admission_dgb, int64_t operational_dgb,
    int64_t admission_carriers, int64_t operational_carriers);
UniValue SetupNodePrerequisites(const UniValue& snapshot);
int64_t SetupFundingFee(const UniValue& snapshot);
/** All JSON amounts are integer satoshis / DD cents. Core validates policy. */
bool SetupMatches(const UniValue& expected, const UniValue& actual);
UniValue SetupSafetyBridge(const UniValue& previous, const UniValue& target, int64_t previous_fee, int64_t target_fee);
UniValue OperatorDiagnostics(const UniValue& provider, int64_t unlocked_until, int64_t now);
/** Observed work only; never grants readiness or spending authority. */
std::string OperatorWorkPhase(const UniValue& provider);
struct SetupProgress {
    bool complete{false};
    bool needs_unlock{false};
    bool blocked{false};
    std::string message;
};
/** Read-only setup completion; balances never substitute for Core readiness. */
SetupProgress InspectSetupProgress(const UniValue& snapshot, bool require_running);
/** Current per-step funding observations, not wallet ownership balances or fee quotes. */
std::string DescribeSetupFunding(const UniValue& preparation, bool regtest);
std::string OperatorSummary(const UniValue& snapshot);
std::string OperatorAmount(int64_t satoshis);
int64_t OperatorRemaining(int64_t limit, int64_t spent, int64_t reserved);
UniValue OperatorBudgets(const UniValue& snapshot);
/** Guided setup cannot edit merchant voucher or discount terms. */
bool IsMerchantProviderPolicy(const UniValue& policy);
/** The offer hash reviewed by the operator. Zero requests creation only.
 * A present policy with missing or malformed metadata has no usable hash. */
std::optional<std::string> ReviewedProviderPolicyHash(const UniValue& policy);
/** Display mapping for the sponsored limits in a saved provider policy. */
bool UsesRestrictedSponsorshipBudget(const UniValue& policy);
/** Known cross-policy fee conflicts only; not policy validation or readiness. */
UniValue OperatorFeeLimitConflicts(const UniValue& policy, const UniValue& safety);
std::string DescribeOperatorFeeLimitConflicts(const UniValue& conflicts);

struct SetupChoices {
    std::string display_name;
    UniValue policy{UniValue::VOBJ}, safety{UniValue::VOBJ}, liquidity{UniValue::VOBJ};
    UniValue pool{UniValue::VOBJ};
    std::string operation_mode{"automatic"};
    bool enabled{true};
    // Empty preserves saved autostart. Both assistants review an explicit choice.
    std::optional<bool> autostart;
};
/** Validate complete proposed settings with the Core policy validators, without writes. */
void CheckSetupChoices(const SetupChoices& choices);
/** Restoration/checkpoint protection takes precedence over ordinary setup. */
std::string SetupRecoveryIssue(const UniValue& provider);
std::string SetupFormatNumber(int64_t value, int decimals);
struct SetupStep {
    std::string method;
    UniValue params{UniValue::VARR};
    UniValue expected{UniValue::VOBJ};
    std::string result_field;
    bool unlock{false};
};
/** Ordered, restartable plan; funding requires its own fresh Core preview. */
std::vector<SetupStep> BuildSetupPlan(const UniValue& snapshot, const SetupChoices& choices);
void CheckSetupContext(const UniValue& expected, const UniValue& current);
void CheckSetupReply(const SetupStep& step, const UniValue& result);
void CheckSetupSaved(const SetupStep& step, const UniValue& snapshot);
bool SetupPoolNeeded(const UniValue& preview);
/** A fresh executable preview may shrink a reviewed financial scope, never
 * enlarge it. This is a frontend approval bound, not wallet spending authority. */
bool SetupFundingWithinApproval(const UniValue& approved, const UniValue& current);

/** Shared setup progression. Adapters execute effects and own user interaction
 * and unlock leases; every mutation still passes the native wallet operation.
 * Successful replies require saved-state observation before advancing. Retry
 * first reconciles a possibly successful call and never renews funding consent. */
class SetupWorkflow
{
public:
    enum class EffectKind { OBSERVE, CALL, PREVIEW_FUNDING, REVIEW_FUNDING, COMPLETE };
    struct Effect {
        EffectKind kind;
        SetupStep call;
        UniValue funding;
    };

    SetupWorkflow(const UniValue& snapshot, const SetupChoices& choices,
                  UniValue reviewed_funding = {});
    Effect Next() const;
    void Observe(const UniValue& snapshot);
    void AcceptReply(const UniValue& reply);
    void AcceptFundingPreview(const UniValue& preview);
    void ReviewFunding(bool approved);
    void Retry();
    const UniValue& Snapshot() const { return m_snapshot; }
    const std::vector<SetupStep>& Steps() const { return m_steps; }
    size_t StepIndex() const { return m_step; }

private:
    enum class Phase { OBSERVE, CALL, PREVIEW, REVIEW, FUNDING, COMPLETE };
    void RequirePhase(Phase phase) const;
    void VerifyStep(const UniValue& snapshot) const;
    bool StepAlreadySaved(const UniValue& snapshot) const;
    bool FundingAlreadySaved(const UniValue& preview) const;
    std::vector<SetupStep> m_steps;
    UniValue m_snapshot;
    UniValue m_approved_funding;
    UniValue m_funding;
    UniValue m_uncertain_funding;
    size_t m_step{0};
    Phase m_phase{Phase::OBSERVE};
    bool m_verify_reply{false};
    bool m_reconcile_call{false};
};
} // namespace DigiDollar::Paymaster
#endif
