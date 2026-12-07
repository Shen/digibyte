# Paymaster release gate and evidence

**Complete release certification is pending.**
The checks below are tied to the source state and test executables used on
December 7, 2026. A later checkout needs its own build and verification record.

## Latest targeted verification

Windows x64, MSVC 14.43, static Qt 5.15.10. These are isolated links with
retained libraries and objects outside the recompiled translation units.

| Tested source | Check | Result |
| --- | --- | --- |
| Working tree on `383a664e9977b734c82c78086c66f683d1d105fb`, before packaging the consolidation commits | Native Boost, after compiling all 34 modified or new C++ units used by the targeted links | 25 selected cases, 2,615/2,615 assertions, exit 0. Covers release and checkpoint guards, client binding and receipts, known vs. unavailable balances, setup approval and capacity/finance persistence. |
| Same snapshot | Seven selected `PaymasterWidgetTests` functions | All passed. Covers exact closure, timeout and retry, snapshot binding, manual provider results and recovery. |
| `e149037a43` extraction tested together with the local consolidations | Native run after recompiling both provider units and separate C++17 syntax checks against staged headers | 11 selected cases, 11,574/11,574 assertions, exit 0. Covers exact final observation, atomic provider commit, durable replay, active-chain conflicts, reorg retention, readiness, capacity replay and capital release. |
| Published series ending at `d037ed9cb0` | Changed-path/dependency comparison against `e149037a43`, seven architecture fixtures and whitespace | Passed. A comparison spanning the earlier scope decisions from `4df3189e4b` flags `src/test/int128_tests.cpp`, `src/wallet/load.cpp` and `src/wallet/rpc/encrypt.cpp` under its older policy. The [change record](design/paymaster-change-record.json) records the approved scope for those paths. |

| Executable used | SHA256 |
| --- | --- |
| Consolidations, native | `a9875fb2c12a8e1656fed9c20bb07e79dcd73a43d4b78e8caa3ef5b408ade251` |
| Consolidations, Qt | `833a0948743bd7b949b9dc14c26aa177a44d050e69a17a4b51680054654d0247` |
| Provider extraction, native | `3bec71f97d6f9abc7c36de928cc285da4d45f386cfcf5e12d8f3c93d047d9c1f` |

<details>
<summary>Exact test selections for the recorded runs</summary>

