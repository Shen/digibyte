# Paymaster build and test runbook

This is a reproducible verification index, not a running work log. The
[release gate](digidollar-paymaster-release-gate.md) separates historical evidence
from checks still required for a candidate.

Operational documentation primarily targets Mainnet. Run the tests here in
isolated test environments, not with a Mainnet wallet. The
[Testnet/Regtest supplement](digidollar-paymaster-test-networks.md) provides
manual test configurations; a test pass does not establish public Mainnet
reachability or replace the candidate's release gates.

## Preparation and result recording

Read repository instructions, [test guidance](../test/README.md),
[functional guidance](../test/functional/README.md) and applicable build docs.
Use a clean test data directory, never an operator wallet. Summarize actual
results in the [release evidence](digidollar-paymaster-release-gate.md), with
full logs and binary hashes retained as build/CI artifacts. Record:

- Source commit and dirty diff, compiler/dependencies and build configuration.
- Exact executable provenance and SHA256, command, selected cases, random/port
  seeds and exit status.
- Failed/skipped tests and environmental limitations; keep full logs privately.
- Whether this was a normal product build or isolated/incremental compilation.

Do not count registered tests as passing, or transfer results from an old
binary to current source. A quota fixture's many assertions are not thousands
of independent security cases. Run narrow regressions first; broad builds,
sanitizers and complete matrices are release/operator jobs.

On Windows, use a short `TEMP`/`TMP` directory for targeted runs. Deep test
directories plus checkpoint filenames/replacements can exceed legacy path
limits even when compilation succeeded; retain the checkpoint checks.

Paymaster-specific C++17 controls include provider RPC option initialization,
the transport tests, all four Paymaster fuzz registrations and the shared
`net.cpp` Direct/P2P adapter. Preserve option defaults, eviction fields, transport
metadata and reconnect ownership when replacing designated initializers. For
that adapter run `net_tests/paymaster_*,cnode_listen_port,cnode_simple_test,v2transport_test`
and `paymaster_transport_tests/channel_authentication_rejects_two_leg_bip324_relay,channel_handler_withholds_all_requests_until_authenticated`.
For the separate Clearnet/Onion admission budgets, add
`paymaster_transport_tests/connection_admission_bounds_reconnects_without_charging_other_groups,handshake_eviction_keeps_each_arrival_class_share`
and `p2p_paymaster_connection_capacity.py`.
MSVC fuzz syntax checks need the conforming preprocessor (`/Zc:preprocessor`)
in both language modes. The MSVC project defaults to C++20; Autotools defaults to
C++17, where supported compilers also accept existing Core extensions. Passing
these targeted controls does not establish repository-wide strict C++17 support.

Authorization and serving regressions (after rebuilding the selected tests):

For evidence expiry, unknown funding, concurrent unsigned fallback and unmeasured
latency, run the direct regressions below from the repository root. Use a freshly
rebuilt test executable; an older installed binary does not verify changed source.

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_identity_tests/periodic_transport_expiry_depends_only_on_evidence_scans,provider_funding_preserves_unknown_amounts_and_readiness:paymaster_application_tests/payment_outcome_preserves_current_false_and_unknown_values,payment_rpc_preserves_units_false_values_and_artifacts:paymaster_wallet_store_tests/client_attempt_artifacts_and_authorization_are_append_only_and_atomic,unavailable_unsigned_provider_observation_is_idempotent,provider_reputation_rpc_preserves_missing_and_unreadable_history:paymaster_reputation_tests/unmeasured_success_preserves_unknown_and_measured_latency,latency_ewma_does_not_overflow' --report_level=detailed --random=20261122
if ($LASTEXITCODE -ne 0) { throw 'Paymaster observation/expiry regression failed' }
```

Retest partial DGB/carrier refill, exact signed-final retries, cost/reliability
ordering, ordinary DD selection/manual locks and wallet database behavior.
With the Qt environment filters below, select
`paymasterPoolPreparationDiagnostics`, `paymasterPoolPreparationStoredFeeDiagnostics`,
`paymasterSendControllerAuthorizationAndLostReply`,
`paymasterSendControllerSnapshotBinding` and `paymasterSendControllerClosureFreshness`.
Keep ordinary `WalletTests/dgbBalanceBreakdown` and
`WalletTests/sendValidationExplainsInvalidFields` in the adjacent selection.

For temporary-checkpoint recovery and shared selection/target validation, run:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_security_tests/checkpoint_native_resume_preserves_abandoned_temporary_paths,checkpoint_sqlite_initial_native_commit_recovers_exact_intent:paymaster_wallet_identity_tests/finite_carrier_history_survives_reconciliation_restart_and_write_retry,rebalance_saved_targets_do_not_assert_provider_readiness:paymaster_client_tests/candidate_builders_share_public_eligibility_and_reputation_filters:paymaster_provider_tests/pool_targets_separate_new_funding_from_reviewed_retirement:paymaster_setup_tests/setup_checks_core_policy_budgets_and_pool_before_writes' --report_level=detailed --random=20261116
```

The native test preserves partial/full files and a directory across failed
accounting commit, wallet reopen and exact completion, while stale copies remain
fenced. SQLite separately closes/reopens a real database. Carrier history uses
real wallet construction/signing with a mock chain, then repeats the saved
execution without changing its witness, ledger or transaction count. These are
simulated crash residues and commit failures, not physical power-loss tests.
Retain the adjacent checkpoint, finance, ordinary lock and final-execution cases.
For Qt use the environment filters below to select
`paymasterGuidedSetupBoundsSafetyAndRetriesFailedStep` and the neighboring
liquidity approval, typed offer-policy and reserve-preset functions. Positive
setup fixtures must provide complete liquidity observations; malformed and
unavailable snapshots still reject writes. The `lost-safety` row must reach its
saved-write/retry assertions, while `open`/`preview` retain wallet-change closure.

For exact observation and early result failure boundaries, select
`paymaster_wallet_security_tests/exact_final_observation_rechecks_chain_pools_and_snapshot`,
`durable_client_final_executor_revalidates_authority_and_replays_exact_payment`
and `client_recovery_result_commit_failure_survives_ttl_and_exact_retry`;
`paymaster_wallet_store_tests/client_expected_result_quarantine_survives_initial_authority_read_failure`
and the adjacent confirmed-payment/current-tip cases;
`paymaster_admission_tests/expected_final_result_quarantine_precedes_wallet_reads_and_survives_disconnect,quarantined_final_results_preserve_class_session_and_byte_limits`;
and `paymaster_transport_tests/authenticated_expected_final_reply_is_quarantined_before_wallet_access`.
The observation test uses real admission and completed disconnect callbacks;
record/budget tests separately retain their explicit persistence-fixture scope.
Require no stale receipt or new conflict from local read failures, unchanged
reservations, exact same-tip retry and bounded quarantine before wallet authentication.
The executor case also admits a re-signed, consensus-valid provider witness to
the real mempool and confirms it in a block. Both wallet-row variants must report
`MEMPOOL`, then `CONFIRMED`, with the exact bytes retained and no conflict marker.
The store case `current_wallet_observation_vetoes_stale_payment_pruning` accepts
a pooled variant and rejects one that no pool or block holds.
For Qt select `paymasterLiquidityObservationContract` and
`paymasterLiquidityUnavailableStillAllowsRevocation`, then neighboring refill,
reserve-reduction and capital cases. Partial readbacks must leave availability
and costs unknown while previously confirmed automation remains revocable.

Native write recovery includes first-insert and state-update failures followed by
an unchanged pool observation, corrupt native-row reads and exact witness/metadata
reload. Run `durable_client_final_executor_revalidates_authority_and_replays_exact_payment`
and `durable_observation_skips_only_unchanged_wallet_state` in
`paymaster_wallet_security_tests`. For capacity lifetime, run
`provider_unsigned_close_preserves_bindings_and_is_atomic` and
`provider_user_only_recovery_expiry_is_atomic_and_cannot_resurrect`; these separate
budget release from physical holds, including failed commit, restart and delayed
cleanup after budget-history pruning.
The identity-suite `capacity_proof_is_signed_from_exact_available_operational_slot`
and its V5 counterpart additionally reject backdated resource reuse without
storage changes, then accept a fresh request after release.

Drain dispatch cases are `drain_restart_replays_admitted_capacity_without_new_admission`,
`continuing_capacity_replay_preserves_promoted_quote` and
`deferred_capacity_preserves_request_and_yields_next_turn` in that suite.
`paymaster_application_tests/client_order_selection_and_join_are_atomic_and_keep_original_inputs`
starts a second caller during the first order mutation, then checks reserved-input
join and begin/write/commit rollback. It tests the local atomic contract; it does
not reproduce the old pre-selection interleaving or replace an end-to-end
concurrent RPC/transport run. The adjacent CREATED-order case covers sweep replay
with later funds. Run `paymaster_setup_tests` and Qt
`paymasterOfferPolicyTypedValues` for sponsored-only proposal projection and
retained fee drafts. Clean daemon functional checks remain separate release work.

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_provider_tests:paymaster_setup_tests:paymaster_wallet_psbt_tests:paymaster_wallet_store_tests/client_attempt_artifacts_and_authorization_are_append_only_and_atomic,unsigned_client_cleanup*,unsigned_client_cancel_failures_and_lost_reply_preserve_input_ownership:paymaster_wallet_security_tests/provider_pre_signature_firewall_reloads_capacity_pool_and_budget,provider_user_authorization_honors_exact_reserved_safety_binding,deferred_capacity_preserves_request_and_yields_next_turn,quote_prevout_lookup_failure_preserves_local_authority,provider_recovery_pre_signature_firewall_reloads_pool_and_budget:netbase_tests' --report_level=detailed
```

These cover independent valid/corrupt/future authority before unsigned release,
accepted unsigned cancellation, authentic negative results, lock-wait deadline
expiry without changed PSBT bytes, model-specific resources and budgets,
executable fee caps, timely receipt retries and current recovery deadlines.
For encrypted restart, include wallet security cases
`test_signing_keys_survive_encrypted_reload_with_both_parities` and
`provider_final_commit_spends_budget_atomically`; both compressed-key parities
must survive reload while locked wallets still deny key access.
Run Qt `paymasterClientOfferCards:light720` for 100/101/1024/1025 offer-response
bounds with eligible entries after excluded entries, and
`paymasterConfigurationConflicts` for the shared executable-fee warnings.
Use the Qt suite/function environment filters described below. New-signature
denial does not replace exact saved-transaction replay tests after expiry.

## Build entry points

Linux/WSL: follow [Unix build instructions](build-unix.md) and the repository's
actual dependency configuration. Normal build entry points are `./autogen.sh`,
`./configure` with the required wallet/Qt options, then `make`. Do not reuse a
sanitizer-only configuration that disables the daemon for functional tests.

### Linux CI profiles and separate evidence

Use the existing [CI runner](../ci/README.md) from a clean candidate checkout in
a disposable Linux VM or Docker-capable Linux/WSL environment. Prerequisites are
`bash`, `python3`, a running Docker daemon accessible to the operator, network
access for the declared images/packages/dependencies, and enough memory/disk for
full builds. Verify the host with `bash --version`, `python3 --version`,
`docker version` and `docker info`; install missing prerequisites using the CI
guide before starting. Keep `DANGER_RUN_CI_ON_HOST` unset. The runner installs
packages, uses named caches and performs setup changes inside its disposable
environment. Each profile can take tens of minutes to hours, including downloads;
these are operator/CI jobs, separate from targeted local tests.

Select one profile below, run from the repository root, and retain its complete
console output and exit status. Repeat separately for all required profiles:

```bash
profile=native_qt5  # Also run native_tidy, native_asan and native_tsan separately.
log="../paymaster-${profile}-$(git rev-parse --short=12 HEAD)-$(date -u +%Y%m%dT%H%M%SZ).log"
set -o pipefail
env -i HOME="$HOME" PATH="$PATH" USER="$USER" MAKEJOBS="-j1" \
    FILE_ENV="./ci/test/00_setup_env_${profile}.sh" \
    bash ./ci/test_run_all.sh 2>&1 | tee "$log"
