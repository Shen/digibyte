# Paymaster build and test runbook

Use the [coverage map](#coverage-map) to choose tests for the rule you are
changing. Use the [release gate](digidollar-paymaster-release-gate.md) to
determine what has actually run and which checks a release still needs.

## Preparation and result recording

1. Record `git rev-parse HEAD`, `git status --short`, and any relevant local
   diff. Use a configured build from that checkout and record the actual
   compiler, language mode, Qt version and wallet/database build options.
2. Run the narrow regression with isolated test data and disposable wallets.
   Inspect the test summary as well as the exit code. Check that the selected
   cases ran. Record skips, failures and setup failures separately.
3. For each run, retain the command and selectors, executable path and SHA256,
   random and port seeds where supplied, exit code, and console/test logs.
   Record whether it was a clean build, an incremental build or an isolated
   link with retained objects. Keep the build log and artifact path together.
4. Save the result and scope in the [release evidence](digidollar-paymaster-release-gate.md).
   Keep raw logs with the local run or CI artifact. Review an excerpt before
   attaching it to a PR, issue or AI prompt.

The [repository test guide](../test/README.md) and [functional framework
guide](../test/functional/README.md) cover general test infrastructure.
[Network examples](digidollar-paymaster-test-networks.md) cover separate
Testnet and Regtest setups. Complete builds, full suites, long stress runs
and manual network acceptance are operator or CI jobs.

## Logs and reproduction

| Source | Collect first |
| --- | --- |
| Native or Qt unit test | Run selection, test summary and first failed assertion. For Qt, record suite, function/data row and platform plugin. |
| Functional scenario | Runner summary and failing variant, then the node's `regtest/debug.log` and `stderr` from that variant. Keep the reported seed, chain height and relevant RPC exchanges. |
| Client or provider diagnosis | The same request's read-only session view, provider diagnostics where available, and matching node-log timestamps. Record which request is client-side, the current observation, allowed actions and the exact error code. Follow the [operator diagnosis](digidollar-paymaster-operator.md#diagnosis) for production procedures. |
| Build or lint | First error, complete exit status and toolchain/configuration. For boundary comparisons, record the base and head. A comparison crossing older approved scope changes may report historical mismatches. |

When preparing an excerpt, remove credentials, wallet contents, PSBT payloads,
peer addresses and identifiers unrelated to the diagnosis. If request IDs or
transaction IDs are sensitive, replace them consistently across messages.
Keep error codes, field types, missing vs. null values, and event order.
Use exact test and source names so another developer can locate the boundary
without access to the original wallet or local logs.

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
set the example paths to your static Qt prefix and to the directory that
contains `x64-windows-static/lib`. Set the path to the parent of the actual
triplet directory, including in a nested vcpkg layout.

```powershell
$qtBase = 'C:/path/to/static-qt'
$vcpkgInstalledDir = 'C:/path/to/vcpkg-installed/'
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

The example selects v143/MSVC 14.43.34808 and requires an installed static Qt.
Record the actual Qt and toolset versions. A candidate rebuild must compile
all consumers of wallet/database and Qt headers against the same source.

After success, expected Release outputs are under `build_msvc/x64/Release/`.
Start the intended GUI/daemon from that directory with the original network and
data-directory arguments; do not accidentally reopen an older shortcut target.
Report source commit, first build error (if any), final summary and exit code.
A newly built GUI feature cannot be judged from a process still running old code.


## Unit and Qt selection

Run from the configured build directory after rebuilding the relevant targets.
On Unix, use `--list_content` to discover registered suite and case names.

```sh
./src/test/test_digibyte --list_content
./src/test/test_digibyte '--run_test=paymaster_*' --report_level=short
./src/test/test_digibyte '--run_test=paymaster_wallet_store_tests/client_order_binding_and_replay_share_one_rule:paymaster_wallet_security_tests/exact_final_observation_rechecks_chain_pools_and_snapshot' --report_level=detailed
```

On Windows, use the same Boost.Test selectors with the newly built executable.

```powershell
$nativeTest = './build_msvc/x64/Release/test_digibyte.exe'
& $nativeTest '--run_test=paymaster_*' --report_level=short
if ($LASTEXITCODE -ne 0) { throw 'Paymaster unit tests failed' }
```

Use a short, isolated `TEMP` and `TMP` for Windows checkpoint tests. Some
fixtures append a long random directory and checkpoint filenames. If the
fixture cannot create or clean up that path, record the failure and rerun the
same assertions with a shorter scratch directory.

The Qt runner uses `DIGIBYTE_QT_TEST_SUITE`, `DIGIBYTE_QT_TEST_FUNCTION` and
`DIGIBYTE_QT_TEST_OUTPUT` from [`test_main.cpp`](../src/qt/test/test_main.cpp).
Start from a fresh shell. Select one function for a narrow regression, then
clear the function filter when testing the entire suite.

```powershell
$env:QT_QPA_PLATFORM = 'windows'
$env:DIGIBYTE_QT_TEST_SUITE = 'PaymasterWidgetTests'
$env:DIGIBYTE_QT_TEST_FUNCTION = 'paymasterSendControllerClosureFreshness'
$env:DIGIBYTE_QT_TEST_OUTPUT = Join-Path (Get-Location) 'paymaster-qt-closure.log'
& ./build_msvc/x64/Release/test_digibyte-qt.exe
if ($LASTEXITCODE -ne 0) { throw 'Selected Paymaster Qt test failed' }
```

Use the native Windows platform for modal-dialog tests. On Linux, use the
[separate Qt command](#linux-ci-profiles-and-separate-evidence) for the suite.
Include ordinary wallet tests where a shared Qt path changed. Direct
mint/send fixtures use `DigiDollarTest::SyncDGBBalance` to await the asynchronous
balance read and must finish RPC warmup before testing post-Thaw-Day minting.

## Architecture checks

From the repository root, run the dependency check and boundary fixtures.

```sh
python test/lint/lint-paymaster-boundaries.py
python test/lint/test_paymaster_boundaries.py
```

For a committed series, use the task baseline containing the approved policy.

```sh
task_base='<task-base-commit>'
candidate='<candidate-commit>'
python test/lint/lint-paymaster-boundaries.py --base "$task_base" --head "$candidate"
```

The [integration boundaries](design/paymaster-integration-boundaries.md#architecture-checks)
explain the allowed dependencies, state-assignment ratchet and comparison
base. Store transitions call `ApplyState` with named rules. Run
`paymaster_reservation_tests` for transition pairs and the relevant wallet
store or security cases for persistence, retry and reorg effects.

## Wire vectors and public-data baseline

The [fixed vector set](../src/test/paymaster_wire_vectors.h) uses format version 1.
The C++ test decodes and re-encodes Paymaster messages, checks Core envelope
validation and verifies the input-control or quote signature. A separate Python
decoder reads the same fixed JSON payload and recomputes tagged hashes and
Schnorr verification. Run from the repository root.

```text
python -m unittest discover -s test/functional -p paymaster_vectors.py -v
src/test/test_digibyte --run_test=paymaster_wire_tests/public_wire_interoperability_vectors
python test/functional/test_runner.py --jobs=1 wallet_paymaster_privacy.py wallet_paymaster_failover.py
```

On Windows, use `build_msvc/x64/Release/test_digibyte.exe` for the native test
and UTF-8 output for the functional runner. The fixture is JSON inside one or
more C++ raw strings. Concatenate the text of those strings, then concatenate
the `wire_hex` array for each message. Genesis and hash fields use displayed
uint256 byte order. Keys, scripts, signatures and wire bytes are given in
serialized byte order. The synthetic Schnorr scalars are 1 for the client and
2 for the provider. The fixture validates message boundaries and signatures
with synthetic outpoints. The Regtest covers real UTXOs, fee accounting and
confirmation.

The paid and sponsored privacy variants each mine an ordinary DD transfer and
a Paymaster transfer. They decode the public transaction and its spent
outpoints, then use known Regtest pool entries to attribute the DGB slot and
the paid DD carrier. The failover test separately exercises the boundary
between a private local client witness and a possibly disclosed witness.

## Coverage map

Suite names and examples are entry points. Discover neighboring cases in the
linked source and use the registered functional variants. Include the
negative path and ordinary DGB/DD callers when changing a shared API.

| Area | Start with | What to verify |
| --- | --- | --- |
| Amounts, signatures and fees | `paymaster_provider_tests`, `paymaster_psbt_tests`, `paymaster_wallet_psbt_tests`, `paymaster_application_tests` | Exact gross/net amount, cent units, carrier headroom, fee cap and role-specific SIGHASH; payment authority unchanged after stale or invalid input. |
| Canonical batches | `wallet_paymaster_failover.py --descriptors --sendmany-rpc` alone and with `--paid-batch`, `--merchant-batch` or `--merchant-discount-payment`. Also cross public tariffs with `--batch-signing-order=user_first` and `--paid-batch --batch-signing-order=provider_first`. Qt `paymasterBatchConsoleRedaction`. | Verify ordered outputs and one fee for a DGB-less payer. Change local limits after the provider-first quote, compare the replayed PSBT and verify one budget debit. Retry through CLI, reject changed recipients and approvals, race two wallets for one voucher, reload after provider signing and check both ledgers after a reorg. |
| Provider-first resumption | `wallet_paymaster_privacy.py --descriptors --publish-provider-first`, Qt `paymasterClientProviderSignatureResume`, `paymasterClientProviderFirstPublication`, `paymasterClientMerchantResume` and `paymasterClientBatchDiscoveryLeavesFormAvailable` | Require the saved consent for a delayed reply, fresh private voucher input for merchant replay and explicit publication after temporary unlock. Keep RPC batches out of the single-payment form. |
| Fee and input selection | `wallet_paymaster_failover.py --descriptors` with `--provider-first --exact-fee-inputs`, `--merchant-discount-payment` or `--sendmany-rpc --paid-batch --exact-fee-inputs`, and `wallet_paymaster_auto.py --descriptors` | Check exact fee funding, a cheaper linked successor and refusal before a voucher is bound. Preserve direct DD change and DGB checks. |
| Partial conflicts | Add `--partial-conflict` to the paid provider-first sendmany case or either merchant RBF conflict. Repeat the paid case with `--external-conflict`. | At 239 keep both inputs held. At 240 check the surviving DD outpoint, exact balance, manual locks, fee disposition and reload. An external sweep must stay spent. |
| Client restart and history | `wallet_paymaster_privacy.py --descriptors` with `--publish-provider-first` or `--uncollected-result`, each with and without `--sponsored` | Isolate the payer for publication, verify exact resubmission policy, and check one outgoing row including fees through pruning and reload. |
| Provider change and rebalancing | `wallet_paymaster_provider_pool.py --descriptors` | Lower the cap, release and restart, spend ordinary change, reject stale plans and retain the exact-fee slot over a larger dust-producing input. |
| Client restore and provider restart | `wallet_paymaster_capacity_restart.py --descriptors` with and without `--user-first` | Reuse the same request ID one second after restore. Restart with an open capacity proof and after expiry, reload the client and close the unsigned request. |
| Regtest fee replacements | `wallet_paymaster_failover.py --descriptors --merchant-batch --estimate-network-fee` with `--fee-replacement` or `--fee-replacement=latest`, `=conflict-before`, `=conflict-after` | Renew before and after provider signing, retry lost replies, check one active send across reorgs and verify family and external winners at depths 239 and 240. |
| Automatic provider restart | `wallet_paymaster_rpc.py --descriptors --reserved-capacity-only` | Preserve a live reservation while filling a different slot. Drain the last quote, then verify exactly one approved refill and renewed admission. |
| Client balances and reservations | Qt `paymasterClientOfferFundingConsistency`, `paymasterClientAvailableDgbControlsAutomaticBinding` and `paymasterClientReleasedInputsCanBeReservedAgain`. Run `wallet_paymaster_rpc.py --descriptors --client-protection-only` for signature handoff. | Distinguish zero from unknown DGB. Resolve an old session without releasing the new owner's input. Check that tighter limits preserve signed reservations after transport handoff and restart. |
| Binding, retry and closure | `paymaster_wallet_store_tests/client_order_binding_and_replay_share_one_rule`, `paymaster_wallet_store_tests/client_attempt_artifacts_and_authorization_are_append_only_and_atomic`, `wallet_paymaster_rpc.py`, `wallet_paymaster_failover.py` | Same request and inputs, exact authorization, safe unsigned closure, retained signed ambiguity and refusal of changed request parameters. |
| Provider interruption during payment | `wallet_paymaster_failover.py --descriptors`, Qt `paymasterClientOfflineProviderCancelsBeforeSwitch` | Disconnect before submission, check that status reads withhold the local signature, then cancel without a fee. Stop the provider after submission, reload the client, reject unsafe closure and an ineligible recovery, expire an unsigned recovery draft and obtain a fresh offer from the same provider inside the replay-retention window, then confirm a separately approved same-input return and reconcile both fee ledgers. |
| Result receipt and finalization | `paymaster_wallet_store_tests/client_expected_result_quarantine_survives_initial_authority_read_failure`, `paymaster_wallet_security_tests/provider_final_commit_spends_budget_atomically`, `paymaster_wallet_security_tests/exact_final_observation_rechecks_chain_pools_and_snapshot` | Retain artifacts on local failure, acknowledge durable acceptance, distinguish permanent refusal and protect budget from duplicate execution. |
| Recovery, observations and reorg | `paymaster_wallet_security_tests/client_recovery_result_commit_failure_survives_ttl_and_exact_retry`, `paymaster_wallet_store_tests/session_payment_view_is_read_only_and_reorg_sensitive`, `wallet_paymaster_reorg.py`, `wallet_paymaster_lifecycle.py` | Current observation for the exact transaction, original-vs-recovery races, reorg rollback, transport retirement at safety depth and no duplicate accounting. |
| Pool, liquidity and capital release | `paymaster_setup_tests`, `paymaster_wallet_identity_tests/capital_release_is_reviewed_atomic_and_fail_closed`, `paymaster_application_tests/pool_refresh_uses_current_reservations_instead_of_caller_snapshot`, `wallet_paymaster_pool_setup.py`, `wallet_paymaster_partial_capacity.py`, `wallet_paymaster_readiness.py` | Finite vs. recurring approval, fresh revisions, both pool assets, signed-work fences, fee bounds and ordinary/manual locks. Cross the renewal threshold at full reserved budget and check settlement and reactivation. |
| Checkpoint and backup | `paymaster_wallet_security_tests/checkpoint_native_journal_repairs_only_adjacent_exact_commit_gaps`, `paymaster_wallet_security_tests/checkpoint_sqlite_initial_native_commit_recovers_exact_intent`, `paymaster_wallet_identity_tests/lost_checkpoint_recovery_releases_capital_and_retires_identity`, `wallet_paymaster_backup_adoption.py`, `wallet_paymaster_checkpoint_rollback.py` | Distinguish the DB and external checkpoint commit boundaries, restart exact work and reject stale/unknown/mismatched snapshots. |
| Storage, capacity and finance indexes | `paymaster_wallet_identity_tests/v5_capacity_proof_survives_reload_replay_and_atomic_release`, `paymaster_wallet_identity_tests/finance_v2_migration_pagination_reorg_and_atomicity`, `paymaster_wallet_finance_tests` | Reload, atomic capacity release, reorg/rollback and bounded derived reads. Derived indexes never authorize spending. |
| Transport and admission | `paymaster_transport_tests`, `paymaster_admission_tests`, `paymaster_wire_tests`, `net_tests/paymaster_*`, `p2p_paymaster_connection_capacity.py` | Change only the intended class/group limits, authenticate before disclosure, retain expected finals and preserve ordinary P2P behavior. |
| Ordinary wallets | `digidollar_wave17_spendability_tests`, `paymaster_wallet_identity_tests/unreadable_paymaster_locks_fail_closed_for_coin_selection`, `wallet_paymaster_locks.py` | Manual lock ownership, known zero vs. unavailable, existing DGB/DD selection, disabled mode and ordinary Qt balance/send paths. |
| Capacity evidence during maintenance | `paymaster_application_tests/client_capacity_candidate_requires_current_chain_and_exact_request`, `wallet_paymaster_partial_capacity.py`, `wallet_paymaster_failover.py` | Run maintenance between delivery and acceptance for payment and alternative recovery. Require current unspent inputs, exact binding, signature and expiry checks before promoting a saved proof. |
| Stored payment authority | `paymaster_wallet_security_tests/provider_user_authorization_honors_exact_reserved_safety_binding`, `paymaster_application_tests/provider_announcement_refresh_preserves_admitted_work_only` | Check exact fee and recipient binding across a policy update. Only resource shortages allow continued dispatch at renewal. |
| Restored and interrupted Qt payments | `paymasterClientAutomaticDgbRequiresExplicitSelection`, `paymasterClientProviderSignatureResume`, `paymasterClientMerchantResume`, `paymasterBatchConsoleRedaction` | Leave an unresolved lookup without releasing funds. Reject late replies after reselection, require matching approval after reconnect and hide signed artifacts. |
| Frontends and headless lifecycle | Qt `paymasterSendControllerSnapshotBinding`, `paymasterSendControllerClockAndEffects`, `paymasterManualActivityUsesExpectedRpcAndReadableStates`, `paymasterGuidedSetupBoundsSafetyAndRetriesFailedStep`, `wallet_paymaster_operator.py` | Exact confirmation, timeout observation, shared CLI/Qt approvals, restart, encryption, status freshness and disabled actions on incomplete evidence. |

For maintenance, run `wallet_paymaster_pool_setup.py --descriptors` and
`paymaster_wallet_identity_tests`. Compare internal descriptor indices and
wallet transaction counts across rejection and reload. Check both partial
cancellations, the whole plan, disabled and manual service, and queued work
after a stale automatic tick. Run `wallet_paymaster_failover.py --descriptors
--merchant-batch --estimate-network-fee --fee-replacement=latest` to disconnect
the original before the first increase and again with a signed alternative.
Check rolling exposure in `paymaster_provider_tests` and retained signatures
in `paymaster_wallet_store_tests/*after_spent_fee_pruning`.

Use `checkpoint_sqlite_backup_preserves_committed_reminder_intent` for
a backup between checkpoint and native commit. Qt cases
`paymasterTimedUnlockRelocks`, `paymasterClientDelayedOfferIgnoresWalletSwitch`,
`paymasterClientRestoredObservationKeepsReservation`,
`paymasterClientHighPrivacySigningOrder` and `paymasterMaintenanceCancellation`
cover timer registration failure, wallet switching with masking, restored funds, draft
preservation and matching cancellation receipts. Rebuild Qt consumers of
changed class layouts and verify the linked executables before testing.

Fixture failures belong at the intended boundary. A failed final DB commit may
leave an independent checkpoint and the exact wallet-side journal for startup
recovery. Assert both the retained journal and unchanged prior financial rows.
A local read failure should leave a result available for retry. A cancelled
unsigned attempt and an already signed final require different assertions.
For busy-provider functional fixtures, retry only the documented pre-execution
busy result and keep the original request binding. The fixture's guard belongs
inside the expected-error check so an unrelated failure remains visible.

## Functional selection

Use the configured functional runner and the freshly built daemon and CLI.
Run these commands from the repository root after an in-tree build. For an
out-of-tree build use its runner/configuration and confirm the binary paths
printed by the framework. See the [functional test guide](../test/functional/README.md)
for runner options.

```sh
python test/functional/test_runner.py --jobs=1 wallet_paymaster_reorg.py
python test/functional/test_runner.py --jobs=1 --extended '--filter=^(wallet|rpc|p2p)_paymaster' --exclude=p2p_paymaster_v9_26_5_bridge.py
```

Use the variants registered in [`test_runner.py`](../test/functional/test_runner.py).
Descriptor and legacy variants cover different wallet paths. The failover
scenario uses multiple daemons and providers. The reorg scenario checks actual
validated transactions and finance reversal.

### RPC startup failures

If `wait_for_rpc_connection` fails, inspect the failing node's
`regtest/debug.log` and `stderr` before interpreting scenario coverage. An IPv6
RPC listener may start when binding `127.0.0.1` failed. On Windows check the
port reported in the failed bind. In the example, replace `20072` with that
port.

```powershell
Get-NetTCPConnection -LocalPort 20072 -ErrorAction SilentlyContinue
netsh interface ipv4 show excludedportrange protocol=tcp
```

For a standalone retry, retain the reported `--randomseed`, select a separate
`--portseed` and use a fresh `--tmpdir`. Preserve the original failure log.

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
an old bridge. A direct link between current nodes must restore discovery.
Drive manual processing until the client authenticates the provider's quote,
compare the reserved inputs, then abandon the unsigned payment. The reference
version probe uses the test directory with settings disabled.
For legacy DD locks, distinguish total holdings from available inputs and
verify [lock ownership](digidollar-paymaster-implementation.md) before and
after removing a manual lock on a specific test output.


## Security and acceptance checks

Use the executable [Paymaster Security workflow](../.github/workflows/paymaster-security.yml)
and [fuzzing guide](fuzzing.md) for sanitizer and fuzz configuration. Use the
[required candidate gates](digidollar-paymaster-release-gate.md#required-candidate-gates)
for real Tor reachability, sustained operation, physical storage failure and
independent review. Mocked RPCs, injected database failures, a clean product
build and a real-network run provide different evidence.

## Documentation-only checks

Check changed links and anchors, referenced test/source/RPC names, commands
and registered flags against the checkout. Run `git diff --check`. Check code
blocks for invalid JSON, PowerShell syntax where used, and invisible control
characters. Record these checks as documentation verification.