For native tests, join the lines of one group with `:` and pass the result
as one `--run_test` argument. The consolidations used `--report_level=short`
and the extraction used `--report_level=detailed`. Qt ran each function
individually in `PaymasterWidgetTests` with the Windows platform plugin. See the
[unit and Qt commands](digidollar-paymaster-testing.md#unit-and-qt-selection).

**Consolidations, native**

```text
paymaster_setup_tests/offer_fee_conflicts_are_model_specific_and_read_only
paymaster_setup_tests/workflow_funding_needs_exact_approval_and_rejects_changed_or_declined_scope
paymaster_setup_tests/funding_diagnostics_distinguish_capital_fees_and_confirmation
paymaster_setup_tests/cli_status_uses_the_selected_wallet_without_mutations
paymaster_wallet_identity_tests/v5_capacity_proof_survives_reload_replay_and_atomic_release
paymaster_wallet_identity_tests/finance_v2_migration_pagination_reorg_and_atomicity
paymaster_wallet_identity_tests/unreadable_paymaster_locks_fail_closed_for_coin_selection
digidollar_wave17_spendability_tests/dd_selection_distinguishes_internal_protection_and_manual_veto
digidollar_wave17_spendability_tests/w17_15_selected_dd_planner_is_non_mutating
paymaster_wallet_store_tests/client_order_binding_and_replay_share_one_rule
paymaster_wallet_store_tests/session_status_requires_current_recipient_evidence
paymaster_wallet_store_tests/session_payment_view_is_read_only_and_reorg_sensitive
paymaster_wallet_store_tests/client_expected_result_quarantine_survives_initial_authority_read_failure
paymaster_application_tests/client_replay_conflicts_precede_preparation_and_preserve_reservations
paymaster_wallet_security_tests/client_recovery_background_completion_retires_both_transport_channels
paymaster_wallet_security_tests/client_recovery_result_commit_failure_survives_ttl_and_exact_retry
paymaster_wallet_security_tests/provider_first_acceptance_obeys_exclusive_capacity_deadline
paymaster_wallet_identity_tests/capital_release_is_reviewed_atomic_and_fail_closed
paymaster_wallet_identity_tests/capital_recovery_release_is_atomic_and_retires_identity
paymaster_wallet_identity_tests/lost_checkpoint_recovery_releases_capital_and_retires_identity
paymaster_wallet_identity_tests/liquidity_setter_rejects_new_targets_a_user_paid_offer_cannot_use
paymaster_setup_tests/target_capital_requires_a_known_fee_and_checks_money_range
paymaster_setup_tests/cli_menus_retry_and_confirmation_never_approves_an_empty_answer
paymaster_wallet_security_tests/client_original_beating_signed_recovery_completes_and_releases_recovery_fee
paymaster_application_tests/pool_refresh_uses_current_reservations_instead_of_caller_snapshot
```

**Consolidations, Qt**

```text
paymasterSendControllerClosureFreshness
paymasterSendControllerClockAndEffects
paymasterManualActivityUsesExpectedRpcAndReadableStates
paymasterClientRecoveryExpiryIsFailClosed
paymasterSendControllerSnapshotBinding
paymasterClientTimeoutKeepsObserving
paymasterSendControllerRecoveryReview
```

**Provider extraction, native**

```text
paymaster_wallet_security_tests/provider_final_commit_spends_budget_atomically
paymaster_wallet_security_tests/durable_observation_skips_only_unchanged_wallet_state
paymaster_wallet_security_tests/exact_final_observation_rechecks_chain_pools_and_snapshot
paymaster_wallet_security_tests/provider_conflict_closure_preserves_budget_locks_and_native_checkpoint_recovery
paymaster_wallet_security_tests/durable_client_final_executor_revalidates_authority_and_replays_exact_payment
paymaster_wallet_security_tests/provider_confirmed_recovery_archives_only_after_reorg_safety_depth
paymaster_wallet_security_tests/provider_conflict_proof_requires_exact_active_chain_input_and_safety_depth
paymaster_wallet_store_tests/final_transaction_observations_handle_mempool_reorg_and_retention
paymaster_application_tests/provider_readiness_requires_matching_wallet_and_index_tip
paymaster_wallet_identity_tests/capital_release_is_reviewed_atomic_and_fail_closed
paymaster_wallet_store_tests/capacity_replay_readiness_requires_exact_stored_response
```

</details>

The original selections and detailed output were kept with the local runs.
The extraction log and command were named `native-provider-extraction.*` in
the operator's local scratch directory. These local artifacts are not part of
a fresh clone. The selections and hashes above are the portable record.
Use the [log instructions](digidollar-paymaster-testing.md#logs-and-reproduction)
to capture a new run.

## Required candidate gates

| Gate | Evidence to record |
| --- | --- |
| Product build | Clean application, daemon, CLI and test builds for supported configurations, with exact source and toolchain. |
| Core and lifecycle | Exact fee/signature, budget, replay, recovery, locked-wallet, restart, backup and retirement tests. |
| Liquidity | Finite/recurring approval, whole-slot refill for both assets, live capacity below target, and fee caps. |
| End-to-end | Current-current RPC/transport, response loss, cancellation, failover, reorg and validated recipient confirmation. |
| Frontends and compatibility | CLI/headless and Qt behavior, ordinary DGB/DD and disabled behavior, old node/wallet interoperability. |
| Adversarial operation | Sanitizers, fuzz and load, real Tor reachability, sustained operation and hostile relay. |
| Durability and review | Physical storage failure and independent review of financial and lifecycle boundaries. |

Use the [runbook](digidollar-paymaster-testing.md) and
[threat model](paymaster-threat-model.md) to choose the required checks. Record
revision, build provenance, selected cases, actual result and artifact location
before marking a gate complete.

## Historical checkpoints

Earlier test selections, failed attempts, binary fingerprints, operator
reports and release candidates remain in the full evidence at `d037ed9cb0`.
Use the dated entry for its own revision and toolchain. The
[v9.26.7 integration note](digidollar-paymaster-v9.26.7-integration.md)
identifies the merge checkpoint and scope. Historical selections overlap and
must not be summed as current coverage.

```sh
git show d037ed9cb0:doc/digidollar-paymaster-release-gate.md
```