ci_status=$?
printf 'CI exit status: %s\n' "$ci_status" | tee -a "$log"
test "$ci_status" -eq 0
```

Use the versioned profiles as the source for exact package/configuration choices;
do not copy their package lists into another setup. Record the selected commit,
profile, compiler version, actual language mode, configuration, test selections
and any source patches applied by the stage.
Preserve build/test and sanitizer logs as CI artifacts before container teardown.
An installation or configure failure leaves the later checks unexecuted.

| Evidence | Existing profile and acceptance scope |
|---|---|
| Linux/C++17 | [`native_qt5`](../ci/test/00_setup_env_native_qt5.sh) uses Ubuntu 20.04, GCC 9, system Qt5 and depends. `configure.ac` selects C++17 by default; verify that mode in the compiler/configure output. This profile builds Qt, runs native unit tests sequentially and runs extended functional/previous-release tests. Its sequential path does **not** execute the Qt test binary; record Qt execution separately. |
| Tidy with repository plugin | [`native_tidy`](../ci/test/00_setup_env_native_tidy.sh) uses LLVM/Clang 17, Bear and the repository's `.clang-tidy`. Require a current compilation database, successful `digibyte-tidy` and `digibyte-tidy-tests` targets, and analysis loading `/tidy-build/libdigibyte-tidy.so`. The stage also runs IWYU; it disables unit/functional/fuzz execution. An unavailable plugin or a parser/configuration error is not a clean analysis result. |
| ASan/UBSan with Qt | [`native_asan`](../ci/test/00_setup_env_native_asan.sh) uses Clang 17, Qt5 and **C++20**, with address, float-divide-by-zero, integer and undefined sanitizers. Its `make check` includes the Qt test target when enabled; require the actual Qt log, plus the native and functional results. The local container profile requests `SYS_PTRACE` for sanitizer operation. This run does not establish C++17 compatibility. |
| Thread sanitizer | [`native_tsan`](../ci/test/00_setup_env_native_tsan.sh) uses Clang 17/libc++, depends and `--with-sanitizers=thread`, separately from ASan. Require completed native/Qt/functional selections and inspect the TSAN output directory; a build alone is not concurrency evidence. |

The [stage script](../ci/test/06_script_b.sh) supplies sanitizer options and the
versioned suppression files. Keep them in the evidence; do not add suppressions,
disable checks or reinterpret a nonzero stage result to obtain a pass. A filtered
Tidy console excerpt does not replace the tool's exit status and complete
diagnostics. The [Paymaster Security workflow](../.github/workflows/paymaster-security.yml)
has separate headless sanitizer-unit/fuzz jobs with GUI and daemon disabled;
those jobs do not satisfy the ASan/Qt or functional requirements above.

Inside the configured Tidy environment, verify the loaded check explicitly:

```bash
clang-tidy-17 --load=/tidy-build/libdigibyte-tidy.so \
    --checks='-*,digibyte-unterminated-logprintf' --list-checks
```

The output must include `digibyte-unterminated-logprintf`. Use the real build's
compilation database; previous MSVC/STL parser diagnostics need reassessment
under that supported configuration, not new blanket suppressions.

For separate Qt execution from a successfully configured Linux build directory,
use its freshly built binary and the [selection rules below](#unit-and-qt-selection).
For an instrumented build retain that profile's sanitizer environment and
suppression paths. This example runs the complete Paymaster suite with the Linux
headless platform; native-display and ordinary-wallet Qt checks remain separate:

```bash
env -u DIGIBYTE_QT_TEST_FUNCTION -u DIGIBYTE_QT_TEST_OUTPUT \
    QT_QPA_PLATFORM=minimal QT_STYLE_OVERRIDE=Fusion \
    DIGIBYTE_QT_TEST_SUITE=PaymasterWidgetTests \
    ./src/qt/test/test_digibyte-qt
```

Require exit zero, no failed cases and an explanation for skips. Clear the suite
filter as well when recording a complete Qt run. Keep every profile's result
separate; Windows/MSVC results do not replace Linux/C++17, Tidy-plugin or
sanitizer execution.

### Windows build from PowerShell

Follow the [MSVC prerequisites](../build_msvc/README.md), including the static
Qt build/patch and vcpkg dependencies. Run from the repository root of a fresh
checkout of the candidate commit. Stop
processes using the executables that will be replaced. A normal build can take
minutes to hours depending on how much is already built; use its exit code and
final error summary, not the existence of an old executable, as the result.

`msbuild` is often absent from an ordinary PowerShell PATH even when Visual
Studio is installed. The following discovers the installed executable. First
set these **installation-specific example paths** to your actual Qt prefix and
vcpkg installed root (the directory containing `x64-windows-static/lib`). A
nested local vcpkg layout may require a different root than this example.

```powershell
$qtBase = 'D:/QT51510/install'
$vcpkgInstalledDir = 'D:/Digibyte/digibyte-fork/build_msvc/vcpkg_installed/x64-windows-static/'
```

Then run this block in the same PowerShell. It assumes dependencies already
exist and disables automatic manifest installation for this build:

```powershell
$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio Installer/vswhere is missing; follow the MSVC prerequisites.' }
$msbuildPath = & $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
if (-not $msbuildPath) { throw 'MSBuild was not found in the installed Visual Studio products.' }
if (-not (Test-Path -LiteralPath "$qtBase/lib/Qt5Core.lib")) { throw 'Set qtBase to the installed static Qt prefix.' }
if (-not (Test-Path -LiteralPath "$vcpkgInstalledDir/x64-windows-static/lib")) { throw 'Set vcpkgInstalledDir to the parent of the installed triplet directory.' }
if (-not (Test-Path -LiteralPath './build_msvc/msvc-autogen.py')) { throw 'Run this from the repository root.' }

python ./build_msvc/msvc-autogen.py
if ($LASTEXITCODE -ne 0) { throw 'Project generation failed' }
$buildArgs = @(
    './build_msvc/digibyte.sln', '/t:Rebuild',
    '/p:Configuration=Release', '/p:Platform=x64',
    '/p:PlatformToolset=v143', '/p:VCToolsVersion=14.43.34808',
    "/p:QtBaseDir=$qtBase", "/p:VcpkgInstalledDir=$vcpkgInstalledDir",
    '/p:VcpkgManifestInstall=false', '/m:1', '/verbosity:minimal'
)
& $msbuildPath @buildArgs
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }
```

These paths identify the locally verified static Qt 5.15.10 and nested vcpkg
installation; the candidate Windows profile uses v143/MSVC 14.43.34808. The
fresh source checkout may reuse those dependencies. Verify the requested toolset
is installed before running; do not silently substitute another version.

If dependencies are absent, complete the normal prerequisite installation first;
do not treat this block as a toolchain installer. Preserve the project's selected
toolset. `/t:Rebuild` is required because database interfaces and Qt wallet/send
object layouts changed: all binaries, allocators and test libraries must use the
same headers. Prior isolated-check provenance is in the release evidence.

After success, expected Release outputs are under `build_msvc/x64/Release/`.
Start the intended GUI/daemon from that directory with the original network and
data-directory arguments; do not accidentally reopen an older shortcut target.
Report source commit, first build error (if any), final summary and exit code.
A newly built GUI feature cannot be judged from a process still running old code.

## Unit and Qt selection

In a configured Unix build:

```sh
./src/test/test_digibyte '--run_test=paymaster_*' --report_level=short
```

The prefix includes split wallet suites. Windows equivalent:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_*' --report_level=short
if ($LASTEXITCODE -ne 0) { throw 'Paymaster unit tests failed' }
```

Use a short isolated `TEMP`/`TMP` for Windows checkpoint tests. The fixture
appends a random 64-character directory and checkpoint filenames; deeply nested
artifact paths can fail in `BasicTestingSetup`'s ordinary filesystem cleanup.
The fixture destructor can then terminate the process, hiding the test result.
Keep the original assertions and record the failed long-path run separately.
For example, from this workspace after building the selected test executable:

```powershell
$checkpointTemp = 'D:\Digibyte\digibyte-fork\.ai\ctmp'
New-Item -ItemType Directory -Force -Path $checkpointTemp | Out-Null
$savedTemp, $savedTmp = $env:TEMP, $env:TMP
try {
    $env:TEMP = $env:TMP = $checkpointTemp
    & ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_identity_tests/checkpoint_readers_do_not_block_atomic_replacement,checkpoint_independent_identities_progress_while_another_write_is_paused' --report_level=detailed
    if ($LASTEXITCODE -ne 0) { throw 'Checkpoint tests failed' }
} finally {
    $env:TEMP, $env:TMP = $savedTemp, $savedTmp
}
```

For inbound classification, persisted client state and pending-balance regressions,
use the freshly built test executable from the repository root. This focused selection normally takes
seconds to a few minutes; success requires exit zero and no failed or unexpectedly
skipped selected cases:

```powershell
$focusedCases = @(
    'paymaster_recovery_tests',
    'paymaster_wallet_identity_tests/unknown_recovery_submit_is_consumed_before_normal_work,stale_submit_is_consumed_without_faulting_provider,automatic_submit_defers_before_wallet_or_index_wait',
    'paymaster_wallet_security_tests/normal_submit_classifies_peer_payload_and_local_authority,provider_recovery_pre_signature_firewall_reloads_pool_and_budget,expired_unsigned_provider_history_is_compacted_atomically,quote_prevout_lookup_failure_preserves_local_authority',
    'paymaster_wallet_security_tests/quote_request_*,expired_quote_retry_is_consumed,identical_quote_retry_reuses_signed_response,automatic_quote_rejection_allows_following_work',
    'paymaster_wallet_security_tests/client_recovery_read_failure_stops_new_preparation,provider_recovery_read_failure_retains_request_and_replay',
    'paymaster_wallet_security_tests/provider_pre_signature_firewall_reloads_capacity_pool_and_budget,provider_final_commit_spends_budget_atomically,client_recovery_result_commit_failure_survives_ttl_and_exact_retry',
    'paymaster_wallet_store_tests/session_lookup_distinguishes_absence_from_read_failure',
    'paymaster_wallet_store_tests/client_view_*,client_recovery_status_getter_preserves_absence_and_bool_compatibility,client_result_status_getter_preserves_absence_and_bool_compatibility,client_result_read_failure_retains_incoming_message,client_result_corrupt_predecessor_retains_incoming_message,confirmed_client_payment_bypasses_prior_result_read,final_result_read_failure_does_not_sign_replacement',
    'digidollar_mint_cleanup_tests/pending_balance_excludes_expired_mints_without_position_records',
    'digidollar_wave17_spendability_tests',
    'paymaster_wallet_identity_tests/paymaster_dd_reservations_are_owned_but_not_spendable,unreadable_paymaster_locks_fail_closed_for_coin_selection,paymaster_input_scan_reuses_pool_without_cross_scan_cache'
)
& ./build_msvc/x64/Release/test_digibyte.exe "--run_test=$($focusedCases -join ':')" --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Inbound, persisted-state or pending-balance regressions failed' }
```

The quote cases distinguish consumed peer conflicts/expired retries from unreadable
local authority, and preserve exact signed replay and subsequent automatic work.
The client-view cases exercise the list and resolve RPCs as well as native reads:
missing records remain distinct from corruption or unsupported versions. Result
processing must retain incoming messages until prior state is readable, while
already confirmed payments retain their existing reconciliation path. Recovery
tests check both the read-error stop and the existing absence/continuation guards;
they do not replace the complete recovery-payment scenarios.

Then run `wallet_paymaster_reorg.py` using the [functional runner](#functional-selection)
with freshly built daemon and CLI binaries. It must consume a conflicting quote
request and reject the unrelated recovery over authenticated v2 channels, preserve
the original financial state, and finish the real payment/reorganization sequence
without duplicate finance events, with RPC contract checking enabled. A failure
during fixture setup is not a pass for that regression.

The targeted Python check can be run in an unused workspace environment
with the repository CI's flake8 version
(`ci/lint/04_install.sh`); this needs package-download access and normally takes
minutes. Do not overwrite an existing environment:

```powershell
python -m venv .ai/paymaster-lint-env
& ./.ai/paymaster-lint-env/Scripts/python.exe -m pip install flake8==6.1.0
& ./.ai/paymaster-lint-env/Scripts/python.exe -m flake8 --version
& ./.ai/paymaster-lint-env/Scripts/python.exe -m flake8 test/functional/wallet_paymaster_reorg.py --select=F401,F821,F823,E9
```

This narrow check does not replace the repository Python lint selection in
`test/lint/lint-python.py` and its CI dependencies.

For the wallet-lock ownership and reorganization-readiness corrections, rebuild
the changed sources and start with this focused selection:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_store_tests/unsigned_client_cleanup*:paymaster_wallet_store_tests/unsigned_client_cancel_failures_and_lost_reply_preserve_input_ownership:paymaster_wallet_store_tests/ambiguous_authorization_is_protected_and_prunes_to_tombstone:paymaster_application_tests/*' --report_level=short
if ($LASTEXITCODE -ne 0) { throw 'Wallet safety regressions failed' }
```

Add the current lock-owner and recovery-request regressions after rebuilding:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_store_tests/active_reservation_cleanup_preserves_manual_lock_ownership,manual_unlock_does_not_remove_active_reservation_lock,legacy_ambiguous_lock_record_is_preserved_as_manual,unknown_lock_owners_fail_closed_without_releasing_reservations,client_attempt_artifacts_and_authorization_are_append_only_and_atomic:paymaster_wallet_security_tests/provider_capacity_lookup_distinguishes_peer_conflicts_from_local_damage,provider_recovery_capacity_absence_rejects_but_read_failures_retain_request,automatic_recovery_rejection_allows_following_quote_and_submit,provider_recovery_read_failure_retains_request_and_replay' --report_level=short
if ($LASTEXITCODE -ne 0) { throw 'Lock ownership or recovery request regressions failed' }
```

`CWallet` and `ClientModel` have appended private state: all allocation sites and
fixture definitions must use the new headers. Selected isolated links require
fresh compilation of their reached allocators and are not clean product builds.
The lock-owner cases cover manual locks installed during an active reservation,
both live and reloaded, write/commit failure, expiry, pruning and corrupt records.
The recovery cases distinguish missing peer capacity from damaged local state;
automatic progress checks a valid saved quote and consumption of a stale submit.

After changes to submit scheduling, rebuild all consumers of `paymaster/manager.h`
and run the bounded dispatch regressions:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wire_tests/manager_provider_submit_*:paymaster_wallet_security_tests/automatic_submit_progress_under_continuous_recovery_traffic,automatic_recovery_progress_under_continuous_submit_traffic,normal_submit_classifies_peer_payload_and_local_authority,provider_recovery_pre_signature_firewall_reloads_pool_and_budget' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Submit scheduling or authority regressions failed' }
```

These cover both directions of continuous admitted competing traffic, progress
within two eligible service cycles, retained same-session messages, independent
providers, empty-type fallback and lease cleanup after exceptions/pruning.
Interleaved acknowledgements and retained messages also exercise independent
netgroup and session rotation for each submit type.
The traffic markers are stale submissions: their rejection proves dispatch and
unchanged database/checkpoint state, not a successful payment. The existing
classification/firewall cases retain local read failures and replay exact saved
recovery results; complete recovery payments remain in the functional matrix.
A complete fresh signed payment remains a functional-test obligation.

For request rotation and permanent normal-submit rejection, add:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wire_tests/manager_provider_request_*:paymaster_wallet_security_tests/normal_submit_classifies_peer_payload_and_local_authority,automatic_quote_progress_under_continuous_recovery_requests,automatic_recovery_request_progress_under_continuous_quotes,deferred_capacity_preserves_request_and_yields_next_turn' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Request dispatch or submit classification regressions failed' }
```

Request tests keep the one-message dispatch budget and the existing admission
limits. They cover continuous competing types, retained local failures, provider
isolation, independent group/session rotation and a deferred capacity request
yielding the next turn. Normal-submit cases distinguish expired or divergent
peer work from damaged local user signatures, results and final-commit authority.
Rejected traffic markers must leave the wallet database and checkpoint unchanged.

For native finance/automation snapshots and their unchanged JSON contract, run:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_application_tests/native_finance_and_automation_json_preserve_complete_observations:paymaster_wallet_identity_tests/native_finance_status_captures_capital_time_and_typed_failures,provider_activity_ignores_completed_and_expired_authority,provider_automation_capacity_pause_preserves_approval' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Native status snapshot or JSON regressions failed' }
```

These check one observation time across expiry boundaries, capital categories,
backup failures, optional valuation, known zero/false values and event paging.
For shared setup defaults, retain the Qt configuration workflows and guided
setup reset cases; funding-model reset and numeric-policy reset remain distinct.

These cases preserve later manual locks through repeated cancellation, pruning
and actual wallet reload; reject unreadable reservations; and check transaction
rollback. Readiness cases capture a real locator before invalidating its tip and
reject stale hashes, including replacement at the same height. They also exercise
both readiness functions with a real in-memory transaction index. Mock database
failures do not simulate physical I/O failure or individual `EraseKey` failures.
Then run the complete store/load suites and ordinary wallet regressions as an
operator check; isolated links are not clean product-build evidence.

Qt uses `DIGIBYTE_QT_TEST_SUITE` and optional `DIGIBYTE_QT_TEST_FUNCTION`
filters implemented by `src/qt/test/test_main.cpp`. Select `PaymasterWidgetTests`
and relevant `DigiDollarWidgetTests` cases from the current fixture. For the
manual Activity result contract, select
`paymasterManualActivityUsesExpectedRpcAndReadableStates`: native result
serialization, deferred/local-rejection/signed-result states, optional delivery
status, malformed or contradictory fields and literal diagnostic text. Both
request processing and explicitly confirmed submit processing issue one processing
RPC and the existing status read; formatting must not introduce another mutation.
The [operator state table](digidollar-paymaster-operator.md#manual-activity-results)
defines the displayed meaning. Clear filters before claiming a complete Qt run.
A targeted result including init/cleanup is not that many independent feature cases.

For the private setup/send extractions, retain the existing setup-boundary,
failed-step retry, one-approval restore, capital-task, layout/theme and sender
authorization/cancellation/lost-reply selections. Setup-boundary rows also
remove and rebind a wallet while the wizard is open or its preview is pending;
neither the old dialog nor its callback may authorize work for the new binding.
`WalletTests/nodeRpcReadsJoinBeforeModelDestruction` holds a real internal RPC
across model teardown and preserves its structured error contract. Run the
ordinary DD Overview unavailable/malformed/error selections with it.
`paymasterFinancesAndBackupWorkflow` round-trips ungrouped CSV amounts including
zero, fractional units, large amounts, maximum DD and `MAX_MONEY` DGB.
The setup-boundary selection also delivers read/mutation success/error replies
after a wallet-generation change, in addition to the privacy rows below.
The same function's four `privacy-*` rows deliver success/error replies after
the wizard is destroyed, both before a read completes and after a mutation has
executed. No stale control access or subsequent setup step is permitted;
already dispatched work remains saved. For recovery expiry, select
`paymasterSignedRecoverySurvivesQuoteExpiry`,
`paymasterClientRecoveryExpiryIsFailClosed` and
`paymasterSendControllerRecoveryReview`: signed phases retain permitted actions
past the deadline while unsigned preparation stays blocked.

Direct mint/send fixtures must await the model's asynchronous DGB balance cache
with `DigiDollarTest::SyncDGBBalance`; one `pollBalanceChanged()` call is not a
completed read. Standalone post-Thaw-Day mint fixtures also finish RPC warmup
after preparing their test chain/quote, rather than relying on `AppTests` having
run first. Native dropdown render checks sample the visible row/viewport
intersection and verify image bounds; read-only offer previews are not selectable
rows. These fixture rules do not change production balances or safety checks.

For an operator-run full Paymaster GUI suite on the configured Windows build:

```powershell
$env:QT_QPA_PLATFORM = 'windows'
$env:QT_STYLE_OVERRIDE = 'Fusion'
$env:DIGIBYTE_QT_TEST_SUITE = 'PaymasterWidgetTests'
Remove-Item Env:DIGIBYTE_QT_TEST_FUNCTION -ErrorAction SilentlyContinue
Remove-Item Env:DIGIBYTE_QT_TEST_OUTPUT -ErrorAction SilentlyContinue
& ./build_msvc/x64/Release/test_digibyte-qt.exe
if ($LASTEXITCODE -ne 0) { throw 'Paymaster Qt tests failed' }
```

Use the `windows` plugin for Windows modal-dialog tests; the local Qt 5.15.10
`minimal` plugin lacks the native Windows interface used by some `QMessageBox`
dialogs. Pure controller/queue tests do not construct those dialogs. Run from the
repository root after a successful current-revision build with tests enabled. Allow several minutes or longer; some fixtures build chains.
Success requires exit code zero and no failed tests. This suite still does not
replace the functional matrix, ordinary-wallet regressions or release gates.

For final-signature enforcement, combined provider-history admission and native
observation/lifecycle failures, use a freshly built test binary:

```powershell
$reviewRegressions = @(
    'paymaster_psbt_tests/final_witness_requires_default_sighash_independently_of_psbt_metadata',
    'paymaster_wallet_security_tests/provider_history_quota_counts_alternative_recovery_quotes,expired_unsigned_provider_recovery_history_is_compacted_atomically,provider_recovery_pruning_is_bounded_and_preserves_signed_records',
    'paymaster_wallet_finance_tests/warm_finance_read_errors_never_become_zero_capital,wallet_batch_destruction_discards_uncommitted_finance_notifications'
)
& ./build_msvc/x64/Release/test_digibyte.exe "--run_test=$($reviewRegressions -join ':')" --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Final signatures, retained history or transaction completion failed' }
```

The signature case uses real keys and valid signatures for all supported hash
modes, both metadata forms and all four roles. History cases check admission,
exact replay at quota, expiry/pruning begin/write/commit failures, restart,
bounded cleanup and retained signing evidence. Finance failure injection targets
one unreadable key and its failed existence lookup while other records remain
readable. Add existing checkpoint, session-index, finance commit/abort, wallet
PSBT and provider/recovery functional regressions. Recompile reached consumers
of the changed inline `WalletBatch` destructor for isolated checks; only clean
product builds establish the complete consumer set.

For maintenance-source reuse, approval freshness, recovery accounting and
persisted reputation failures, rebuild the affected sources and run:

```powershell
$reviewCorrections = @(
    'paymaster_setup_tests/target_capital_requires_a_known_fee_and_checks_money_range',
    'paymaster_wallet_identity_tests/recurring_maintenance_conflict_reversal_survives_restart_atomically,capacity_proof_is_signed_from_exact_available_operational_slot,carrier_withdrawal_preview_owns_wallet_observation_lock,liquidity_approval_binds_provider_policy_atomically',
    'paymaster_wallet_finance_tests/maintenance_crash_recovery_separates_cost_from_budget_exposure,recovery_finance_commits_atomically_and_never_counts_a_recipient_payment,older_recovery_commits_rebuild_missing_events_after_reload,recovery_final_commit_failure_cannot_publish_finance_or_spend_budget,derived_maintenance_cost_repair_survives_reload_and_journal_pruning,maintenance_cost_repair_failed_commit_preserves_source_and_old_totals,unobserved_maintenance_limit_is_never_reported_as_actual_cost',
    'paymaster_wallet_store_tests/provider_reputation_rpc_preserves_missing_and_unreadable_history,transient_finalization_errors_remain_retryable',
    'paymaster_wallet_psbt_tests/authentic_provider_cannot_replace_locally_reconstructed_payment',
    'paymaster_wallet_security_tests/provider_signing_rejects_maintenance_sources_reused_before_upgrade'
)
& ./build_msvc/x64/Release/test_digibyte.exe "--run_test=$($reviewCorrections -join ':')" --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Maintenance, approval, accounting or reputation regression failed' }
```

Run Qt cases `paymasterOverviewRefill`, `paymasterLiquiditySaveAcrossRefresh`,
`paymasterClientTimeoutKeepsObserving`, `paymasterSendControllerClosureFreshness`,
`paymasterFinancePaging`, `paymasterFinancesAndBackupWorkflow` and
`paymasterGuidedRestoreHasOneApproval` with the Windows
plugin as described above. These include unknown/expired/read-failed offers,
overflow, changed policy during approval, high fees, revocation with failed
observation, retained client identity with revoked actions, recovery export and
the atomic revision/policy binding for reviewed reserve restoration.
The changed `SendController::View` layout requires recompiling all consumers,
including `digidollarsendwidget.cpp` and `qt/test/digidollarwidgettests.cpp`.
The new recovery finance notification overload also requires recompiling
`wallet/paymasterdb.cpp`. Isolated links establish only their recorded source
set; complete supported builds and the functional matrix remain release gates.
For the carrier-preview lock assertion, use a complete `DEBUG_LOCKORDER` build
(Unix `./configure --enable-debug` with the normal project options), rebuilding
all lock instrumentation together. The release configuration's no-lock caller
test covers both preview paths but cannot detect a missing lock by itself.

## Architecture checks

From the repository root:

```powershell
python test/lint/test_paymaster_boundaries.py
if ($LASTEXITCODE -ne 0) { throw 'Boundary fixtures failed' }
python test/lint/lint-paymaster-boundaries.py
if ($LASTEXITCODE -ne 0) { throw 'Dependency/cycle checks failed' }
```

The checker also counts direct session and attempt `state` writes in each
Paymaster source. It fails when a file has more than its maximum in
`paymaster-boundaries.json`. The default run also fails when a file has fewer,
until the maximum is lowered. Only `src/paymaster/reservation.cpp` may contain
such writes. `test_state_assignment_ratchet` covers the count, both limits and a
candidate that raises its own maximum.

`paymaster_reservation_tests` checks the named state rules in
`src/paymaster/reservation.cpp` over every state pair.
`apply_state_changes_only_what_the_named_rule_allows` checks `ApplyState` for
every rule and state pair, unknown values and an unknown rule;
`tombstone_restore_copies_the_final_without_a_transition` covers the tombstone
restore.
`chain_observation_moves_only_among_final_states` covers forward skips and
demotions after a reorganization. `unsigned_closure_releases_only_the_side_that_never_signed`
covers client and provider closure and the return to `INPUTS_RESERVED`. No
store path calls these rules yet, so the suite checks the rules, not the stores:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe --run_test=paymaster_reservation_tests --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster state rule regressions failed' }
```

For AUTO authorization, disconnect lifetime and delayed-result/maintenance
recovery, rebuild the changed sources and all consumers of `paymaster/manager.h`
before using these focused regressions:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=net_tests/paymaster_disconnect_retains_lease_for_message_readers:paymaster_provider_tests/failed_signed_maintenance_retains_budget_and_replay_history:paymaster_wallet_identity_tests/recurring_maintenance_conflict_reversal_survives_restart_atomically:paymaster_wire_tests/manager_authenticated_results_survive_failed_scope_and_delayed_pruning:paymaster_wallet_store_tests/result_processing_distinguishes_session_absence_damage_and_ineligibility,auto_dispatch_rejects_unreadable_session_before_funding_or_signing,client_result_read_failure_retains_incoming_message,client_result_corrupt_predecessor_retains_incoming_message,client_result_local_write_failure_retains_incoming_message,client_final_preflight_failure_retains_incoming_message:paymaster_wallet_security_tests/provider_final_commit_spends_budget_atomically,client_recovery_result_commit_failure_survives_ttl_and_exact_retry' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster lifetime, retention or maintenance regressions failed' }
python test/functional/test_runner.py --jobs=1 wallet_paymaster_auto.py
if ($LASTEXITCODE -ne 0) { throw 'AUTO authorization regression failed' }
```

Use the short isolated Windows temp directory described above. The AUTO test
uses descriptor Regtest wallets and no provider: preparation, absent/mismatched
approval, concurrent same-ID calls and CLI calls cannot become direct payments;
the explicit ordinary DGB send remains functional. The native cases cover both
result types beyond TTL/enqueue pruning, all recurring maintenance kinds across
conflict/abandon and reload, atomic commit failure, and exact lease/permit lifetime.
The real concurrent network case is also a targeted TSan regression; an ordinary
native pass is not sanitizer evidence.

For committed candidates, the
[architecture checks](design/paymaster-integration-boundaries.md#architecture-checks)
also compare changed paths against a selected base. Required Core-change reasons stay in the
[change record](design/paymaster-change-record.json).

For review, compare new work against the task base and the complete fork against
the official base. Keep the normal diff; `-w` additionally exposes changes without
historical whitespace noise:

```powershell
$paymasterBases = Get-Content doc/design/paymaster-change-record.json -Raw | ConvertFrom-Json
git diff $paymasterBases.task_baseline HEAD
git diff -w $paymasterBases.task_baseline HEAD
git diff -w $paymasterBases.official_baseline HEAD
```

## Review follow-up regressions

For the broadcast/checkpoint/setup follow-up to review `3b9e5c5d6b`, use freshly
built candidate binaries and the isolated Windows temporary directory above.
Start with the following narrow selections; the setup suite is small and also
checks the existing CLI paths:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_types_tests/peer_timestamps_allow_bounded_skew_without_overflow:paymaster_recovery_tests/recovery_envelopes_share_peer_clock_skew_and_strict_expiry,recovery_request_response_chronology_handles_distinct_clocks:paymaster_protocol_tests/provider_and_client_share_quote_structure_and_signature_firewall:paymaster_setup_tests' --report_level=detailed --random=20261115
if ($LASTEXITCODE -ne 0) { throw 'Validation and setup regressions failed' }
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_security_tests/checkpoint_failed_intent_commit_keeps_previous_authority,checkpoint_exact_journal_replays_all_financial_rows_before_wallet_load,checkpoint_unbound_intent_cannot_create_authority,checkpoint_journal_corruption_and_restoration_never_authorize_replay,checkpoint_native_journal_repairs_only_adjacent_exact_commit_gaps,checkpoint_sqlite_commit_failure_retains_independent_high_water_mark:paymaster_wallet_identity_tests/capacity_expiry_failed_commit_preserves_checkpoint_guard,v5_capacity_expiry_failed_commit_preserves_checkpoint_guard:paymaster_wallet_store_tests/provider_quote_failed_commit_requires_checkpoint_review:paymaster_wallet_finance_tests/recovery_final_commit_failure_cannot_publish_finance_or_spend_budget' --report_level=detailed --random=20261115
if ($LASTEXITCODE -ne 0) { throw 'Checkpoint recovery regressions failed' }
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_store_tests/scheduled_relay_rounds_visit_every_bounded_stream_independently,scheduled_relay_pages_preserve_ordinary_cadence_and_cancel_on_policy:paymaster_wallet_security_tests/durable_client_final_executor_revalidates_authority_and_replays_exact_payment' --report_level=detailed --random=20261115
if ($LASTEXITCODE -ne 0) { throw 'Broadcast policy regressions failed' }
```

The scheduler cases test bounded opportunities with synthetic candidates, not
successful financial execution. The executor uses real admission and exact signed
artifacts with broadcasting disabled, import, local-only startup and later relay.
Also run `dandelion_tests/already_pooled_transaction_reannounces_without_stem_destination`:
it admits an ordinary witnessed DGB spend and its funding parent through the real
node, then checks native Dandelion fallback without duplicate admission or witness
replacement. `txn-already-in-mempool` before relay is a failure, not success.
Retest provider payment/recovery, native journals, ordinary wallet database and
manual-lock behavior too. Run Qt `paymasterGuidedSetupBoundsSafetyAndRetriesFailedStep`
including `lost-successful-safety-reply`, plus the existing funding, context,
wallet-switch and ordinary DD cases. A lost successful setter reply must cause
one setter call; failed precommit work still needs its existing retry.

For the closure/transport/history/backup/finance follow-up to review `708693223d`,
use freshly built binaries from the candidate. The following selection covers
nine distinct native cases, including one 300-session transport sequence:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_provider_tests/provider_finance_events_are_idempotent_and_reorg_safe,provider_finance_totals_keep_models_and_capital_separate:paymaster_wallet_identity_tests/carrier_withdrawal_preview_owns_wallet_observation_lock,finance_v2_migration_pagination_reorg_and_atomicity:paymaster_application_tests/client_order_replay_uses_persisted_terms_and_existing_hash,closed_client_transport_retires_payment_and_recovery_without_capacity_leak:paymaster_wallet_security_tests/exact_wallet_persistence_requires_durable_receive_history,client_recovery_permanent_provider_loss_settles_only_after_safety_depth,client_recovery_background_completion_retires_both_transport_channels' --report_level=detailed --random=20261115
if ($LASTEXITCODE -ne 0) { throw 'Closure and persistence regressions failed' }
```

Keep the short isolated Windows temp directory and fixed random context seed
from the preparation instructions. Retest ordinary DD confirmation/lifecycle,
manual ownership and wallet database behavior when changing the shared callback.
The receive-history case includes ordinary state-update retry after a refused
write, exact Paymaster replay and repair of missing send/receive rows. Recovery
cases retain authority at depth 239, cover failed commit, corrupt witness and
reorg, and settle through frontend/background only at the existing safety depth.

Run Qt functions individually. A colon selects a **data row**, not several test
functions; a combined selector can exit successfully after init/cleanup without
executing a requested case. Verify the named PASS rows, excluding init/cleanup.
These functions cover 25 distinct cases/data rows:

```powershell
$env:DIGIBYTE_QT_TEST_SUITE = 'PaymasterWidgetTests'
$env:QT_QPA_PLATFORM = 'windows'
$env:QT_STYLE_OVERRIDE = 'Fusion'
foreach ($pmFunction in @(
    'paymasterSendControllerClosureFreshness',
    'paymasterSendControllerSnapshotBinding',
    'paymasterClientNewTransferRechecksClosure',
    'paymasterClientCompletionNoticeLifetime',
    'paymasterClientRecipientlessCancellation'
)) {
    $env:DIGIBYTE_QT_TEST_FUNCTION = $pmFunction
    & ./build_msvc/x64/Release/test_digibyte-qt.exe
    if ($LASTEXITCODE -ne 0) { throw "Qt regression failed: $pmFunction" }
}
```

The Core-encoder/controller contract test distinguishes pruned order dismissal
from payment proof and rejects mixed live artifacts, extra actions and fabricated
timestamps. The lost-cancellation-response UI test waits for the queued fresh
observation to finish before asserting editability; it still requires an empty
selected request and all original safety assertions. Its `core_unproven` row
gives a snapshot whose fields all look closed but whose Core `unsigned_closed`
is false; the order must stay open. The other contradiction rows keep the
token and check that a conflicting field still vetoes closure. On the Core
side, `client_session_pages_bound_raw_rows_before_filtering` checks that
summaries never prove closure. It also checks that a detail read proves it with
point reads only, and that a self-recovery record withholds it and demands
attention. `restored_client_sessions_no_longer_prove_unsigned_closure` covers
the client restore marker: no marker for provider-only history, the latest
restore time, closure proven for sessions closed in the backup or created later,
withheld with attention for one closed after the restore, and an unknown marker
version failing closed. Run both with
`--run_test=paymaster_wallet_store_tests/client_session_pages_bound_raw_rows_before_filtering,restored_client_sessions_no_longer_prove_unsigned_closure`.


For current-observation pruning, maintenance history, compose input intent and
shared durable client execution (review `b63b5ccd604fce1b7fdbf8d72c397b8c973ec1be`),
use a freshly built candidate from the repository root, with the short isolated
test temporary directory described above. These focused checks take seconds to
a few minutes; require exit zero and every selected case to pass:

```powershell
$reviewCases = @(
    'paymaster_wallet_store_tests/current_wallet_observation_vetoes_stale_payment_pruning,current_recovery_observation_keeps_fee_and_authority_atomic,final_transaction_observations_handle_mempool_reorg_and_retention,transient_finalization_errors_remain_retryable',
    'paymaster_wallet_identity_tests/finite_carrier_history_survives_reconciliation_restart_and_write_retry,carrier_refill_preserves_multiple_outputs_and_send_history_with_submission,carrier_withdrawal_stale_fee_input_does_not_fence_provider',
    'paymaster_wallet_security_tests/durable_client_final_executor_revalidates_authority_and_replays_exact_payment,client_recovery_result_commit_failure_survives_ttl_and_exact_retry,client_recovery_confirmed_before_first_result_survives_expiry_and_reload,provider_capacity_cache_compaction_outlives_pruned_normal_owner'
)
& ./build_msvc/x64/Release/test_digibyte.exe "--run_test=$($reviewCases -join ':')" --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Current-observation/history/client execution regression failed' }
$env:DIGIBYTE_QT_TEST_SUITE = 'PaymasterWidgetTests'
try {
    foreach ($reviewQtCase in @('paymasterClientComposeInputSelection', 'paymasterClientRestoresOriginalOrderFromNativeStatus', 'paymasterClientFallbackContinues')) {
        $env:DIGIBYTE_QT_TEST_FUNCTION = $reviewQtCase
        & ./build_msvc/x64/Release/test_digibyte-qt.exe
        if ($LASTEXITCODE -ne 0) { throw "Qt compose/replay regression failed: $reviewQtCase" }
    }
} finally {
    Remove-Item Env:DIGIBYTE_QT_TEST_FUNCTION, Env:DIGIBYTE_QT_TEST_SUITE
}
```

Use the Windows platform for these modal dialog cases. Also run the adjacent
checkpoint, ordinary DGB/DD selection/history and wallet database selections in
this guide. The pruning fixtures use mined active block anchors with injected
signed wallet finals; their block associations are synthetic. The callback-lag
case disconnects the active tip while wallet notifications are held back. This
does not establish a complete startup/payment-network reorg. The finite history
test uses the existing synthetic maintenance relay adapter. Client executor cases
use mined inputs and ordinary node preflight; they cover clock rollback and typed
local fee-policy rejection before preflight and between insertion and broadcast,
followed by exact relay without new authority. The exact stempool
observation fixture inserts pool entries explicitly and checks presence, removal
and witness mismatch; it is not a Dandelion propagation test. Complete clean
Windows/Linux builds, functional reorg/payment scenarios, sanitizers and Tidy
remain the separate [operator gates](#windows-build-from-powershell).

For provider-only closure, independent lock owners, client history repair and
carrier headroom, rebuild the changed sources and direct consumers, including
shared-wallet consumers after wallet layout changes. From the repository root,
run this focused native selection with isolated test data. Runtime is seconds
to a few minutes; require exit 0 and no failed selected cases:

The operator's clean Windows rebuild uses the configured dependencies and static
Qt installation from [the MSVC guide](../build_msvc/README.md), in an x64 developer
shell at the repository root:

```powershell
msbuild build_msvc\digibyte.sln -target:Rebuild -property:Configuration=Release -property:Platform=x64 -maxCpuCount:2 -verbosity:minimal
if ($LASTEXITCODE -ne 0) { throw 'Clean product rebuild failed' }
```

This is a full product build (minutes or longer), including wallet allocation
sites affected by `sizeof(CWallet)`. Require exit 0 before using those binaries
for the native and functional commands below. Isolated partial links do not
replace this operator check.

```powershell
$authorityCases = @(
    'paymaster_provider_tests/carrier_headroom_respects_fee_cap_and_shared_capacity,full_carriers_do_not_supply_new_payment_capacity',
    'paymaster_wallet_identity_tests/capacity_skips_full_carriers_and_preserves_bound_replay,carrier_withdrawal_respects_new_manual_source_lock,dgb_rebalance_respects_new_manual_source_lock',
    'paymaster_wallet_security_tests/provider_unsigned_close_preserves_bindings_and_is_atomic,provider_user_only_deadlines_close_and_prune,provider_user_only_recovery_expiry_is_atomic_and_cannot_resurrect,provider_final_commit_spends_budget_atomically,provider_recovery_pruning_is_bounded_and_preserves_signed_records,normal_submit_classifies_peer_payload_and_local_authority',
    'paymaster_wallet_store_tests/provider_quote_cancellation_rejects_client_session_without_releasing_pool,provider_quote_expiry_requires_authenticated_provider_evidence,digidollar_manual_and_paymaster_locks_preserve_each_owner,client_reservation_distinguishes_internal_and_manual_dd_locks,legacy_ambiguous_lock_record_is_preserved_as_manual,unknown_lock_owners_fail_closed_without_releasing_reservations,client_history_*',
    'paymaster_wallet_psbt_tests/new_signature_locks_follow_validated_asset_roles,wallet_with_both_keys_signs_only_requested_role,provider_execution_firewall_revalidates_durable_authority,v5_provider_commit_preserves_exact_signed_authority',
    'digidollar_wave17_spendability_tests/dd_selection_distinguishes_internal_protection_and_manual_veto',
    'digidollar_mint_cleanup_tests/mint_cleanup_preserves_independent_manual_and_legacy_lock_ownership,unlock_all_removes_manual_veto_without_removing_internal_dd_protection,lockunspent_rpc_changes_only_manual_dd_lock_ownership'
)
& ./build_msvc/x64/Release/test_digibyte.exe "--run_test=$($authorityCases -join ':')" --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster closure/locks/history/carrier regression failed' }
```

Use the same Boost selection with a rebuilt `./src/test/test_digibyte` on Unix.
The synthetic store cancellation/expiry fixtures reject client-side or
unauthenticated evidence; the security fixtures prove authenticated USER-only release, write/commit
rollback, negative/future evidence handling, restart/pruning and a stale recovery
final losing to expiry, restore quarantine, and exact rejection replay. Lock cases distinguish DD protection from a manual veto
at reservation and signing. History cases require an observed exact payment and
preserve unrelated rows. Carrier cases cover fee caps 1/99/uncapped, aggregate
recovery, a full first candidate and exact bound-proof replay after policy change.

With rebuilt daemons/CLI and the configured functional dependencies described
under [Functional selection](#functional-selection), also run:

```powershell
python test/functional/test_runner.py --jobs=1 wallet_paymaster_locks.py
if ($LASTEXITCODE -ne 0) { throw 'Paymaster manual-lock functional regression failed' }
```

This functional check takes minutes and requires exit 0 with no failed variants.
It exercises real RPC manual lock/unlock, DD and DGB readiness/signing and reload;
native fixture results do not replace it.

For the missing-ledger, saved Onion-arrival, announcement-size, client-recovery
cleanup and pool-history lookup corrections, rebuild the affected sources and
direct consumers, then run this selection from the repository root with isolated
test data. `due_client_recovery_expires_without_waiting_for_the_tip_pass`
covers the on-demand expiry that `cancel_to_self` applies before the paged
tip pass reaches a recovery. The service hook itself has no separate test.
`committed_checkpoint_intent_refuses_manual_lock_and_flag_changes` covers the
manual-lock and wallet-flag fence while an advanced checkpoint intent awaits
replay, including DD protection and the in-memory flags after a refusal.
`committed_checkpoint_intent_replay_keeps_later_digidollar_protection` covers a
DD lock and unlock on captured rows in that window: replay keeps the DD owner,
applies the other owners, and still refuses any other owner change.
Runtime is seconds to about one minute; require exit 0 and no failed
selected cases:

```powershell
$reviewCases = @(
    'paymaster_wallet_identity_tests/policy_setters_never_initialize_over_unreadable_accounting,pool_history_queries_follow_protected_sources_not_wallet_size,announcement_builder_rejects_large_admission_parents_before_publication,finite_setup_admits_after_full_terminal_history_without_recurring_approval,finite_setup_authority_and_history_commit_atomically,partial_dgb_refill_funds_whole_slots_and_preserves_recovery,partial_carrier_refill_preserves_whole_slots_and_admission_priority,carrier_withdrawal_respects_new_manual_source_lock,dgb_rebalance_respects_new_manual_source_lock,client_limits_reject_corrupt_and_unknown_disk_versions',
    'paymaster_wallet_security_tests/provider_high_privacy_recovery_uses_saved_arrival_observation,provider_recovery_pruning_is_bounded_and_preserves_signed_records,expired_unsigned_provider_recovery_history_is_compacted_atomically,client_recovery_confirmed_before_first_result_survives_expiry_and_reload,client_recovery_mempool_final_without_result_retries_exact_authorization,committed_checkpoint_intent_refuses_manual_lock_and_flag_changes,committed_checkpoint_intent_replay_keeps_later_digidollar_protection',
    'paymaster_wallet_store_tests/expired_client_recoveries_are_pruned_without_erasing_replacement,due_client_recovery_expires_without_waiting_for_the_tip_pass,historical_self_recovery_reconciliation_is_idempotent_and_reorg_safe',
    'paymaster_directory_tests/announcement_wire_size_and_name_are_bounded_before_intake',
    'paymaster_wire_tests/direct_arrival_observation_survives_peer_disconnection',
    'paymaster_transport_tests/channel_handler_retains_onion_forwarding_origin_after_disconnect,channel_authentication_rejects_two_leg_bip324_relay,channel_handler_withholds_all_requests_until_authenticated',
    'paymaster_application_tests/maintenance_inventory_pruning_preserves_spends_releases_and_atomic_history',
    'walletdb_tests/walletdb_readkeyvalue,walletdb_read_write_deadlock',
    'wallet_tests/ComputeTimeSmart,ListCoinsTest,BasicOutputTypesTest,WatchOnlyPubKeys',
    'digidollar_wave17_spendability_tests'
)
& ./build_msvc/x64/Release/test_digibyte.exe "--run_test=$($reviewCases -join ':')" --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster accounting/transport/history regression failed' }
```

These cases distinguish absent accounting from fresh enrollment, preserve finite
setup history, deny both automatic refills over missing accounting, retain trusted
Onion observations after disconnect and defer unknown observations. They exercise
the publisher and exact 64 KiB receiver boundary, name limits before allocation,
atomic unsigned-client cleanup with a newer request locator, retained signed
recovery and legacy reconciliation. The 1,000-transaction wallet case counts
history reads on a warm candidate index and shares one observation with coin
selection; aborts and unsupported history remain fail-closed. Keep the existing
pool-history reorg, manual-lock and ordinary DGB/DD/database cases in this run.
Clean product, Qt, functional, cross-platform and sanitizer checks remain the
separate operator selections below; a partial native link does not establish them.

For the pool-history, parser-allocation and missing-result completion changes,
rebuild the affected objects and run this focused selection. Require exit 0
and no failed selected cases (runtime: about one minute on Windows):

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_application_tests/maintenance_inventory_pruning_preserves_spends_releases_and_atomic_history,provider_readiness_requires_matching_wallet_and_index_tip:paymaster_protocol_tests/wire_vector_counts_fail_before_element_allocation:paymaster_wallet_store_tests/alternative_recovery_capacity_candidate_is_durable_and_non_authorizing,v5_alternative_recovery_capacity_candidate_is_non_authorizing,conflicting_capacity_proofs_are_evidence_and_block_provider,background_maintenance_pages_terminal_history_and_reuses_final_index,client_tip_reconciles_payment_without_provider_reply:paymaster_wallet_security_tests/client_recovery_permanent_provider_loss_settles_only_after_safety_depth,client_recovery_confirmed_before_first_result_survives_expiry_and_reload:paymaster_wallet_identity_tests/recurring_maintenance_conflict_reversal_survives_restart_atomically,unreadable_paymaster_locks_fail_closed_for_coin_selection,paymaster_input_scan_reuses_pool_without_cross_scan_cache' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster pool/parser/recovery regression failed' }
```

This reaches 300 cumulative outputs with 20 live entries; spent withdrawal
source pruning/reorg restoration; protected source before-images when retirement
and pruning share a transaction; retained releases, history rollback and future
row/marker rejection including re-enrolment; 25,000 empty slots and nested count limits before allocation with
V5/V6 byte round trips; real automatic-start paging; both capacity callers with
write/commit failures and recovery resource corruption. Recovery observation
retains authority at 239 confirmations and after a disconnect, rejects altered
witnesses, rolls back failed commits, then settles through public refresh at
240 confirmations without a provider result. Require separate recovery/payment
status, spent recovery fee, released original fee and idempotent tombstone replay.
In the reverse race the original final beats a USER-signed recovery: refresh
still reports the failing recovery result while the session is open, then
completes it at 240 confirmations as paid, with the recovery fee released and
the original fee spent. Keep incoming signed-result retention and ordinary DGB/DD balance/selection,
manual-lock and database regressions in the adjacent selection.

For Qt use the filters below with `paymasterSendControllerClockAndEffects`,
`paymasterSendControllerRecoveryReview`, `paymasterClientRecoveryExpiryIsFailClosed`,
`paymasterSignedRecoverySurvivesQuoteExpiry`, `paymasterClientReviewCancellation`,
`paymasterSendControllerCancellationAndWalletChange`,
`paymasterSendControllerAuthorizationAndLostReply` and
`paymasterClientDelayedCallbackIgnoresWalletClose`. The expiry checks accept
cleanup lag while denying unsigned signing, retain signed resumability and
observation, and still reject contradictory signed cleanup. Controller effects
bind exact parameters and generations; cancellation needs a fresh capability.

For the maintenance-release, missing recovery-result, pruning-cache, archive
and provider completion fixes, run these focused regressions after compiling
the changed production and test sources:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_application_tests/withdrawal_preview_replacement_preserves_independent_signed_evidence:paymaster_wallet_security_tests/client_recovery_confirmed_before_first_result_survives_expiry_and_reload,client_recovery_mempool_final_without_result_retries_exact_authorization:paymaster_wallet_finance_tests/transfer_finance_authenticates_expired_and_conflicted_history,provider_commit_candidates_and_successor_work_stay_bounded_after_archive_growth' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster release/retry/cache regression failed' }
$env:DIGIBYTE_QT_TEST_SUITE = 'PaymasterWidgetTests'
$env:DIGIBYTE_QT_TEST_FUNCTION = 'paymasterProviderCommandLocksPages'
& ./build_msvc/x64/Release/test_digibyte-qt.exe
if ($LASTEXITCODE -ne 0) { throw 'Paymaster completion cleanup regression failed' }
Remove-Item Env:DIGIBYTE_QT_TEST_FUNCTION, Env:DIGIBYTE_QT_TEST_SUITE
```

Require unchanged database rows on denied release and failed writes, complete
wallet evidence beyond a history page, exact recovery retry after expiry or
mempool admission, and rejection of changed final witnesses. Local observation
alone must not fabricate a provider result or spend the client fee reservation.
Pruning must preserve immutable finance totals and pending work in a warm cache,
with aborted deletion and cold reconstruction checked separately. Archive
coverage requires one cold commit lookup followed by repeated warm point reads,
commit/abort/erase consistency, read-failure rejection and bounded live-session
successor repair. Qt coverage throws from both result and error handlers after
queuing a continuation, and during wallet change and widget destruction; require
restored controls, discarded continuations and a successful explicit fresh read.
Also run the neighboring finance, maintenance-cancellation, successor, recovery
archival/reorg, manual-lock, ordinary database and DD spendability selections.

For service scheduling, shared client budget observation, dialog lifetime,
compact finance integrity and bounded background scans (AP1–AP5), run on a
freshly built executable from the repository root:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_provider_tests/client_fee_budget*:paymaster_application_tests/provider_pending_setup_continues_admitted_work_only,client_fee_observation_and_rpc_reject_free_offer_above_daily_limit:paymaster_wallet_store_tests/background_maintenance_pages_terminal_history_and_reuses_final_index:paymaster_wallet_finance_tests/warm_reports_detect_missing_time_and_day_records_without_full_scans:paymaster_wallet_security_tests/automatic_pending_setup_processes_valid_signed_payment' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster AP1-AP5 regression failed' }
$env:DIGIBYTE_QT_TEST_SUITE = 'PaymasterWidgetTests'
foreach ($paymasterQtCase in @('paymasterSendControllerAuthorizationAndLostReply', 'paymasterSendControllerCancellationAndWalletChange', 'paymasterSendControllerClosureFreshness', 'paymasterSendControllerRecoveryReview', 'paymasterSignedRecoverySurvivesQuoteExpiry', 'paymasterClientRecoveryExpiryIsFailClosed', 'paymasterClientCompletionNoticeLifetime', 'paymasterClientFallbackContinues', 'paymasterClientReviewCancellation')) {
    $env:DIGIBYTE_QT_TEST_FUNCTION = $paymasterQtCase
    & ./build_msvc/x64/Release/test_digibyte-qt.exe
    if ($LASTEXITCODE -ne 0) { throw "Paymaster Qt regression failed: $paymasterQtCase" }
}
Remove-Item Env:DIGIBYTE_QT_TEST_FUNCTION, Env:DIGIBYTE_QT_TEST_SUITE
```

The signed-payment fixture pays DigiByte's normal relay fee while finite setup
remains pending; require one durable exact commit and unchanged replay bytes.
Budget coverage compares observation against actual admission after policy
tightening, at/over the limit, with zero fees and clock rollback/aging. The RPC
fixture checks rejected free offers and status against the same liabilities.
The Qt case denies retry after a lost reply until a fresh snapshot and exercises
wallet rebinding/widget deletion during a warning. Background coverage uses 1,025
terminal client sessions, raw row/byte counts, independent progress, failed-page
restart and one cold index reconstruction followed by repeated narrow lookups.
The finance case corrupts a structurally readable summary and requires an
unavailable compact observation before repair, without a full scan in that read.
The Qt selection takes several minutes on Windows. Cancellation cases wait for
queued observations and require an explicit fresh capability after an
unstructured error; error text alone must not authorize an unsigned release.
Also rerun the neighboring expiry, exact-final/reorg, recovery archival,
manual-lock, checkpoint and ordinary wallet database selections below. Complete
product/functional/platform builds remain operator checks; partial links with
retained dependencies establish only the selected local test evidence.

For the AP1–AP6 persistence/replay follow-up, run the following on a freshly
built native executable. These are bounded selections (normally under a minute
for the first command), with exit 0 and no failed/skipped selected cases as the
success criterion. The broader commands below cover neighboring behavior.

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_identity_tests/policy_setters_never_initialize_over_unreadable_accounting,carrier_refill_fences_only_after_exact_construction,finite_setup_revocation_survives_refill_pruning_and_reopen:paymaster_wallet_store_tests/client_attempt_artifacts_and_authorization_are_append_only_and_atomic,client_session_pages_bound_raw_rows_before_filtering,client_view_unsigned_authority_failure_returns_no_actions:paymaster_application_tests/client_selection_pair_survives_replay_and_rejects_changed_callers,client_order_replay_uses_persisted_terms_and_existing_hash:paymaster_wallet_security_tests/checkpoint_native_journal_repairs_only_adjacent_exact_commit_gaps,checkpoint_pending_native_operation_survives_restart' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster persistence/replay regression failed' }
```

The read-failure fixture refuses both reads and existence probes while writes
remain possible; assert unchanged budgets, active pool entries and checkpoint.
Native maintenance covers a failed `WriteTx` with a surviving in-memory entry,
failed accounting, reopen, exact signed bytes/history, protected ordinary fee
inputs, abandoned/conflicted wallet states, tampered/future journals and stale
clones. Checkpoint tests separately
exercise adjacent pending and completion commit gaps, while the legacy pending
marker continues to block. Client cases retain closed acceptance history, release
expired unsigned fees, reject unreadable independent authority and changed or
omitted saved selection pairs, and retain version-1 order readability without
inventing new selection permission. Session paging asserts raw row/byte bounds,
empty filtered pages, conservative reused-input summaries and no global recovery
scan in the list path. Detailed views still require the complete evidence proof.

Run Qt functions `paymasterClientRestoresOriginalOrderFromNativeStatus`,
`paymasterClientMultipleRestartSessionsRequireSelection`,
`paymasterClientSessionDiscoveryFailures` and `paymasterClientSessionActionMatrix`
using the environment filters above. These cover preserved preferred pairs,
empty intermediate pages before session selection, malformed cursors/responses,
wallet detachment and the unchanged detail-action firewall.

Full product/release verification remains an operator job. From the repository
root in the configured Visual Studio developer shell, with dependencies and
static Qt prepared as in [the MSVC guide](../build_msvc/README.md), run:

```powershell
msbuild build_msvc/digibyte.sln -target:Rebuild -property:Configuration=Release -maxCpuCount:2 -verbosity:minimal
if ($LASTEXITCODE -ne 0) { throw 'Clean product rebuild failed' }
```

This is a long build (minutes to hours); require exit 0 and newly produced
daemon, wallet, native-test and Qt-test artifacts. Then execute the functional,
ordinary-wallet and platform/sanitizer matrices in this runbook. Isolated local
links and syntax checks do not substitute for those results.

Run these focused regressions with a freshly linked candidate. Use a short
isolated `TEMP`/`TMP` as described above; all wallets/funds are test fixtures.

For maintenance execution, capacity replay cleanup and shared status/finance
boundaries, use these bounded selections (each returns exit zero with no failures):

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_identity_tests/carrier_withdrawal_respects_new_manual_source_lock,dgb_rebalance_respects_new_manual_source_lock,retirement_execution_rechecks_saved_configuration_without_transport_guard,carrier_withdrawal_stale_fee_input_does_not_fence_provider,carrier_refill_fences_only_after_exact_construction,partial_dgb_refill_funds_whole_slots_and_preserves_recovery,partial_carrier_refill_preserves_whole_slots_and_admission_priority,accepted_legacy_finite_setup_executes_across_journal_migration,finite_setup_*:paymaster_wallet_psbt_tests/shared_bip86_control_signer_binds_prevout_script_and_digest:paymaster_wallet_finance_tests/transfer_finance_*' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster maintenance/finance regression failed' }
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_store_tests/provider_capacity_pages_bound_scanned_rows_and_bytes:paymaster_wallet_security_tests/provider_capacity_cache_compaction_outlives_pruned_normal_owner,provider_capacity_replay_cleanup_is_bounded_and_restarts_after_failure,expired_unsigned_provider_recovery_history_is_compacted_atomically,provider_recovery_pruning_is_bounded_and_preserves_signed_records,provider_confirmed_recovery_archives_only_after_reorg_safety_depth,client_recovery_quote_intake_retains_local_failures_and_retries_before_signing' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster capacity/recovery regression failed' }
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_types_tests/direct_endpoints_require_supported_network_and_explicit_port:paymaster_client_tests/candidate_builders_exclude_unsupported_endpoints:paymaster_directory_tests/rejects_unsupported_and_portless_advertised_endpoints:paymaster_sponsorship_tests/restricted_descriptor_cannot_restore_an_unsupported_route:paymaster_transport_tests/unsupported_endpoints_never_enter_connection_queue:paymaster_protocol_tests/recovery_response_*:paymaster_application_tests/provider_lifecycle_observation_matches_runtime_intent_without_authorizing_work' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster endpoint/lease/status regression failed' }
```

The capacity cases retain pool, fee and owner evidence across compaction,
restart and failed writes/commits; only the archive case proves the real
240-confirmation transition. The recovery intake case reaches the actual wallet
service with a valid chain-backed response and preserves unsigned authority on
local errors. Finance fixtures include authentic quote and final witnesses and
exercise missing and existing prior events at all three event ingress paths.
The lifecycle matrix observes locked/unlocked, disabled, one-shot/autostart,
manual/running and persisted worker states without changing authority.
Run `wallet_paymaster_operator.py` from the functional selection below to compare
both actual RPCs through one-shot waiting, persistent pause, lock and reload.
These focused cases do not replace clean builds or the functional matrix.

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_identity_tests/carrier_refill_fences_only_after_exact_construction,carrier_refill_preserves_multiple_outputs_and_send_history_with_submission,carrier_withdrawal_stale_fee_input_does_not_fence_provider,direct_submit_holds_stop_exclusion_through_processing:paymaster_application_tests/client_order_replay_uses_persisted_terms_and_existing_hash,created_payment_resume_selects_original_unreserved_wallet_inputs:paymaster_recovery_chainstate_tests/exact_final_proof_requires_canonical_preflight,known_final_reconstructs_spent_prevouts_without_new_spending_authority' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster review follow-up regression failed' }
```

On Unix use the corresponding fresh `./src/test/test_digibyte` binary.
For Qt, select `paymasterClientRestoresOriginalOrderFromNativeStatus` through
the suite/function environment variables described above. It checks actual
wallet-record/native-status/RPC-serializer data against the Qt replay parameters
and canonical request hash. It does not mock a successful canonical guard.
The CREATED payment regression reaches the production input-selection helper with
real confirmed wallet DD outputs and newly received funds. It checks exact
original inputs for ordinary payments and sweeps, ordinary locks and another session's reservation; it is not a
complete signed/network payment test.

For setup generation, early replay, disabled broadcasting and bounded strings,
run this additional focused selection on the freshly built native executable:

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_identity_tests/finite_setup_*,setup_generation_and_journal_versions_fail_closed:paymaster_application_tests/client_replay_conflicts_precede_preparation_and_preserve_reservations,created_payment_resume_selects_original_unreserved_wallet_inputs:paymaster_wallet_security_tests/automatic_pool_funding_requires_broadcast_before_side_effects,saved_maintenance_is_not_a_broadcast_observation:paymaster_wire_tests/request_id_lengths_are_bounded_before_allocation,capacity_request_encoding_retains_v5_v6_layout' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster authority/replay/broadcast/parser regression failed' }
```

The setup cases exercise revocation after pruning/reopen/clock rollback, bounded
finite admission, atomic failure and missing/future records. Synthetic refill
accounting fixtures use `PaymasterBroadcastChain` to capture exact submissions
while forwarding other chain operations; mocked relay acceptance does not prove
real mempool validity. Their slot, budget, history and checkpoint assertions remain.
For Qt select `paymasterClientTerminalObservationFollowsWalletSignals`,
`paymasterClientNewTransferRechecksClosure` and
`paymasterClientCompletionNoticeLifetime`. These cover actual wallet tip-hash
signals without balance changes, coalescing, fresh closure and modal lifetime/reorg
boundaries. Use the Windows platform for tests displaying themed native dialogs;
the minimal plugin is not evidence for those dialog paths.

The checkpoint tests exercise both harmless pre-commit rejection and retained
post-commit uncertainty. The direct-submit barrier test checks the actual work
guard while processing is paused, not merely a wait on the wallet mutex. The
`paymaster_wallet_security_tests/provider_final_commit_spends_budget_atomically`
regression also replays the exact saved user PSBT through the public facade with
stopped, absent and disabled managers after persistent stop. It checks the locked
wallet, identical final/result bytes, accounting and complete database contents.
The historical-proof test obtains evidence from canonical local observation;
`addUnchecked` is its pool fixture, not evidence of ordinary pool acceptance.
Current complete product/platform/sanitizer gates remain separate.

Run `paymaster_wallet_security_tests/provider_confirmed_recovery_archives_only_after_reorg_safety_depth`
for a mined provider recovery at 239/240 confirmations, a pre-archive reorg,
atomic archive failure/retry, released admission capacity, exact replay, finance
reconstruction and damaged archive records. This checks bounded active history;
the retained signed evidence still occupies disk space.

### Independent review regressions

For the provider-conflict, late-result, successor and deadline corrections, run
from the repository root with freshly built current test binaries (isolated
wallets; seconds to a few minutes; require exit 0):

```powershell
& ./build_msvc/x64/Release/test_digibyte.exe '--run_test=paymaster_wallet_security_tests/provider_conflict_proof_requires_exact_active_chain_input_and_safety_depth,provider_conflict_closure_preserves_budget_locks_and_native_checkpoint_recovery,client_refresh_accepts_late_payment_without_execution,client_refresh_accepts_late_recovery_without_execution,provider_user_authorization_honors_exact_reserved_safety_binding,provider_first_acceptance_obeys_exclusive_capacity_deadline,provider_confirmed_recovery_archives_only_after_reorg_safety_depth' --report_level=detailed
if ($LASTEXITCODE -ne 0) { throw 'Paymaster conflict/result/deadline regressions failed' }
```

The conflict cases cover foreign winning transactions, originals missing from
mapWallet, exact ancestor dependencies, depth 239/240, disconnect/reconnect,
immutable authority/witness/Merkle binding, malformed/future/oversized persisted
proofs, cursor cache eviction and partial indexed-parent progress. Full inventory
settlement must preserve spent budgets/manual locks and terminal lost-output
history. Native tests include distinct execution/ledger IDs, a mixed two-leg
retirement, fair legacy reconciliation and failed intent/final checkpoint commits
followed by wallet reopen. Pair these with `checkpoint_*`, ordinary DB/lock and
maintenance/finance tests; a proof-only unit pass does not certify settlement.
The mined recovery case also verifies reversible invalidation and compacted
INVALIDATED history repair after exact reconfirmation, including commit rollback.

Late-result cases invoke the real refresh facade after both deadlines, fail the
receipt commit, pass inbox TTL, retry/reopen and require durable receipt before
ACK without signing, wallet insertion or broadcast. Quote-boundary tests keep
capacity valid longer than the quote, reject fresh acceptance exactly at expiry
and preserve a timely identical receipt's retry. The separate capacity-deadline
case reverses those deadlines to retain independent capacity boundary coverage.
Qt regression functions are
`paymasterSendControllerClockAndEffects`,
`paymasterPreparationClockStartsWithFirstReply` and
`paymasterClientTimeoutKeepsObserving`; also run maintenance cancellation and
ordinary DGB/DD send/coin-control checks with the selection rules below.
Complete clean builds, full functional/platform, Tidy and sanitizer profiles
remain separate operator gates described in this runbook.

From the repository root after a current build, run the narrow native cases with
the [unit-test selection](#unit-and-qt-selection) syntax:

- `paymaster_wallet_security_tests/durable_client_final_executor_revalidates_authority_and_replays_exact_payment`:
  hold real index notifications while confirming the final and after a same-height
  reorg; require a retry with unchanged rows/reservations until index repair.
- `closed_provider_quote_is_not_offered_again` and
  `locked_provider_replays_exact_artifacts_but_cannot_admit_new_capacity` in that
  suite: accepted user authorization may be closed before provider signing;
  closed/damaged quotes are not offered; locked exact replay creates no authority.
- `provider_history_observation_bounds_raw_pages_and_tracks_committed_changes`,
  `provider_drain_observation_waits_for_client_history_and_reloads_candidates`,
  both provider-history quota cases and the confirmed-recovery archival case:
  incomplete pages wait, committed deltas/abort/reload retain correct coverage,
  and the combined 8192-entry limit and safety depth remain enforced.
- `paymaster_setup_tests`: CLI wallet inventory, declined/concurrent loading,
  lost load replies and read-only status alongside existing setup/consent rules.

Qt selections use `DIGIBYTE_QT_TEST_SUITE=PaymasterWidgetTests` and
`DIGIBYTE_QT_TEST_FUNCTION=paymasterClientAvailableDgbControlsAutomaticBinding`.
Pair it with `paymasterClientFundingBalanceChanges`,
`paymasterClientAutomaticDgbRequiresExplicitSelection` and
`paymasterClientRestoresOriginalOrderFromNativeStatus`. Ordinary regressions are
`WalletTests::{walletTests,dgbBalanceBreakdown,sendValidationExplainsInvalidFields}`
and `DigiDollarWidgetTests::{mintWidgetPreservesEncryptedWalletUnlockFlow,mintValidationUpdatesOnBalanceChange}`;
set each function name separately. Pool/manual locks must leave ownership intact,
preserve selected offers, refresh Send eligibility and distinguish unknown funds.
Corruption fixtures restore the exact injected raw row before normal cleanup;
the normal pool API must still refuse to overwrite unreadable safety state.

The approved Mint follow-up extends `mintValidationUpdatesOnBalanceChange` to
check initial unknown, protected/manual locks, known zero, corrupt availability,
wallet switching and model destruction. Ownership remains known; an unknown
snapshot must pause Mint without changing database rows or descriptor indexes.
`mintWidgetPreservesEncryptedWalletUnlockFlow` also loses availability during
accepted unlock after both confirmations and requires relocking without a mint.
Pair these with `privacyMintMaskTests`, `mintWidgetTests`,
`mintWidgetUsesChainParamMintLimits`,
`mintWidgetRejectsUnsupportedWalletBeforeConfirmation`,
`ddTabRefreshesBalancesOnWalletSignal`, and the tier combo/ratio functions in
`DigiDollarWave19WidgetTests`. Recompile direct Mint allocation/value consumers
and its generated MOC after the optional snapshot changes class layout.

For the migrated Paymaster callers, run
`paymasterClientLiveSendProgressesAcrossAsyncPhases:auto_cancel` and `:auto_prepare`
and all rows of `paymasterClientOfferSearchRequiresBalance`. The zero-DGB fixtures
must establish known zero with real manual locks rather than use an unpolled
unknown snapshot. Releasing fee-coin manual locks during preparation must retain
the original request.

The operator functional follow-up, using a freshly built changed daemon and CLI,
is a multi-minute isolated Regtest run:

```powershell
# Working directory: repository root; requires the current daemon and CLI.
python test/functional/test_runner.py --jobs=1 'wallet_paymaster_rpc.py --descriptors'
```

Require exit 0 and the provider-attempt cancellation veto after provider signing,
with unchanged financial state. Complete product builds, functional matrices,
sanitizers and platform checks use the existing sections above; focused partial
links do not replace those gates.

## Coverage map

Paths below are relative to `src/test/`, `src/wallet/test/`, `src/qt/test/` or
`test/functional/` as applicable. Qt coverage is in `paymasterwidgettests.cpp`
unless another suite is named. Test names describe coverage, not executed passes.

| Invariant / behavior | Main test locations |
|---|---|
| Amounts, exact fees, manifests and signatures | `paymaster_types_tests.cpp`, `paymaster_txbuilder_tests.cpp`, `paymaster_psbt_tests.cpp`; `client_authorization_rejects_invalid_amounts_before_arithmetic` covers rehashed/serialized negative and extreme operands in both fee modes. Wallet PSBT tests compare carrier boundaries and exact independently reconstructed fee outputs against the shared amount rule. Wallet security suites retain exact artifact-conflict, coherent invalid-sighash and manifest-only error cases. |
| Channel proof and bounded admission | Protocol/wire/transport/admission suites; `p2p_paymaster.py`, `p2p_paymaster_connection_capacity.py`. |
| Nonfinancial diagnostics | Transport `diagnostic_*`; `rpc_paymaster_endpoint.py` tests TCP/SOCKS5 isolation and no authentication; Qt `paymasterDiagnosticCommands`, `paymasterDiagnosticRefreshAndPrivacy`, `paymasterNodeConnectionEditor`. Local proxy coverage is not public Tor evidence. |
| Selection, fee/privacy limits and failover | Client comparator cycle permutations/strict-order properties; directory/reputation suites; `wallet_paymaster_offer_selection.py`, `wallet_paymaster_failover.py`. |
| Aggregate recovery amounts | Types `recovery_fee_is_deducted_from_aggregate_inputs`, client `recovery_offers_price_aggregate_inputs_and_preserve_transfer_limits`, recovery `recovery_preserves_large_principal_with_bounded_return_outputs`: fee deduction at the ordinary output boundary and above it, bounded split outputs and unchanged ordinary-payment limits. |
| Late confirmed recovery | Chainstate `known_final_reconstructs_spent_prevouts_without_new_spending_authority` and wallet security `client_recovery_confirmed_before_first_result_survives_expiry_and_reload`: exact spent inputs, full witness, expiry, failed commit, same-result replay and reload. |
| Current pool and maintenance state | Application `pool_refresh_uses_current_reservations_instead_of_caller_snapshot`, `concurrent_replenishment_retains_one_current_budget_plan`, `maintenance_history_*`: stale snapshots, concurrent budget planning, bounded continuation, deferred signatures, rehash, unnotified insertion, deletion and ambiguous matches. |
| Finance derivation integrity | Wallet finance `finance_rebuild_*`, `finance_derived_repair_failed_commit_preserves_sources_and_guard`, `warm_reorg_cannot_acknowledge_missing_transaction_index_rows`, `warm_report*`, `warm_reports_detect_missing_time_and_day_records_without_full_scans`: source-preserving derived repair, unknown versions, failed commit, missing rows and bounded warm reports. `failed_signed_maintenance_remains_open_in_finance_status` retains unresolved signed work. |
| Uncertain recovery and explicit DGB selection | Qt `paymasterClientRecoveryErrorKeepsObserving`, `paymasterClientAutomaticDgbRequiresExplicitSelection`, `paymasterFinanceRetainsUnresolvedMaintenance`: same-request read-only polling after structured errors, no automatic resubmission, explicit Own DGB selection and retained open work. |
| Exact authorization and same-ID retry | Wallet service/store/security suites, including `client_saved_quote_authentication_precedes_new_authority`: corrupt persisted quote signatures cannot gain acceptance or pass the signing gate; exact retries and historical final validation remain valid. Application tests preserve historical Restricted request bindings without renewing authority. `wallet_paymaster_rpc.py`, `wallet_paymaster_provider.py`: lost replies, replay, unsigned/signed cancellation, work exclusion; accepted high-/low-level retries reject changed fee caps, attempt limits and preferred offers while unchanged retries survive stricter current policy. |
| Inbound rejection versus local uncertainty | Identity `unknown_recovery_submit_is_consumed_before_normal_work`; security submit/recovery/quote classification fixtures; recovery `submit_payload_firewall_preserves_full_chain_validation`. `wallet_paymaster_reorg.py` consumes a conflicting quote request and rejects an unknown recovery over authenticated v2 channels, verifies unchanged balances/pools/budgets, then completes and reconfirms a real payment without duplicate finance events. |
| Persisted read errors and action gating | Store `client_view_*`, `session_payment_snapshot_*`, status-getter and result-read cases cover corrupt/future records, unreadable/latest-attempt terms, valid unquoted fallback, dangling recovery indexes, full result binding/signature checks, structured get/list/resolve errors, retained result messages and unchanged protected state. Security recovery-read cases reach the application operations through their normal readiness gates. |
| Client result durability | Store `client_result_artifact_failure_retains_incoming_message` covers early damaged quote, PSBT, capacity and redundant template bindings across enqueue/TTL pruning; `client_result_retention_requires_accepted_current_identity_binding` exercises both result types with future manifests, absent acceptance and invalid request/session/provider/commit/genesis/signature bindings. Retention alone changes no wallet authority or funds. `client_result_local_write_failure_retains_incoming_message` injects begin/write/commit failures and retries the same signed result; `client_final_preflight_failure_retains_incoming_message` retains exact final bytes on local preflight failure. `client_observed_payment_retires_result_only_after_durable_confirmation` covers local write/commit failure retention, foreign-request isolation, terminal response cleanup, damaged final artifacts and lost current confirmation; local completion never accepts the incoming remote status. `client_result_corrupt_predecessor_retains_incoming_message` covers readable but unauthenticated predecessor sequences, signatures and bindings. Security `client_recovery_result_commit_failure_survives_ttl_and_exact_retry` uses mined inputs and real signatures, corrupts local recovery bindings/signatures and fails the final DB commit; the original result survives both TTLs and is retried through ordinary mempool validation without a second fee charge. Forged remote signatures remain rejectable with intact local authority. Wire `manager_authenticated_results_survive_failed_scope_and_delayed_pruning` covers both result types, enqueue/replay pruning and queue-incarnation checks. |
| Provider finalization and index progress | Security `provider_final_commit_spends_budget_atomically` freezes the validation queue and advances the tip after commit. Exact commit recovery must complete before queue release, preserve the spent budget and permit accounting-neutral replay; the test releases the queue on the blocking negative path so teardown can finish. `wallet_paymaster_provider.py` also advances the tip during an automatic submit. |
| Provider-only unsigned closure | Security `provider_unsigned_close_preserves_bindings_and_is_atomic`, `provider_user_only_deadlines_close_and_prune` and `provider_user_only_recovery_expiry_is_atomic_and_cannot_resurrect`: authenticated USER-only normal/recovery deadlines, exact provider release, independent corrupt/future evidence, rollback, restart/pruning and refusal of stale final commits after closure. Client signed authority and committed provider finals remain protected. |
| Manual, DD and Paymaster lock ownership | `wallet_paymaster_locks.py` checks DGB and carrier readiness, transient/persistent manual locks, reload and locks added after capacity reservation. RPC manual unlock permits the same payment on DD or DGB while retaining independent DD/Paymaster protection. Store owner/reload/legacy cases, PSBT `new_signature_locks_follow_validated_asset_roles` and ordinary DD `dd_selection_distinguishes_internal_protection_and_manual_veto` cover the role-specific rule. |
| Client recipient history | Store `client_history_*` requires a local non-abandoned transaction with authenticated exact payment/witness bindings; stored finals and self-recovery cannot fabricate a recipient send. Shared repair and exact legacy phantom-row cleanup are retryable and retain unrelated history. |
| Pending-mint balance consistency | Mint cleanup `pending_balance_excludes_expired_mints_without_position_records` checks both pending APIs across expiry, reorg, mempool and unknown metadata/height; run ordinary DD spendability and Paymaster reservation-balance cases alongside it. |
| Exact DD execution and unavailable classification | Spendability `w17_15_selected_dd_planner_is_non_mutating` checks stale reserved DD with a sufficient unrelated balance, locked DGB fee inputs, fee-plan changes and duplicate inputs. Identity `unreadable_paymaster_locks_fail_closed_for_coin_selection` and Qt `overviewPaymasterReservationUsesConditionalBalanceBreakdown` retain owned totals while marking availability unknown. Qt `ordinaryDigiDollarActionsPreserveAvailability` distinguishes known zero, manual/pool reservations and unknown safety data in ordinary DD send/redemption, including a stale enabled redemption button with an encrypted locked wallet and repaired availability; adjacent watch-only, readiness, unlock, canonical-health and coin-control tests retain ordinary behavior. |
| Atomic authorization side effects | Store client final/ambiguous-state atomicity and security `provider_final_commit_spends_budget_atomically`, `client_recovery_result_commit_failure_survives_ttl_and_exact_retry` cover the shared downgrade fence, first alternative-provider signature, flag-write/commit rollback, reload and exact replay repair. Cancellation, unavailable-submit rejection and unsigned recovery expiry tests inject malformed/future commit, result and authorization records before any release. |
| Signed recovery and reorg accounting | Recovery/reservation/store suites; `wallet_paymaster_reorg.py`, `wallet_paymaster_lifecycle.py`; provider tests retain exposure at 1/239 confirmations and release at safety depth 240 without double charging. |
| Finite setup and whole-slot refill | Setup/identity/load/store suites; `wallet_paymaster_pool_setup.py`, `wallet_paymaster_partial_capacity.py`, `wallet_paymaster_readiness.py`, `wallet_paymaster_operator.py`; both assets and usable capacity below target. Provider `carrier_headroom_respects_fee_cap_and_shared_capacity`, `full_carriers_do_not_supply_new_payment_capacity` and identity `capacity_skips_full_carriers_and_preserves_bound_replay` cover policy-aware headroom, full-carrier exclusion and protected exact replay without new spending approval. |
| Monotonic maintenance time | `maintenance_reconciliation_preserves_accounting_time`, application `maintenance_rpc_budget_matches_authorization_after_clock_rollback`, provider `maintenance_budget_usage_*`; pool/lifecycle/provider functional tests cover confirmed stages, clock rollback, restart and absence of duplicates. |
| Setup parity and funding observations | `paymaster_setup_tests`; pool setup `--funding-diagnostics-only`; Qt `paymasterGuidedSetupBoundsSafetyAndRetriesFailedStep`, `paymasterPoolPreparationDiagnostics`, `paymasterPoolPreparationStoredFeeDiagnostics`: approvals, shortfalls, malformed/missing observations and read-only refresh. |
| Backup, adoption and stale copies | Identity `provider_backup_serializes_copy_completion_and_configuration`, `provider_finance_and_backup_metadata_follow_the_identity`, `lost_checkpoint_recovery_releases_capital_and_retires_identity` (missing, unreadable and older files release once and retire only the wallet's copy; current, newer, late-appearing newer files and pending markers refuse; write and commit failures leave no guard; the file is never written; another copy stays unfenced); `wallet_paymaster_backup.py`, `wallet_paymaster_backup_adoption.py`, `wallet_paymaster_backup_exit.py`, `wallet_paymaster_checkpoint_rollback.py`. |
| Cancellation of uncreated work | Identity `maintenance_cancellation*`; Qt `paymasterMaintenanceCancellation`, `paymasterSavedTaskTitles`: exact preview, lost-reply signatures, rollback, checkpoint protection and retained signed work. |
| Excess reserve release | Identity `rebalance_saved_targets_*`; Qt `paymasterGuidedCapitalTasks`, `paymasterReserveReduction`: missing/underfilled assets, saved revisions, DGB-only scope and exact receipts. |
| Stop and retirement | Wire `manager_provider_stop_*`; identity `provider_stop_waits_for_work_without_bypassing_exclusion`, `capital_release_cancels_only_reviewed_uncreated_funding`; Qt `paymasterStoppedOverview`, `paymasterStopAndRelease`, `paymasterRetirementLateResults`: priority, atomic release and uncertain replies. |
| Configuration and signing review | Setup suite; Qt `paymasterConfigurationConflicts`, `paymasterSafetyInputValidation`, `paymasterConfigurationSaveRefresh`, `paymasterManualSubmitConfirmation`, `paymasterOperatorConfirmationWalletBinding`: saved versus draft policy, current wallet/privacy/readiness and exact approval. |
| GUI state, finance and navigation | Paymaster Qt suite covers unavailable/loading states, affordability, cancellation, two reads with mutation barriers, explicit coalescing, wallet switch/shutdown, unlock lifetime, untrusted error text, finance pages/export, responsive themes and preserved drafts. Controller cases inject time and replies; ordinary `WalletTests/async*` cover generic scheduling/start failure/worker shutdown. Mocked RPC fixtures do not replace backend tests. |
| Session index | Wallet store tests at 100/1,000/8,192 sessions: one reconstruction, point reads, commit/abort, reopen and invalidation. |
| Finance v2 | Wallet identity/DB and `paymaster_wallet_finance_tests`: 100,000 events; 100/1,000/8,192 sessions; bounded/filter-bound pages, 256-job limit, unchanged-query scan counts, stale revisions, UTC periods, replay/reorg/abandon/delete, commit failure, atomic migration and restore. Qt `paymasterFinancePaging` covers page duplicates, rejected pages, cached navigation and provider/revision/period/wallet resets. `bench` logs measure actual reconciliation lock duration. |
| Native service/RPC contract | `paymaster_application_tests` retains amount units, optional false/zero values, artifacts and structured errors. Identity `background_*` and load `periodic_paymaster_maintenance_persists_prebaseline_capacity_equivocation` cover malformed records, wallet/scheduler isolation and retained evidence. |
| Checkpoint recovery and concurrency | Wallet identity/security tests: independent identities, shared clone locks, read/replace, rollback/restore and checkpoint-ahead failures. Security `checkpoint_initial_native_intent_*` covers preparation/final-commit failure, exact two-record replay, predecessor/nonce binding, stale clones, unknown/tampered intents and ordinary input selection while an intent remains unresolved. `checkpoint_native_journal_repairs_only_adjacent_exact_commit_gaps` repeats pending and completion repair failures without advancing the external file; `checkpoint_native_binding_and_completed_accounting_fail_closed` requires intact binding and exact after-accounting before completion cleanup. `checkpoint_legacy_native_execution_retains_exact_resume_contract` preserves the no-binding legacy token path. With SQLite, `checkpoint_sqlite_initial_native_commit_recovers_exact_intent` closes/reopens a real database after initial final-commit failure and retries failed recovery without changing external authority. |
| Architecture controls | Boundary fixtures reject forbidden paths/dependencies, missing Core records, new cycles, direct session/attempt state writes above the ratchet and candidate attempts to weaken trusted checks. |
| Ordinary behavior and migration | DGB/DD wallet/DB/Qt tests with Paymaster disabled, both DB backends, sanitizers/platform builds and historical compatibility below. |

## Functional selection

Run the current-current matrix with built daemons/CLI and configured Python
dependencies from the repository root. This is an operator check taking minutes
or longer; require exit code zero and no failed variants:

```powershell
python ./test/functional/test_runner.py --jobs=1 --extended '--filter=^(wallet|rpc|p2p)_paymaster' --exclude=p2p_paymaster_v9_26_5_bridge.py
if ($LASTEXITCODE -ne 0) { throw 'Paymaster functional matrix failed' }
```

Example focused functional run from repository root with built daemons and
configured Python dependencies:

```sh
python test/functional/test_runner.py --jobs=1 wallet_paymaster_pool_setup.py wallet_paymaster_partial_capacity.py wallet_paymaster_readiness.py
```

Use the registered variants in `test_runner.py`; descriptor/legacy coverage
is intentional. Do not run every test under an arbitrary wallet flag. The
failover scenario uses four daemons/two providers; reorg scenarios must verify
actual transaction confirmation and reversal, not only mocked status.

The current-current selection includes 28 variants. In addition to the default
scenarios, it registers the RPC legacy-policy, offer-model, reserved-capacity and
client-protection cases; provider cancel-burst; and lifecycle no-client-change
and announcement-refresh cases, plus provider manual locks and the AUTO direct-authorization guard. These are independent paths, not substitutes
for the default scenarios. Historical bridge variants remain in the separate
compatibility selection below.

### RPC startup failures

If a variant fails in `wait_for_rpc_connection` before its scenarios run, inspect
that variant's `nodeN/regtest/debug.log` and `nodeN/stderr` first. The default
framework RPC client uses IPv4 loopback. A node can finish startup with only its
IPv6 RPC listener if binding `127.0.0.1` failed; `Done loading` alone therefore
does not prove the test client can connect. Increasing the timeout cannot fix a
failed bind. On Windows, inspect the port printed in the failed bind message:

```powershell
Get-NetTCPConnection -LocalPort 20072 -ErrorAction SilentlyContinue
netsh interface ipv4 show excludedportrange protocol=tcp
```

These are read-only diagnostics; do not terminate unrelated nodes or change OS
port reservations. For a standalone retry, keep the reported `--randomseed`
and choose an unused `--portseed` with a fresh `--tmpdir`. `--portseed` selects
test ports independently of the scenario's random seed. A later successful run
does not establish what held or blocked the port during the failed run.

## Historical compatibility

Follow [test/README.md](../test/README.md) to obtain the official v9.26.5 daemon.
`V9_26_5_DIGIBYTED` selects it; `PRE_PAYMASTER_DIGIBYTED` is a compatibility
fallback. It is an old-version interoperability input, not the current baseline.
The selection below expands registered variants for v9.26.5 and v9.26.6rc2,
including Thaw Day. Supply both official reference binaries; skipped variants do
not establish compatibility.

```sh
V9_26_5_DIGIBYTED=/path/to/v9.26.5/bin/digibyted \
V9_26_6RC2_DIGIBYTED=/path/to/v9.26.6rc2/bin/digibyted \
  python test/functional/test_runner.py --jobs=1 wallet_v9_26_5_compatibility.py wallet_v9_26_5_inplace_upgrade.py p2p_paymaster_v9_26_5_bridge.py
```

Cover ordinary DGB/DD relay and receiving-version confirmation, unchanged-datadir
upgrade, wallet/history continuity, and fail-closed Paymaster discovery through
an old bridge. A direct current-current link should restore discovery.

## Security and acceptance checks

Functional manual-provider fixtures may wait for the exact pre-execution
`PAYMASTER_PROVIDER_BUSY` / `PAYMASTER_PROVIDER_SERVICE_BUSY` guards. The quote
harness permits at most two explicit same-request transport retries after the
real-time localhost start budget refills; financial/protocol errors propagate.
In the provider lifecycle fixture, guarded configuration, pool and start/stop
calls use `provider_rpc`, including calls expected to fail. Put the idle helper
inside `assert_raises_rpc_error`: otherwise an early busy response is converted
to an assertion failure before it can be retried. The running-policy regression
injects one busy response before checking the live RPC's `PROVIDER_RUNNING`
rejection. Shared pool-confirmation retries use the same idle guard.
Offer selection checks zero fee reservation before client acceptance and the
exact reserved fee afterwards. A second unsigned provider choice needs its own
durable request, no inherited authorization, and enough remaining DD funds.

`checkpoint_readers_do_not_block_atomic_replacement` runs a read-only stale
snapshot concurrently with repeated live checkpoint updates, using separate mock
row maps to avoid a fixture data race. Every replacement must succeed and the
stale snapshot must remain rejected. This is concurrency regression coverage;
the old implementation may also pass a run that misses the Windows handle race.

Database-failure fixtures must distinguish wallet transaction rollback from
the independent provider checkpoint. A rejected row write leaves both unchanged;
a rejected intent-preparation commit also leaves both unchanged. A rejected
final DB commit can leave an independently committed checkpoint and an exact
wallet-side journal. The wallet stays fenced until load-boundary recovery
validates and completes that exact mutation. Native execution journals retain
their separate exact-replay contract. Inject failure at the intended commit
boundary and assert the journal as well as unchanged prior financial rows.
Missing, future, tampered or mismatched journals must remain quarantined.
Inject malformed copied records through the mock database, without performing a
legitimate provider mutation that advances the original identity's checkpoint.
Client-only fixtures retain the remote provider key in their artifacts, rather
than enrolling that identity as the client's local provider.

[Paymaster Security CI](../.github/workflows/paymaster-security.yml) is the
executable reference for architecture, sanitizer and fuzz checks. Functional
tests use the [runner selection above](#functional-selection). Run the workflow's
current configuration rather than copying stale package lists. Inspect code
analysis/dependency workflows as complementary checks, not proof of correctness.

Acceptance must include locked/encrypted wallets, restart, history/index waits,
response loss, safe unsigned cancellation, signed ambiguity, fee-limit changes,
whole-slot low-funds refill for both assets, no-free-capacity discovery, restored
backups and independent checkpoint mismatch. Verify CLI/headless operation as
well as GUI behavior and ordinary sends with Paymaster disabled.

Real Tor reachability/24-hour operation, hostile transport/load, physical
storage failure and full current-revision cross-platform builds are separate
gates. Simulated DB failure and real SQLite page caps do not simulate every
fsync/power-loss failure. See [threat model](paymaster-threat-model.md).

## Documentation-only checks

Check relative links/anchors, referenced RPC/test/source names, current branch
and version references, and `git diff --check`. Parse JSON/PowerShell examples,
check configuration flags against registration, and reject hidden control
characters in copied commands (valid Markdown alone is insufficient). Documentation maintenance does
not require claiming a product-build rerun; report exactly which checks ran.
