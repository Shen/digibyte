# Paymaster release gate and evidence

There is **no complete current-revision release certification** in this record.
The candidate below and historical checkpoints identify actual verification;
implemented behavior alone does not establish release acceptance.

## Shared release, order, receipt and observation rules (2026-12-07)

Local working tree on `383a664e9977b734c82c78086c66f683d1d105fb`. Windows x64,
MSVC 14.43, static Qt 5.15.10. All 34 changed or new C++ translation units
were compiled for the targeted links. Both test executables used retained
libraries and objects for other sources.

| Executed check | Result |
| --- | --- |
| Native Boost | 25 selected cases in one process, 2,615/2,615 assertions, exit 0. Covers reservation read errors and ordinary DD selection, exact client replay, receipt retention, live recipient evidence, transport retirement, authorization expiry, capital/checkpoint release, liquidity and setup approval, and capacity/finance persistence across reloads. |
| Qt | All seven selected `PaymasterWidgetTests` functions passed. Covers closure freshness and transaction identity, clock boundaries, snapshot binding, manual provider results, recovery expiry/review and observation after timeout. |
| Architecture and build registration | Working-tree dependency checks and seven boundary fixtures passed. The MSVC generator mapped each of the five new sources to its intended library, including the legacy fixture exclusively in `libtest_util`. Checking changed paths against the HEAD policy identifies one pre-existing generated Qt project diff outside the agreed surface, `build_msvc/libdigibyte_qt/libdigibyte_qt.vcxproj`. |

Final native executable SHA256 `a9875fb2c12a8e1656fed9c20bb07e79dcd73a43d4b78e8caa3ef5b408ade251`.
Final Qt executable SHA256 `833a0948743bd7b949b9dc14c26aa177a44d050e69a17a4b51680054654d0247`.
The clean product rebuild, complete native/Qt suites and functional/platform
runs remain operator checks in the [test runbook](digidollar-paymaster-testing.md).

### Provider finalization file split

Commit `e149037a43` moves the exact-final, conflict and durable-recovery
implementation. Both translation units passed MSVC 14.43 C++17 syntax checks
with the staged headers. A targeted Windows x64 link from the working tree
compiled both units and reused cached libraries. It passed 11 selected native
cases and 11,574 assertions with exit 0. The selection covers exact final
observation, atomic provider commit, durable replay, active-chain conflicts,
reorg retention, provider readiness and capital release. SHA256
`3bec71f97d6f9abc7c36de928cc285da4d45f386cfcf5e12d8f3c93d047d9c1f`.
The native selection and detailed output are retained locally under
`pm-check-e63b56f7` as `native-provider-extraction.*`.

## Evidence expiry and current payment observations (2026-11-22)

Review baseline: `e7caced34e635b8b61bec7d3790e46bd558f134c`. AP1-AP4:
`22e508d583`, `4edeb37433`, `dbe9650835`, `53f91c22db`; adjacent unsigned
quote-retry compatibility: `a1437a9f20`. These use existing Paymaster-owned
paths, without shared-Core or boundary-policy expansion.

| Actual local check | Result and scope |
| --- | --- |
| Native, final partial link | **30 selected cases / 13,760 assertions, exit 0**. Evidence-scan failure versus unrelated maintenance failure, TTL retention/retry, unknown/future funding and readiness, partial DGB/carrier refill, deterministic quote/fallback/next-candidate interleaving, expired unsigned versus saved signed artifacts, stable false/zero/unknown values, exact final replay, optional latency/overflow/order/idempotence, ordinary DD selection/manual locks and wallet DB behavior. Unselected cases were not run. |
| Negative expiry control | The new periodic TTL regression fails with the old production objects and current test object; the corrected objects pass. This is an isolated producer comparison, not a clean historical build. |
| Qt, partial links | **Seven selected functions / 26 feature rows, exit 0**, excluding init/cleanup; Windows/Fusion. Funding diagnostics, stored fee, authorization/lost reply, snapshot binding, closure freshness and ordinary DGB balance/send validation. All passed before the final quote-artifact compatibility change; the final link reruns its three related controller functions. Existing stylesheet-property and QSignalSpy metatype warnings remain visible in logs. |
| Compilation | **17 production and six test translation units freshly compiled**, MSVC 19.43/toolset 14.43, C++20. All 17 production units pass C++17 `/Zs`, including the final artifact-view changes. All 23 current source/object fingerprints match. Other dependencies are retained and lack complete transitive rebuild provenance. |
| Architecture | Working-tree dependency checks, six boundary fixtures, change-record JSON and whitespace checks pass. Committed changed-path/shared-Core validation uses the trusted review baseline above. |

SHA256: final native
`29d2e5ce9dc1531ffdc58e58be25134e32ba256d097dd07cf856b1eb7f4e8483`;
seven-function Qt link
`2d3431d7c201b2042c53dec9dc7bb3d6446a70a9f5191e195ee86109a99098e3`;
final Qt controller retest
`a04b2ab57d61f59e5a7cb266eb0929bbfd456c95c7f65e4c2ce82c8d655d422b`.
Exact selections, commands, seeds, failed/passing logs and fingerprints remain
locally in ignored `.ai/implement-review-e7caced/`. The fallback interleaving is
deterministic fixture coverage, not a concurrency stress campaign. Only isolated
test wallets/data were used. Complete clean products, full functional/platform
suites, sanitizers/fuzz and project-plugin Tidy were not run and remain operator
gates in the [test runbook](digidollar-paymaster-testing.md).

## Checkpoint crash residues and shared validation (2026-11-16)

Review baseline: `b0d8c295eb4cc27b5733aaeec834d1eac4b61548`. Corrections:
checkpoint recovery `6375bc272d`, shared public-offer eligibility `32ec990949`,
and shared pool-target validation `5087d0bdfc`. Temporary filenames no longer
reuse a native financial token; exclusive creation preserves abandoned paths.
Setup, liquidity and pool operations retain their distinct funding/retirement
contracts through shared target validators. No boundary policy was expanded.
The operator-approved Qt-test follow-up starts at `4c71feb79c`: complete the
positive liquidity fixture and route `lost-safety` through its recovery checks.

| Actual local check | Result and scope |
| --- | --- |
| Native, final partial link | **53 distinct selected cases / 13,423 assertions, exit 0**, in two nonoverlapping selections. Covers partial/full temporary files and directories, failed accounting commit, exact wallet/SQLite reopen, signed carrier-history replay, stale clones, checkpoint concurrency, common offer filters, gross rounding, recovery/privacy ordering, setup approvals/lost replies, retained-target retirement, manual locks, exact final observation and ordinary DGB reannouncement. Unselected cases were not run. |
| Negative checkpoint control | Both native pool-accounting recovery and signed carrier-history replay fail with the old checkpoint object and the same current test/caller objects. This is an isolated producer comparison, not a clean historical build. |
| Qt, final partial link | **Four selected functions / 29 data rows, exit 0**, excluding init/cleanup: all 14 setup rows, liquidity approval defaults, typed offer-policy values and reserve presets; Windows/Fusion. Includes encrypted start, lost safety response, safe review cancellation, and every wallet-change/privacy row. The current production objects are linked with retained Qt dependencies and the freshly compiled test unit. |
| Qt setup regression control | Before the fixture correction four setup rows failed; `already-funded` also failed with the retained baseline Qt executable below. The complete positive fixture now reaches the wizard, and `lost-safety` reaches its existing saved-write/retry assertions instead of the wallet-change early return. No data rows or assertions were removed; malformed/unavailable observations still reject writes. All 14 setup rows now pass. |
| Compilation | Five changed production translation units and five changed native test units freshly compiled with MSVC 19.43/toolset 14.43, C++20, plus the corrected Qt test unit in the approved follow-up. All five production units also pass C++17 `/Zs`. All eleven current source/object fingerprints match; retained dependencies lack complete transitive rebuild provenance. |
| Architecture | Working-tree dependency/cycle checks, six boundary fixtures, change-record JSON and whitespace checks pass. Committed changed-path/shared-Core validation uses the trusted review baseline above. |

SHA256: native `13f782430b71f55991ea49ea1b15f332e5ed4539b0ddfb943914436874218f60`;
Qt `85abd179b1ed66a660e5455ac1c83e4459a33b8f153e49df712e0b93f6a3b400`.
The baseline Qt negative control uses
`cff1e7dd6dc2e16d3f97da27279df89088dfa29e6c198d27bdc6bf1c6551da52`.
Commands, selections, failed/passing logs, random-context/test seeds and object
fingerprints remain locally in ignored `.ai/implement-review-b0d8/`.
Crash residues are simulated; carrier construction/signing uses a mock chain.
Physical power-loss and the complete file-I/O failure matrix remain unverified.
Complete clean products, full functional/platform suites, sanitizers/fuzz and
project-plugin Tidy were not run and remain operator gates in the test runbook.

## Current observations, early result retention and liquidity (2026-11-15)

Review baseline: `498c6c584300be76929b665cf83c82f27c354532`. Corrections:
Qt ingress `0407cce288`, expected-result quarantine `730b2c17ef`, shared exact
wallet execution and typed failures `0adfed546d`. AP1-AP5 bind wallet insertion
to an immutable preflight plus current chain/pool checks, require active native
block evidence through client settlement, preserve expected network finals
before local reads, and validate every Qt liquidity observation at one ingress.
Local read/authority failures retain exact retry state; only a native observed
exact/witness mismatch permits an execution conflict marker. Inbox limits,
financial validation and checkpoint guarantees remain in force.

| Actual local check | Result and scope |
| --- | --- |
| Native, final partial link | **25 distinct selected cases / 4,811 assertions, exit 0**, in two nonoverlapping selections on the same executable. Includes real disconnect callbacks before stale insertion, immutable snapshot/witness substitution, mempool/stempool changes, initial and second-stage authority read failures, normal/alternative exact retry, TTL/disconnect retention through the authenticated BIP324 handler, unchanged inbox quotas, active-anchor/reorg settlement, atomic budget/fee accounting, checkpoint replay and ordinary wallet/DD lock regressions. Unselected cases were not run. |
| Qt, partial links | **Ten distinct selected functions / 171 test rows, exit 0**, excluding init/cleanup, Windows/Fusion. Includes the 84-row matrix across seven liquidity ingresses, revocation while unavailable, readback repair, refill/capital/reserve controls, maintenance states and ordinary DGB send/balance/validation. The final link runs 13 rows in five functions; the other 158 rows passed with identical production objects before strengthening the existing readback test. Existing icon-property and balance QSignalSpy metatype warnings remain; assertions pass. |
| Compilation | **23 translation units freshly compiled**: all 11 changed production units, five changed test units, regenerated Qt-test MOC and six directly affected consumers. All 11 changed production units also pass C++17 `/Zs`. Final source/object fingerprints match. MSVC 19.43/toolset 14.43, C++20 objects, static Qt 5.15.10. These are isolated partial links; retained dependencies lack complete transitive rebuild provenance. |
| Architecture and records | Working-tree dependency/cycle checks, six positive/negative boundary fixtures, change-record JSON and whitespace checks pass. Each product commit passes changed-path/shared-Core checks against trusted task baseline `498c6c5843`. No boundary policy or shared-Core scope was expanded. The original task baseline remains historical, as explained in the canonical boundaries/change record. |

Final partial-link SHA256: native
`a850b1d16f43e0ca9db61c32a59f4494339037c0b0b723d507a48ab4dd374a5a`;
Qt `cff1e7dd6dc2e16d3f97da27279df89088dfa29e6c198d27bdc6bf1c6551da52`.
Commands, complete failed/passing logs, selections, source/object and link
provenance remain locally in ignored `.ai/implement-review498/`, including
`runs.jsonl` and `verification-final.json`. Isolated wallets use short
`TEMP`/`TMP` and the fixed random-context seed recorded with each command.
An isolated old-Manager producer comparison fails all three new admission/
authenticated-handler cases at TTL retention; the current producer passes.
This comparison is not a clean historical build. Retests corrected synthetic
positive confirmation anchors, standardness/index-readiness fixture setup,
native repair persistence and the authorization-flag write baseline. Financial,
rollback, exact-once and unavailable-readback assertions were retained or
strengthened.

Repository baseline, current DD architecture, wallet/Qt/test guidance and the
canonical Paymaster boundaries governed the work. Complete clean daemon/GUI
builds, full native/functional/platform suites, Tidy and sanitizers were **not
run**; they remain operator gates with commands/prerequisites/runtime criteria
in the [runbook](digidollar-paymaster-testing.md#independent-review-regressions).

## Provider conflict and late-result corrections (2026-11-15)

Review baseline: `69de9b63846109fd449ec22fc134115dc6139d87`; product/test
corrections through `f630a773b2`, with independent capacity-boundary coverage in
`db91d3b39b`. The five work packages implement mature
provider/native conflict settlement, receipt-only late-result refresh, shared
normal/recovery successor rules, exclusive fresh-approval deadlines and one Qt
send-clock/effect policy. Conflict completion retains conservative budgets,
manual locks and the exact independent checkpoint/mutation-journal guarantees.

| Actual local check | Result and scope |
| --- | --- |
| Native, final partial link | **54 distinct selected cases / 14,067 assertions, exit 0**, in two nonoverlapping selections on the same executable. Includes exact foreign input/ancestor proofs at depth 239/240, reorg, corrupt/future/oversized evidence, persistent cursor eviction/parent continuation, full inventory/history, payment/recovery closure, mixed two-leg retirement and its confirmed fee, failed native intent/final commit and reopen, legacy reversal, late inbox receipt/TTL/reopen, independent quote/capacity deadline boundaries, finance and ordinary DB/lock regressions. Unselected cases were not run. |
| Qt, final partial link | **Eight distinct selected functions / 15 test rows, exit 0**, excluding init/cleanup. Shared clock/effect policy, first-reply deadline, observation after timeout, maintenance cancellation, ordinary DGB send/balance/validation and DD coin control; Windows/Fusion. The existing QSignalSpy balance-metatype warning remains; assertions pass. |
| Compilation | **23 changed production translation units freshly compiled and all 23 pass C++17 `/Zs` with current headers**, plus six modified test units and three direct inline-record consumers. Final source/object fingerprints match. MSVC 19.43/toolset 14.43, C++20 objects, static Qt 5.15.10. These are isolated partial links; retained dependencies lack complete transitive rebuild provenance. |
| Architecture and records | Dependency/cycle checks, six positive/negative fixtures, shared change-record JSON and whitespace checks pass. Changed-path/shared-Core checks pass against trusted task baseline `69de9b6384`. No dependency policy, validation, test assertion or checkpoint guarantee was relaxed. |

Final SHA256: native
`2f4547f9b8e081d60723175173e955fc2afa21d14b318d6623a9cddc77304214`;
Qt `a6a180844ec113b9b90e0cac22465640af4f9c1b99e3274fdb453e3f5e98c48d`.
Commands, complete passing/failing logs, source/object and link provenance are
retained locally in ignored `.ai/implement-review69/`, including `runs.jsonl`
and `verification-final.json`. The runs use isolated wallets, short `TEMP`/`TMP`
and `RANDOM_CTX_SEED=0000000000000000000000000000000000000000000000000000000000000001`.
Broader retests exposed incomplete historical ownership/output fixtures and a
cursor mutation before rejected native recovery; corrected fixtures preserve
all financial assertions, and discovery now follows exact checkpoint binding.
Unsynchronized legacy observations defer closure while retaining protection.

Repository baseline, current DD architecture, wallet/Qt/test guidance and the
canonical Paymaster boundaries governed the changes. Complete clean product
builds, full functional/platform suites, Tidy and sanitizers were **not run**;
they remain operator gates with commands/prerequisites/runtime criteria in the
[runbook](digidollar-paymaster-testing.md#independent-review-regressions).

## Native intent, client retention and ordinary DD actions (2026-11-15)

Review baseline: `fb28e17dc7`. Approved shared-adapter scope: `2c3ffe8656`.
Corrections: client result retention `63737fd209`, native checkpoint intent
`9d1e613ba9`, ordinary DD availability `71140d39a9`.
The initial native intent now precedes external authority; exact predecessor
binding and adjacent DB-only repair retain the fence across repeated failures.
Authenticated client results survive damaged local artifacts, while independent
local confirmation retires only the matching leased response after durable
completion. Ordinary DD send/redemption preserve unknown availability through
amount validation and the confirmation/unlock boundary.

| Actual local check | Result and scope |
| --- | --- |
| Native, final cumulative partial link | **36 distinct selected cases / 2,070 assertions, exit 0**: 20 checkpoint cases / 580 assertions; ten client-result cases / 848; one recovery commit-failure case / 172; five adjacent ordinary selection, capital release, carrier refill, recurring reversal and retirement restart cases / 470. Includes real SQLite close/reopen, repeated initial/resume/completion failures, strict legacy/binding/tamper handling, unresolved-intent fee-input protection, damaged local artifacts, enqueue/TTL retention, failed local completion and exact retry. Unselected cases were not run. |
| Qt, final cumulative partial link | **Ten distinct selected functions, exit 0**, Windows/Fusion; init/cleanup excluded. Seven DD functions cover real zero/positive/manual/pool/unknown/repaired availability, encrypted locked stale-button refusal, overview, watch-only, redemption unlock/readiness, canonical health and ordinary DD coin control. Three `WalletTests` functions cover ordinary sending, DGB balance breakdown and send validation. The balance test emits an existing QSignalSpy metatype warning; its assertions pass. |
| Compilation | **Eight changed production translation units freshly compiled**, plus the three changed test units and regenerated DD-test MOC. All eight production units also pass C++17 `/Zs`. Four unchanged diagnostic units (RPC DD, DD health/validation and coins) were freshly compiled separately. Source/object and final binary hashes match. MSVC 19.43/toolset 14.43, C++20 objects, Qt 5.15.10 static. Retained dependencies lack complete transitive rebuild provenance. |
| Architecture and records | Working-tree dependency/cycle check, six positive/negative fixtures, change-record JSON and whitespace checks pass. Each correction commit passes changed-path/shared-Core checks against approved scope `2c3ffe8656`; the scope-only commit passed the prior `fb28e17dc7` policy. No dependency, financial-validation or checkpoint rule was relaxed. |

Final partial-link SHA256: native
`f1c72675312640914e7acd7f370fac405f53c54679b32c70a6dfbabc14099b60`;
Qt `28959b7624885b2748590e6b97143834602322ea6f28394579cc846fb7b62676`.
Exact commands, failed/passing logs, test selections and source/object hashes
remain in local ignored `.ai/implement-review-fb28/`, including
`verification-final.json` and `runs.jsonl`.
The retention regression fails with the old processing/recovery caller objects
and the new nonmutating authentication helper, then passes with the corrected
callers; this is an isolated partial-link comparison, not a complete baseline build.
The first security-test compile required qualifying `wallet::CWallet`.
An adjacent canonical-health Qt failure reproduced in the retained earlier
binary and the current link: the isolated fixture called RPC during warmup.
It now finishes warmup after context setup and keeps the exact invalid-token
metadata assertion, with the actual RPC response/error in failure diagnostics.

Repository baseline, wallet/Qt/test guidance, current DD architecture and the
canonical Paymaster boundaries/change records governed these corrections.
Complete daemon/GUI rebuilds, complete suites, functional/platform matrices,
sanitizers and Tidy were **not run** and remain operator/release checks in the
[runbook](digidollar-paymaster-testing.md#independent-review-regressions).

## Approved Mint availability follow-up (2026-11-15)

Baseline: `c4503a3c31`; operator-approved scope commit: `77f6180dcc`;
implementation: `4501f09c59`.
The last ownership-based Mint caller now uses the shared optional DGB
availability snapshot. Unknown stays unavailable, including the initial form;
pool/manual locks refresh collateral eligibility without changing ownership.
Confirmation/unlock revalidation pauses unknown availability before construction.
The obsolete ownership getter is removed after migrating every caller.

| Actual local check | Result and scope |
| --- | --- |
| Qt | **26 distinct selected cases in 16 functions, exit 0**, Windows/Fusion; init/cleanup excluded. Includes pool/manual/zero/unknown balances, privacy, unchanged database/descriptors on refusal, availability loss during accepted unlock with relocking, wallet switching/destruction, Mint limits/tiers, eight unsupported-wallet rows, ordinary DGB sending and DD coin control, AUTO consent/binding and immutable preparation. The final partial link reruns the two extended Mint regressions and Mint privacy; other selections passed before the final initial-label change. |
| Compilation | **7 changed/generated or layout-dependent translation units freshly compiled** with matching final source/object hashes: Mint, WalletModel, both changed Qt test units, unchanged Tab/Wave19 allocation consumers and regenerated Mint MOC. Both changed production units pass C++17 `/Zs`. MSVC 19.43/toolset 14.43, C++20 objects, Qt 5.15.10 static. Retained dependencies lack complete transitive rebuild provenance. |
| Local controls | Working-tree dependency/cycle check, six boundary fixtures, change-record JSON and whitespace checks pass. The scope-only commit passes the previous trusted policy; implementation `4501f09c59` passes the trusted policy from approved scope `77f6180dcc`. No dependency, financial-validation or checkpoint rule was relaxed. |

Final Qt partial-link SHA256:
`539b2f4b83e7b22d701f9416030dd56ea3507f4b76f043ec6bf3aada13f3eea6`.
Commands, complete failed/passing logs and source/object hashes remain in local
ignored `.ai/implement-mint-c450/`, including `verification-final.json`.
Retests exposed two Paymaster fixtures that used unpolled unknown balances as
zero; they now establish known zero using actual manual locks, retaining all
request/offer assertions. Corruption tests restore exact original rows, including
an originally absent pool record, after proving the normal API refuses overwrite.

Repository baseline, Qt/test/translation guidance and the canonical Paymaster
boundaries/change records governed this extension. Wallet/daemon implementations
are unchanged; native results below were not rerun. Full daemon/GUI rebuilds, complete suites,
functional/platform matrices, sanitizers and Tidy were **not run** and remain
operator/release checks in the
[runbook](digidollar-paymaster-testing.md#independent-review-regressions).

## Independent review follow-up (2026-11-15)

Baseline: `027ece20ef158d8034c604b633fb4ad69f4d0fed`; product code through
`eef58fce8e`. The five work packages share coherent exact-final index checks,
a guarded capacity/quote/recovery replay operation, status-bearing Qt DGB
availability, bounded provider history observations and explicit CLI wallet
opening. Closed quotes are not re-offered; locked exact retries add no authority.
AUTO retains selected fallback offers while Core checks exact fee inputs.

| Actual local check | Result and scope |
| --- | --- |
| Native | **62 distinct selected cases, 29625 assertions, exit 0** across isolated partial-link checkpoints; counts use the latest successful run of each case. Includes 8192-entry combined quotas, bounded client-history pages, committed deltas/abort/read-failure reset, source reload, depth-239/240 archival and reorgs, user-only closure/provider-signature protection, locked replay/new-admission refusal, damaged signatures/indexes, fair dispatch, exact finals and all 38 setup cases. The final native link reran provider final commit/replay: 1 case, 563 assertions; the preceding link passed all 38 setup cases and two replay/read-failure cases (40 cases, 918 assertions). |
| Qt | **9 distinct selected functions, exit 0**, Windows/Fusion; init/cleanup excluded. Real pool/manual locks and unknown availability retain ownership/offer choice, refresh Send eligibility and prevent a new request. Positive DGB retains the fallback pair. Includes ordinary DGB sending/validation/balance display, mint unlock/balance changes, explicit Own-DGB consent and immutable original-order restore. The final link reran the three offer-binding/consent/restore functions; the other six passed before the final fallback-pair condition change. |
| Compilation | **18 changed/generated translation units freshly compiled**, including 13 production units, with matching final source/object hashes. All 13 production units also pass C++17 `/Zs`. MSVC 19.43/toolset 14.43, C++20 objects, Qt 5.15.10 static. Retained dependencies lack complete transitive rebuild provenance. |
| Local controls | Working-tree dependency/cycle checks, trusted policy from `06ee1c7e8c`, all six boundary fixtures, change-record JSON, functional Python syntax and whitespace checks pass. No boundary rule, validation or checkpoint guarantee was weakened. |

Native partial-link SHA256:
`92ca2ce8479c1eb54ed71013985948c5587dde67875a7972c475cc3608fff952`.
Final Qt partial-link SHA256:
`2dac76fd88b25da0bf8c854b69eb120045c742a42f943e8ee16f4d97398c98b7`.
Commands, complete failed/passing logs, selections and hashes remain in local
ignored `.ai/implement-review-027/` and `.ai/implement-review-027-qt/`, including
`verification-final.json`. These are focused checks, not a complete suite run.

The delayed-index test failed against retained baseline product objects before
the fix. The provider index-lag fixture now asserts bounded waiting with unchanged
rows/budget, then successful exact replay after queued index repair; it retains
the original nonblocking deadline. Qt retests caught stale availability-only button updates and stale fee
tooltips. Corruption fixtures restore the exact injected row before cleanup and
explicitly retain the normal API's refusal to overwrite unreadable pool state.
The functional cancellation assertion uses the actual provider attempt ID after
provider signing and checks the shared financial snapshot oracle.

Repository baseline, wallet/Qt/test guidance, translation policy and canonical
Paymaster boundaries/change records governed the work. At that checkpoint the
legacy mint-widget ownership display was unchanged; the approved follow-up above
migrates it. Complete daemon/GUI rebuilds, full native/functional/platform
matrices, sanitizers and Tidy were **not run** and remain operator/release checks
in the [runbook](digidollar-paymaster-testing.md#independent-review-regressions).

## Exact-final relay, checkpoint recovery and shared setup (2026-11-15)

Review baseline: `3b9e5c5d6b2c657996be8926e9c2ea794d34b040`; implementation
through `ead31b06fb`. AP1-AP5 now respect wallet broadcast policy and randomized
relay opportunities, recover exact ordinary checkpoint mutations before wallet
loading, share bounded peer-time checks, drive CLI/Qt setup through one workflow
and share quote-validation phases. Weak legacy mutation APIs are private fixture
access. Independent checks also caught relay-round loss during index rebuild
and premature funding-consent revocation; both have explicit regressions.

| Actual local check | Result and scope |
| --- | --- |
| Native | **77 distinct selected cases, 12630 assertions**, latest successful result per case across checkpoints, exit 0; Boost seed `20261115`, fixed random context seed. Includes exact journal replay/quarantine, failed preparation/final commits, real SQLite commit denial, V5/V6 capacity, quote/budget and recovery-finance reload, mixed flags/manual locks/prefix erase, bounded relay pages, peer clocks, setup, exact finals and ordinary wallet/DD checks. |
| Native relay follow-up | The final partial link passes **7 cases, 956 assertions**: witnessed ordinary DGB admission/reannouncement, rejected stem expiry, exact stem inventory, client execution, provider crash boundaries and wallet DB checks. Four further ordinary DD/manual-selection cases pass **21 assertions**. These overlap the 77-case selection. |
| Qt | **14 setup data rows and 2 ordinary DD cases**, exit 0, Windows/Fusion; init/cleanup excluded. Covers a lost successful safety reply, precommit retry, funding, encryption, privacy and wallet/context changes. The final partial link reruns the lost-reply row and both ordinary DD cases. |
| Compilation | **40 translation units freshly compiled, including all 29 changed units**; source/object SHA256 pairs match final source. MSVC 19.43/toolset 14.43, Qt 5.15.10 static, `/std:c++20 /W3 /WX /Od /MT`. All **17 changed production units** pass C++17 `/Zs`; the isolated quote-extraction intermediate also passes. Retained dependencies have no complete transitive rebuild provenance. |
| Architecture and scope | Working-tree dependency/cycle check, six boundary fixtures, JSON and whitespace checks pass. The operator explicitly approved the two additional native relay paths. Scope commit `06ee1c7e8c` passes comparison against the review baseline; implementation passes the trusted policy from that scope commit. No checker, dependency rule, validation or checkpoint guarantee was weakened. |

Final native SHA256:
`b500c89911f1c25477cc6047a60fd2d2c0c2bcc4db6659e1ab994d6342c7dbca`.
Full Qt selection SHA256:
`fd332569ce8a9b5ba3d4e88c6968e2045edd6613ab628e557ba304011a9ff0f7`.
Final Qt follow-up SHA256:
`ca212b3090769535021c97c76ce913a759b789803054905cdf5bea6b2aadb04b`.
Exact commands, selections, logs and source/object hashes remain under local
ignored `.ai/implement-review-3b9e/` and `.ai/implement-review-3b9e-qt/`, including
`verification-final.json`. Counts above are unique cases, not sums of repeated
runs. Earlier domain/persistence selections preceded the final one-line native
relay fix; they were not all repeated in the final binary.

The ordinary DGB regression first failed with `txn-already-in-mempool`; setting
the existing native mempool-presence flag fixes Dandelion fallback without
reimplementing relay in Paymaster. The first Qt run exposed consent revocation
before funding and timed out after the failed row; the corrected workflow passes
all 14 rows without weakening timer or consent assertions. Live provider fixtures
now explicitly enable broadcasting and establish a synced tip for the separate
nonblocking-index test. Disabled-broadcast cases retain exact signed authority.
Initial compile/link diagnostics and failed runs remain in the local logs.

Repository baseline guidance, node/wallet/test conventions and the canonical
Paymaster boundaries/change record governed this work. Full daemon/GUI builds,
full native/functional suites, live-peer restart/relay matrices, million-event
resource limits, sanitizers, Tidy/plugin and cross-platform jobs were **not run**;
they remain operator/release gates in the [runbook](digidollar-paymaster-testing.md).
Journal recovery requires exact unchanged prior rows. A conflicting row or new
restore guard refuses loading; this is not generic checkpoint adoption.

## Client closure, transport retirement and durable history (2026-11-15)

Review baseline: `708693223d7fef07e65f0db756b8471e90f2c197`; code through
`a6d5c9d4b679e9464d899663d52bc60d6f78c5f7`. AP1-AP5 implement a validated
pruned-order dismissal contract, common payment/recovery transport retirement,
status-bearing durable DD history, atomic carrier-release backup reminders and
one finance-event contribution rule for current and legacy aggregation. Follow-up
checks preserved retryable history failures, ordinary state-update repair and
the queued Qt closure contract.

| Actual local check | Result and scope |
| --- | --- |
| Native checkpoint | **33 selected cases, 5338 assertions, exit 0** before the final ordinary DD callback follow-up; Boost seed `20261115`, fixed random context seed. Covers 300 completed transport sequences in one case, unresolved/other-wallet retention, frontend/background depth-240 recovery, depth-239/reorg/witness/commit vetoes, backup atomicity, legacy finance migration and ordinary DD/wallet database behavior. |
| Native follow-up | **8 selected cases, 430 assertions, exit 0**, after freshly compiling the ordinary state-update callback and its fault-injection regression. Includes durable client execution, background recovery, ordinary DD confirmation/lifecycle/manual ownership and wallet database checks. These overlap the earlier selection; they are not eight additional independent security cases. |
| Qt | **24 distinct Paymaster cases/data rows and 2 ordinary DD display cases**, exit 0, Windows/Fusion; init/cleanup excluded. Functions and limits are in the [focused runbook](digidollar-paymaster-testing.md#review-follow-up-regressions). The final partial link reran both controller functions and both ordinary DD display cases; the other GUI rows preceded the final ordinary callback follow-up. |
| Compilation | **21 changed translation units freshly compiled** (18 native, 3 Qt); source/object SHA256 pairs match the final source. MSVC 19.43/toolset 14.43, Qt 5.15.10 static, `/std:c++20 /W3 /WX /Od /MT`. All **16 changed production units** also pass C++17 `/Zs`. These are isolated partial links with retained dependencies, without complete transitive rebuild provenance. |
| Local controls | Trusted-base dependency/cycle/shared-Core checks, all six boundary fixtures, change-record JSON and working-tree/range/individual-commit whitespace checks pass. The initial new include cycle was removed through the existing wallet API; no boundary or checkpoint policy was relaxed. |

Native checkpoint SHA256:
`388397e68860b90b061a1df0535b0e01d0b5f30bf24752f958b6e06b7cb71167`.
Final native follow-up SHA256:
`63065d3ab3427c7632bb16901aa604e4eee10bcab56d95aa987d2879e9c32b47`.
Final Qt SHA256:
`ed47018390cf30bf089aa4b79c845fdad99c1f84e936c37e621b048d1d8bfc41`.
Commands, selections, logs and hashes remain in the local ignored
`.ai/implement-review-708/` and `.ai/implement-review-708-qt/` artifacts,
including `verification-final.json` and `syntax-selection.json`.

A combined Qt function selector initially ran only init/cleanup and is excluded
from these results; named functions were subsequently executed individually.
The lost-cancellation-response test also failed in the retained pre-change Qt
binary (`a64f3197d723f089eab59bb8877bfd27814e55333576cc650db2dbc78f96b479`).
It now waits for the actual queued closure operation, retaining its original
safety/editability assertions and adding an explicit cleared-request assertion;
all twelve recipientless-cancellation variants pass.

Repository baseline guidance, `src/` and wallet-test conventions, translation
policy, the canonical Paymaster integration boundaries and shared-Core change
record governed this work. Complete daemon/GUI rebuilds, complete native or
functional suites, clean restart-to-payment/network/platform matrices, sanitizers
and Tidy/plugin jobs were **not run** and remain operator/release gates in the
[runbook](digidollar-paymaster-testing.md). This evidence does not certify a
complete current-revision release.

## Persistence, capacity lifetime and concurrent preparation (2026-11-15)

Review baseline: `3ae51315d43a5e023f20fdca6173f2ff0f4d384f`; code through
`06354d94ec31ea14fd244a5f1e0a333d2e5619e6`. AP1-AP5 now share exact native persistence,
retain unsigned resource promises until proof expiry, continue admitted drain
work, project sponsored-only setup fees consistently and atomically bind client
orders/attempt preparation. Follow-up controls reject backdated resource reuse
and restore idempotent DD history/UTXO bookkeeping after native write failure.

| Actual local check | Result and scope |
| --- | --- |
| Native | **81 selected cases, 6428 assertions, exit 0**, final exclusive run; Boost seed `20261114` and fixed random context seed. Includes native write/reload/corruption, normal/recovery closure, delayed cleanup, V5/V6 checkpoint failures, backdated proof requests, drain/replay/fairness, concurrent order/rollback/sweep and DD maintenance/history. |
| Qt | **25 data rows**, exit 0: `paymasterOfferPolicyTypedValues` (12) and `paymasterGuidedSetupBoundsSafetyAndRetriesFailedStep` (13), Windows/Fusion. Init/cleanup are excluded from that count. |
| Compilation | **18 changed units freshly compiled** (15 native, 3 Qt), MSVC 14.43.34808, `/W3 /WX /Od /MT /std:c++20`; source/object hashes match. All **13 changed production units** pass C++17 `/Zs`. These are isolated partial links with retained dependencies. |
| Local controls | Working-tree dependency/cycle check, trusted-base boundary comparison, six boundary fixtures, change-record JSON and working-tree/range/individual-commit whitespace checks pass. No boundary policy or checkpoint guard was relaxed. |

Native SHA256: `72fc2759eda4f5ecda537ca0ec24dd09721fb72dda1ab4c4726ac32123e2da69`.
Qt SHA256: `a64f3197d723f089eab59bb8877bfd27814e55333576cc650db2dbc78f96b479`.
Exact selections, commands, logs, source/object hashes and syntax checks are
retained locally under `.ai/implement-review-3ae/` and
`.ai/implement-review-3ae-qt/`, including `final-selection.txt`, `runs.jsonl`,
`compiled.jsonl` and `verification.json`. Tests use isolated wallets/data and
short temporary paths. The remaining 648 registered native cases were not run in the final selection.

Initial failures remain recorded. Baseline runs reproduce obsolete prerequisites
in the existing maintenance/service tests and shared capacity-lifecycle fixture.
Their setup now supplies approved ledger state, sufficient slot value, the real
genesis and complete admission inventory for the requested user-paid model;
existing lock, readiness, replay and checkpoint assertions remain enforced.
One intermediate concurrent native/Qt run failed the cleanup test with
`PAYMASTER_DATABASE_COMMIT`. That case passes separately and in the final
exclusive selection; the intermittent cause remains undiagnosed. It is not
counted as resolved release evidence. Early fixture/probe/link/filter diagnostics
are retained too; none justified relaxing validation or checkpoint checks.

The repository AGENTS/CLAUDE reading order, contribution/architecture/source maps,
developer notes and Paymaster boundary/reuse/checkpoint rules governed this work.
No shared-Core or boundary-list expansion was needed. Clean daemon/GUI builds,
end-to-end concurrent RPC and restart-to-payment functional tests, full suites,
sanitizers, Tidy/plugin and platform matrices were **not run**; they remain
operator/release gates in the [runbook](digidollar-paymaster-testing.md).
The local order concurrency test proves its mutation contract, not the exact old
pre-selection interleaving or complete transport concurrency.

## Previous observations, maintenance history and durable client execution

AP1–AP5 following review of `b63b5ccd604fce1b7fdbf8d72c397b8c973ec1be`,
verified in the uncommitted worktree on 2026-11-14. Contracts are in the
[implementation guide](digidollar-paymaster-implementation.md); exact operator
commands and coverage limits are in the
[focused runbook](digidollar-paymaster-testing.md#review-follow-up-regressions).

| Executed check | Result and scope |
|---|---|
| Final native selections | Exit 0: **29 distinct cases / 5,674 assertions** across three bounded selections (6/8/15 cases). Current 239/0/conflicted observations and delayed wallet callbacks veto stale depth-240 pruning; wrong active block anchors, exact stempool presence/removal/witness mismatch and direct depth-one retention; atomic recovery-fee release and pruning with failed writes and chain-lock checks through ordinary and strict observed-recovery commits. Finite single/multiple-recipient history through journal failure/replay, confirmation and reopen; normal/recovery final authority, clock rollback, typed temporary fee-policy failures before preflight and between insertion/broadcast, permanent witness conflict, result/retry/startup adapters and byte/fee idempotence. Adjacent finance, maintenance, checkpoint readers, ordinary DGB coin control, DD self-send persistence and database cursors pass. No selected failures or skips. |
| Final Qt selection | Exit 0: **six functions / eight cases**, no failures/skips, using Windows/Fusion. AUTO, Paymaster and Own DGB compose transitions, accepted/canceled input dialogs, immutable restored orders and gross-amount fallback; ordinary DD coin control, labels and offer invalidation. |
| Compilation | All **14 changed C++ units** have matching freshly compiled objects from implementation/follow-up checks, plus six reached Qt allocator/fixture consumers and two regenerated moc units: **22 objects**, MSVC 14.43.34808, `/W3 /WX /Od /MT /std:c++20`. Current changed-source/object hashes checked. All **nine changed production units** pass C++17 `/Zs`; the Qt test unit also passes that syntax check. The five code prefixes additionally pass **18 source/header snapshot syntax checks**, using C++17 production and C++20 test snapshots. |
| Local controls | Working-tree dependency/cycle check, six positive/negative boundary fixtures, JSON, whitespace and changed-path/shared-Core record checks pass. Every code prefix passes the committed trusted-base comparison against scope commit `52a54eb8c907be9888b0496a3bd21eb60df273a3`; that scope commit passes against the review baseline. The explicitly authorized shared DD send-form path is recorded; forbidden paths, dependency rules, financial validation and checkpoint guarantees remain enforced. |

Code content through `80f365f0b3241a8de9d771854205ba1b20b5769f` matches
the verified changed-source content. The five code commits have separate
source/header snapshot checks; these do not establish clean intermediate product
builds or additional functional test runs.

Native SHA256: `42c6b573cde283547c262c2596c2c8b6bbc08e772285fcf5ac86d34bf510c33e`.
Qt SHA256: `6b1b7f804b850d9e55546b7e803ae05bc2f7445cff6af593016a3bded41dc388`.
Exact selections, commands, logs and source/object manifests remain locally under
`.ai/followup-review-b63-native/`, `.ai/followup-review-b63-qt/` and
`.ai/commit-review-b63/`; initial implementation evidence remains unchanged under
`.ai/implement-review-b63-native/` and `.ai/implement-review-b63-qt/`.
Native checks use Boost seed `20261114` and `RANDOM_CTX_SEED=0000000000000000000000000000000000000000000000000000000000000001`.

Failed initial checks are retained. The new stempool fixture needed actual removal
notifications before checking the wallet cache; its assertions remain intact.
The unchanged checkpoint-reader test reported `written=false` once during a
parallel preliminary run, then passed alone and in the final exclusive run;
the cause of that intermittent failure is unresolved. Two further unchanged
diagnostic runs and the final follow-up selection also pass. Follow-up mining
fixtures initially inherited MAIN: bounded diagnostics timed out before proving
the new assertions. Explicit Regtest fixtures and a pre-mining network check
correct this. Replacement-block callbacks initially completed a recovery before
its failure-injection section; the fixture now isolates that section while keeping
its assertions. Initial Qt partial links
contained old `CWallet` allocation templates; the reached consumers were rebuilt.
The minimal Qt plugin failed in a native dialog; final tests use Windows/Fusion.

These are isolated partial links with retained dependencies and incomplete
transitive-header provenance. Complete clean Windows/Linux product builds,
full/functional suites including live reorg and Dandelion propagation, sanitizers,
cross-platform builds and repository Tidy/plugin checks were not run and remain
operator gates. This evidence does not establish release certification.

## Provider closure, independent locks and client payment history

AP1–AP4 following review of `ecc7ad72cf8678f72c1fe778fecdbc3c6fe8aa81`,
verified in the uncommitted worktree on 2026-11-14. Contracts are in the
[implementation guide](digidollar-paymaster-implementation.md); operator build
and test commands are in the [focused runbook](digidollar-paymaster-testing.md#review-follow-up-regressions).

| Executed check | Result and scope |
|---|---|
| Focused native selection | Exit 0: **30 cases / 2,892 assertions**. Authenticated provider-only normal/recovery closure, exact pool/budget release, USER-only deadlines, write/commit rollback, unknown evidence, restore quarantine, cache compaction, restart/pruning, stale final commits and exact negative-result replay. Independent manual/DD/Paymaster locks through actual RPC and reload; late client-signature veto; authenticated local history repair and exact phantom-row removal; full-carrier exclusion and bound-capacity replay. |
| Adjacent native regressions | Exit 0 on the same binary: **42 cases / 1,825 assertions**. Checkpoint recovery, ordinary DD mint cleanup/persistence/spendability and lock-order safety, ordinary DGB/manual coin control, wallet creation and database cursors; refill, withdrawal, retirement, historical self-recovery and client final observation. No selected failures or skips in either run. |
| Compilation | All **30 changed C++ units** freshly compiled, plus eight reached allocators, fixture definitions and ordinary-wallet test consumers; **38 fresh units** linked with MSVC 14.43.34808, `/W3 /WX /Od /MT /std:c++20`. Current source/object hashes checked. **20 of 21** changed production units pass C++17 `/Zs`; the existing designated `RPCArgOptions` initializer in `wallet/rpc/coins.cpp` requires C++20 under MSVC. No complete C++17 build is claimed. |
| Local controls | Working-tree dependency/cycle check, six positive/negative boundary fixtures, changed-path/shared-Core records, JSON, functional Python syntax and whitespace checks pass. Committed prefixes pass the trusted-base boundary comparison using the explicit scope commit below. Its three authorized shared-path additions preserve forbidden paths, dependency rules and checkpoint guarantees. |

Code content through `8b559c144b47d5cfc461677ccc9afed95ecdc709` matches
the tested final source. The four code commits also pass **39 syntax checks**
using their own source/header snapshots: C++17 production, C++20 tests and the
existing C++20 RPC adapter. Every code prefix passes the committed boundary
comparison against scope commit `1892bbad259f9f75e4eb5097a1b6d217dabb891f`;
that scope commit itself passes against the review baseline. Commands, snapshot
hashes and committed-content comparisons are retained locally under
`.ai/commit-review-ecc7/`. These checks do not establish clean intermediate
product builds or an additional native test run.

Native SHA256:
`c1963988b1ad0fa749185a1bf254342c8d4d3ea94329cc08c42675523245867d`.
Exact selections, commands, complete logs, source/object hashes and failed initial
checks remain locally under `.ai/implement-review-ecc7/`, including
`verification.json` and `runs.jsonl`. Final checks use Boost seed `20261114` and
`RANDOM_CTX_SEED=0000000000000000000000000000000000000000000000000000000000000001`.

This is an isolated partial link with retained dependencies and incomplete
transitive-header provenance. The new DD lock owner extends the lock-value codec
and changes `sizeof(CWallet)`; reached native allocators and fixtures were rebuilt.
A clean complete product/Qt/tools rebuild, functional manual-lock scenario,
complete suites, cross-platform builds, sanitizers and repository Tidy/plugin
checks were not run and remain operator checks. Implementation and independent
source checks do not establish release certification.

## Accounting continuity, arrival observations and bounded wallet lookups

AP1–AP6 following review of `47eccd5f971a4616b2bd4e8874b4b95b2b5f4f73`,
verified in the uncommitted worktree on 2026-11-14. Contracts are in the
[implementation guide](digidollar-paymaster-implementation.md); the exact native
selection and separate operator checks are in the
[focused runbook](digidollar-paymaster-testing.md#review-follow-up-regressions).
Consensus, checkpoint guarantees and valid wire/record encodings are unchanged.

| Executed check | Result and scope |
|---|---|
| Final combined native selection | Exit 0: **52 cases / 2,920 assertions**, no selected failures/skips. Missing policy/ledger pairing and denied automatic refills; finite setup and whole-slot refills; real authenticated BIP324 arrival classification through disconnect; unknown-origin deferral and clearnet rejection at recovery intake; publisher/receiver size bounds and name allocation; atomic unsigned-client cleanup preserving newer locators; signed alternative-recovery completion and historical reconciliation/reorgs; warm historical-source read counts with 1,000 unrelated transactions, shared selection observations and abort/future-history vetoes; ordinary DGB/DD selection, locks and wallet database behavior. |
| Compilation | All **18 changed C++ units** freshly compiled, plus six direct consumers/support units, with MSVC toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`, then linked. Source/object hashes checked. **11 of 12** changed production units pass C++17 `/Zs`; `wallet/interfaces.cpp` encounters the pre-existing designated initializer at its migration adapter, which MSVC requires C++20 to parse. No full C++17 build is claimed. |
| Local controls | Dependency/cycle check, six positive/negative boundary fixtures, current changed-path/shared-Core records, JSON and whitespace checks pass. The scope record names four necessary shared adapters added to the path list for the authorized APs; dependency restrictions, forbidden paths and financial/checkpoint validation remain unchanged. |

Code content through `4fa58fa83bdceeba32cc221e08632b3ae6cd391e` matches
the tested final source. The six code commits additionally pass **24 syntax
checks** using staged source/header snapshots: C++17 production, C++20 tests
and the existing C++20 migration adapter. Every code prefix passes the committed
boundary comparison against scope commit
`eb1f58404516b7c35e9143797132721e7887bf4f`.
Commands, commit/blob identities and source-content comparisons are retained in
`.ai/commit-ap1-ap6-47ecc/`. These checks do not establish clean intermediate
product builds or an additional native test run.

Native SHA256:
`2b6ad123b3e13dbaf73a212c7d99a6bb240c9dc5ec00f03784230542e3db4dff`.
Commands, logs, source/object hashes and executable identity are retained locally
under `.ai/implement-ap1-ap6-47ecc/`, including `verification.json` and
`runs.jsonl`. Initial failed compile/link/test checks remain recorded; corrected
fixtures establish real listener admission and valid provider policy/endpoint
before exercising the unchanged production checks.

This is an isolated partial link with retained dependencies and incomplete
transitive-header provenance. Clean product builds, Qt, full native/functional
suites, cross-platform builds, sanitizers, the repository Tidy plugin and long
fuzz/live-network campaigns were not run; they remain operator/release checks.

## Pool history, bounded decoding and local recovery completion

AP1–AP6 based on `17db53cde8423ba9790b62b0d00531d062ed8de1`, verified
on 2026-11-09. Code content through `41e03ab53659468816812ee94ac5f9cdfcba55e3`
matches the final native run; subsequent edits only document the contracts and
verification. Existing protocol/record versions are unchanged; retired pool
dispositions have new versioned history keys. Commands and operator checks are
in the [focused runbook](digidollar-paymaster-testing.md#review-follow-up-regressions).

| Executed check | Result and scope |
|---|---|
| Final native retest | Exit 0: **25 cases / 3,171 assertions**. Covers 300-output pool history, protected before-images during same-pass retirement, spent withdrawal source pruning/reorg restoration, persistent releases, rollback/future row and marker rejection, V5/V6 allocation limits, automatic-start paging, both capacity mutation callers, exact recovery at 239/240 confirmations, disconnect, wrong witness, fee settlement, incoming-result retention, idempotency, ordinary DGB/DD spendability and wallet database behavior. |
| Qt | **Eight functions / 27 feature rows**, zero failures/skips, Windows/Fusion. Includes all 20 review/cancellation variants; expiry cleanup lag, signed resumability, exact effect parameters, reply generations, lost replies, wallet change and delayed callbacks. |
| Compilation | All **19 changed C++ units** freshly compiled and linked with MSVC 14.43.34808, `/W3 /WX /Od /MT /std:c++20`; 26 fresh units in total including direct decoder consumers and two ordinary-wallet test consumers. All 13 changed production units plus five decoder consumers pass C++17 `/Zs`. Source/object hashes checked. |
| Local controls | Trusted baseline dependency/cycle and shared-Core boundary checks, six positive/negative boundary fixtures, JSON and whitespace checks pass. No boundary-policy or validation exception. |

Native SHA256: `161f39e35f1b96cbff44b13363be18c6191f2d2a96be732f723ba94812a00dad`.
Qt SHA256: `fc652e0ac7c0fdc0d1a3aeddba2b54f614eee614dc4fb95a3925d83a3ec60c30`.
Commands, full logs and source/object manifests are retained locally under
`.ai/implement-ap1-ap6-17db53/`. Failed initial runs remain recorded: they exposed
a completion ordering regression affecting authenticated-result TTL retention,
fixtures that overwrote intentionally unreadable pool records, missing test
indexes and partial-link selection of retained inline decoders. A separate
automatic-service fixture lacked its expected pending target; that failure also
reproduced with the retained baseline executable. The final run includes the
corrected fixture and retains its original state assertion.

These are isolated partial links with retained dependencies and incomplete
transitive-header provenance. Clean product builds, complete native/Qt/functional
suites, cross-platform builds, sanitizers, the repository Tidy plugin and long
fuzz/live-network campaigns were not run. They remain operator/release checks;
use the configured rebuild and matrix commands in the runbook.

## Maintenance release, missing recovery results and archive work

Packages 1–5 based on `81ea7a772dcf0287df00980aaaa28886e66201ec`,
verified on 2026-11-09. The committed code at
`fcfb959a8770b4d96c27c17f4353cffde081f2c3` matches the tested source content.
Contracts are in the [implementation guide](digidollar-paymaster-implementation.md);
commands and operator checks are in the
[focused selection](digidollar-paymaster-testing.md#review-follow-up-regressions).
No consensus, wire or persisted record version changed.

| Executed check | Result and scope |
|---|---|
| Combined native retest | Exit 0: **91 cases / 52,727 assertions**, no selected failures/skips. Includes complete withdrawal absence proofs beyond a history page; missing-result recovery in mempool and after confirmation/expiry; changed-witness rejection; warm finance pruning/abort/cold rebuild; 1,000-commit candidate lookup and bounded 150-session repair; neighboring maintenance, successor, recovery archive/reorg, manual-lock, ordinary database and DD spendability cases. |
| Qt | **Four functions / eight feature rows**, zero failures/skips, Windows/Fusion. Handler exceptions discard queued continuations and invalidate previews; wallet change/destruction, fresh refresh, preparation continuation, privacy and finance wallet binding pass. |
| Compilation | All **13 changed C++ units** freshly compiled and linked with MSVC toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`. All nine changed production units pass C++17 `/Zs`. Source/object hashes and committed source content were checked. |
| Local controls | Dependency/cycle lint, six boundary fixtures, each code-commit prefix against the unchanged baseline policy, JSON and whitespace checks pass. No policy or financial-validation exception. |

Native SHA256: `d5ef6ccb03c055d0f2193a77f96de6e54aeef37cdc6d680a2dae7f91df3221eb`.
Qt SHA256: `7df710c07b6c7408a455c7373e667460cd33cc2f2477a545c652ec69f7f2b56f`.
Full commands, logs, source/object hashes and commit partitions are retained under
`.ai/implement-packages-81ea7a7/`, including `verification.json` and `runs.jsonl`.
Initial new fixtures failed on synthetic wallet/spend cleanup, an unset processed
height and a missing overwrite flag; corrected fixtures passed the final retest.
Their failed compile/test statuses remain in the logs.

These are isolated partial links with retained dependencies, without complete
transitive-header provenance. Clean product builds, complete functional/native/Qt
suites, cross-platform builds, sanitizers, the repository Tidy plugin and long
fuzz/live-network campaigns were not run and remain operator/release checks.

## Service, client budgets and bounded background work

AP1–AP5 on `bb7df87700fc9a439e15ab47dbea8baf31fdc1b8`, verified in the
dirty worktree on 2026-11-08. Current contracts and reproducible commands are in
the [implementation guide](digidollar-paymaster-implementation.md),
[client contract](digidollar-paymaster-integration.md#offer-selection-and-presentation)
and [focused test selection](digidollar-paymaster-testing.md#review-follow-up-regressions).

| Executed check | Result and scope |
|---|---|
| Combined native selection | Exit 0: **47 cases / 42,243 assertions**, no selected failures or skips. Covers signed payment during pending finite setup; shared fee admission/observation and RPC offers/status; 1,025-session background and periodic recovery paging; cold/warm final indexes; compact finance corruption; atomic expiry, signed recovery archival/reorgs, commit failures, restore/checkpoints, manual locks and ordinary DGB/DD wallet/database regressions. |
| Qt | **9 functions / 37 feature rows**, zero failures/skips, Windows/Fusion. Lost reply requires a fresh snapshot; warnings and completion dialogs tolerate wallet changes/destruction; fallback, exact recovery, expiry and all 20 review/cancellation variants pass. Test registration was freshly generated from the current header. |
| Compilation | All **22 changed C++ units**, two ordinary-wallet test consumers and Qt test registration freshly compiled with MSVC 14.43.34808, `/W3 /WX /Od /MT /std:c++20`. All 22 changed units also pass C++17 syntax checks. Source/object hashes were checked. |
| Local controls | Dependency/cycle lint, six boundary fixtures, changed paths/shared-Core records against unchanged HEAD policy, JSON and `git diff --check` pass. No boundary-policy or financial-validation exception. |

Native SHA-256: `46a7bf3f27231492ffced57ff742863fe55ebf6753db57d1126f90c0b50c7e94`.
Qt SHA-256: `4f6b92d172dc7dec00766313b0bda65e94e94ec1934d81ab9b92da4661705e3b`.
Logs and source/object manifests are local under `.ai/implement-ap1-ap5-bb7df877/`.
These are isolated partial links with retained dependencies, without complete
transitive-header provenance. Clean product builds, full functional suites,
sanitizers and cross-platform release checks remain operator work. Complete
financial absence proofs and cold/startup reconstruction remain deliberate full
operations; background enumeration and periodic recovery use bounded pages.

## Persistence and native execution recovery

AP1–AP6 follow-up on `8b34d33e308370323ab773673da0cf3005dceed2`, checked in
the dirty worktree on 2026-11-08. Contracts are in the
[implementation guide](digidollar-paymaster-implementation.md#wallet-lifecycle)
and [client integration guide](digidollar-paymaster-integration.md); reproducible
commands and remaining operator work are in the
[test runbook](digidollar-paymaster-testing.md#review-follow-up-regressions).
This adds immutable `pmnativeexec` version 1 and client-order version 2 with
read-only version-1 compatibility. The checkpoint file layout stays at version 2;
consensus and wire rules are unchanged.

| Executed check | Result and scope |
|---|---|
| Native final combined selection | Exit 0: **56 distinct cases / 3,611 assertions**, no selected failures/skips (`verified-native-final-v2.log`). Covers unreadable policy/ledger setters; native transaction-write/accounting failures and restart; exact bytes, protected fee inputs, abandoned/conflicted transactions, tampering and stale clones; adjacent checkpoint commit gaps; accepted unsigned fallback/expiry; immutable selection pairs and legacy reads; all three cancellation callers; raw session paging; independent authority errors; ordinary locks and database cursor backends. |
| Qt | Four selected functions / **24 feature rows**, zero failures/skips, Windows/Fusion. Exact native-record/RPC/Qt preferred-pair restoration, empty intermediate pages before session selection, discovery errors/detachment and the detail-action matrix. The last native changes were followed by fresh links and repeated selections on both final executables. |
| Compilation | All 22 changed non-fuzz C++ units and nine direct consumers/support units freshly compiled: MSVC toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`. Source/object hashes match. All 23 changed C++ units pass C++17 `/Zs`; the persistence fuzzer also passes C++20 syntax with `/Zc:preprocessor`. Syntax checks do not establish a fuzz campaign. |
| Local controls | Dependency/cycle check, six positive/negative boundary fixtures, changed-path/shared-Core records against unchanged HEAD policy, JSON and `git diff --check` pass. No allowlist, validation or checkpoint exception. |

The ten code commits additionally pass 41 exact-index syntax checks
with staged source/header snapshots: C++17 production and C++20 tests,
including Qt and the conforming-preprocessor fuzz check, with `/W3 /WX`.
Each prefix passes the boundary checker against unchanged `8b34d33e30`
policy. Logs and commit/blob identities are retained under
`.ai/commit-review-ap1-6-8b34/`. These checks do not establish clean
intermediate product builds; the final product source is byte-identical
to the tested implementation.

Commands, full logs, source/object/header hashes and executable identities are
under `.ai/implement-review-ap1-6-8b34/verification.json` and `runs.jsonl`.
Final native SHA256:
`2870e5558b4699937adb71d6294206fa1e9bdfd1d0627e94a2039516dfd6488a`.
Final Qt SHA256:
`010499264178d947067f51bc0131dadb5bfa3163f833341f24d8aeca922b6a2c`.
These are isolated partial links with retained dependencies, **not clean product
builds or complete transitive-header provenance**. An initial Qt partial link
crashed before a feature result; its allocating consumer and test support were
freshly compiled before the passing selections. Earlier failed native/Qt and
syntax-run statuses remain in `runs.jsonl`; successful results above exclude
intermediate failed checks.

Not executed: full product rebuild, complete native/Qt/functional suites,
cross-platform/C++17 product builds, sanitizers, Tidy plugin, long fuzzing and
live-network acceptance. The functional crash/restart matrix, including both
native retirement legs, remains an operator check. Legacy pending checkpoints
without an exact journal remain fenced; no blind marker clearing is supported.

## Maintenance, replay caches and shared observations

AP1–AP6 corrections based on `4b271d56805fe65f058e3707e8aa5dff7ebf1997`,
checked in the dirty worktree on 2026-11-08. Current contracts are in the
[implementation guide](digidollar-paymaster-implementation.md); focused and
operator commands are in the [test runbook](digidollar-paymaster-testing.md#review-follow-up-regressions).
No consensus, wire or persisted record version changed.

All 34 changed C++ production/test units were freshly compiled with MSVC
19.43.34810 / toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`, and passed
C++17 `/Zs` syntax checks. The combined native executable is an isolated partial
link with retained dependencies, not a clean product or complete transitive-header
provenance. Commands, full logs, source/object/header hashes and final test
selections are under `.ai/implement-ap1-6-4b271d56/`; component build manifests
are referenced by its `verification.json`.

| Executed check | Bounded result |
|---|---|
| Endpoints, response leases, lifecycle and finance | 10 cases / 614 assertions pass (`test-1794134576576380400`). IPv4/IPv6/Tor and explicit loopback, I2P/port rejection before queue/connection work, retained response retry, read-only lifecycle matrix and authenticated transfer economics at all three finance entry points. |
| Capacity and recovery intake | 7 cases / 9,737 assertions pass (`test-1794134590144289000`). Count/byte pages, orphaned normal/unsigned/signed/archived recovery caches, restart, delete/write/commit failures, exact archived-final replay and actual wallet quote intake retaining local failures without signing. Chain/quota fixtures dominate the assertion count. |
| Maintenance and role/control signing | 20 cases / 1,085 assertions pass (`test-1794134650366831200`). Both source locks, post-admission DD/fee locks, saved policy/revision, finite/recurring approvals, actual legacy setup execution/migration, missing V2 authority, whole-slot refill, DD history and partial-commit fences; seven wallet PSBT cases retain role and exact control-proof checks. |
| Ordinary adapters | Six cases / 978 assertions pass (`test-1794134709424361600`, `test-1794134744058190800`). Existing wallet DB range/prefix cursors, ordinary node construction and Direct reader/permit teardown. The first command matched three network cases; the corrected `db_tests` selection separately executed all three DB cases. |
| Local controls | Dependency/cycle checks, six boundary fixtures, changed-path/shared-Core records against unchanged HEAD policy, JSON, functional Python syntax and `git diff --check` pass. No policy exception or validation/checkpoint relaxation. |

The eight code commits additionally passed 40 exact-index syntax checks
using staged source and changed-header snapshots: C++17 production and
C++20 test units with `/W3 /WX`. Each committed prefix passes the boundary
checker against unchanged `4b271d5680` policy. Commands, hashes and logs
are under `.ai/commit-ap1-6-20261108/`. These are syntax checks, not clean
intermediate product builds.

The final native SHA256 is
`66e109e8ba5164c19bea435a1bee5d21e4c77d487a33446db10e19dff1a6c514`.
The 43 distinct passing cases / 12,414 assertions above exclude earlier failed
fixture runs and skipped cases. Earlier failures and the pre-legacy binary are
retained separately; named wallets, bounded inbox identity, physical tombstone
reads, erase-aware failure injection and loaded archive-wallet state corrected
fixture assumptions while preserving their financial assertions.

The actual RPC cross-check in `wallet_paymaster_operator.py` was extended and
syntax-checked, but no current daemon functional, GUI, clean Windows/Linux
product build, complete suite, sanitizer or fuzz campaign was run. Existing
release requirements remain operator checks, including ordinary DGB/DD flows,
real transport/load, backup/restore and cross-platform coverage.

## Setup revocation, exact retries, broadcast and confirmation observation

R1–R5 corrections based on `a7dd1342d395a53975c2209ab550e25791a00e4b`,
checked in the dirty worktree on 2026-11-08. Current contracts and the journal
V2 downgrade restriction are in the [implementation guide](digidollar-paymaster-implementation.md)
and [pool setup guide](digidollar-paymaster-pool-setup.md). Valid request-ID wire
bytes remain unchanged; decoding now rejects oversized lengths before allocation.

All 15 changed C++ production/test units, two unchanged Qt allocation/model
consumers and regenerated test MOC were freshly compiled with MSVC 19.43.34810 /
toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`; Qt is static 5.15.10.
Native/Qt executables are isolated links with retained dependencies, not clean
products or complete transitive-header provenance. Commands, unique logs,
source/object/header/binary hashes and `source-freeze.json` are retained under
`.ai/implement-r1-r5-20261108/`; component compile/related-test evidence is under
`.ai/r1-provider-20261108/`, `.ai/r2-client-20261108/` and `.ai/r4-qt-20261108/`.

| Executed check | Bounded result |
|---|---|
| Combined native | 32 selected cases / 3,613 assertions pass, exit 0 (`test-1794128888993195800`). Covers setup revocation after pruning/reopen, finite history admission, atomic authority/journal writes, legacy/future records, original-input retries and early conflicts, disabled broadcasting without new funding effects, protected unsubmitted transactions, exact refill accounting/submissions, bounded decoding and three ordinary DB cursor cases. Unselected cases are skipped and excluded. |
| Combined Qt | Four functions / 16 distinct feature/data rows pass, zero failures/skips: real wallet-tip signals, fresh closure before New Transfer, modal completion lifetime/reorg and existing offer clearing. Two additional self-recovery repetitions also pass; init/cleanup and repetitions are excluded from distinct coverage. Windows/Fusion, logs `qt-1794129200711068600`, `qt-1794129286543213000`, `qt-1794129312214377200` and `qt-1794129350824304300`. |
| C++17 | The nine modified production units pass targeted `/Zs /std:c++17` checks with the same warning policy. This does not establish a linked C++17 or Linux product. |
| Local controls | Dependency/cycle checks, six boundary fixtures, changed-path/shared-Core record checks against unchanged HEAD policy, JSON and `git diff --check` pass. No boundary or checkpoint rule was relaxed. |

For the five code commits, 18 targeted syntax checks pass against the exact
indexed source and changed-header snapshots: ten production checks in C++17
and eight test checks in C++20, retaining `/W3 /WX`. Each committed prefix also
passes the boundary checker pinned to `a7dd1342d3`. Intermediate snapshots,
commands and results are under `commits/` in the artifact directory above;
`candidate-verification.json` binds them to the final linear series. These are
syntax checks, not complete intermediate product builds.

The native SHA256 is
`4565776fe34e125e6a97709b87e26dca1109332370be5abec08290cbf4206f02`;
Qt is `61bca39b6731b3310f6a0db7d842ba18e678e444dcca72cb09738595e8ea5cc0`.
Initial compile/link and fixture failures remain separate from final passes.
Retained inline serialization objects initially won COMDAT selection in the
partial link; current objects now precede retained objects. A Qt wait predicate
started another worker after success; its synchronization was corrected and a
freshness assertion added. Financial, checkpoint and signal assertions remain.
Synthetic refill fixtures capture exact submission through a forwarding test
chain; mocked acceptance does not establish real mempool validity. No full
product build, daemon functional run, complete suite, sanitizer or fuzz campaign
was executed. Operator commands, prerequisites, runtime and success criteria
remain in the [test runbook](digidollar-paymaster-testing.md).

## Unsigned authority, signing deadlines and executable service

Corrections A–G based on `d698e6328bbde2f8b30ac9f6a941832c1d6dfdce`,
checked in the dirty worktree on 2026-11-08. Current contracts are in the
[implementation](digidollar-paymaster-implementation.md); focused commands are
in the [test runbook](digidollar-paymaster-testing.md). No consensus, wire or
persisted record format changed. The explicit A–G request includes E's narrow
shared TCP logging integration, recorded in the change record and boundary policy.

Twenty-eight C++ units (20 production, eight test) were freshly compiled using
MSVC 19.43.34810 / toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`; Qt is
5.15.10. Isolated native/Qt links reuse remaining objects/libraries and existing
MOC. These are targeted builds, not clean products or complete transitive-header
provenance. Commands, source/object/header/binary hashes and final logs are under
`.ai/correct-ag-20261108/` (`runs.jsonl`, `compiled.jsonl`, `verification.json`,
response files and native/Qt test logs).

| Executed check | Bounded result |
|---|---|
| Native | 130 selected cases / 164,799 assertions pass on the final native link. Includes independent valid/corrupt/future authority and idempotent release denial with unchanged DB/locks, accepted unsigned cancellation and authenticated negative results, deadline expiry while waiting for the signing lock with unchanged PSBT, per-model readiness/announcement/budget intersection, fee-cap boundaries, timely durable normal-payment retries after capacity TTL, strict recovery expiry, saved-signature decoding and ordinary DD reservation/network/transport controls. |
| Qt | Four selected functions, 11 feature/data rows pass, zero failed/skipped: offer-response bounds 100/101/1024/1025 with excluded entries before the eligible offer, eight fee-warning configurations, signed recovery after quote expiry and wallet snapshot binding. Eight init/cleanup rows are excluded from the feature count. Windows platform/Fusion. |
| C++17 | All 20 modified production units pass current-source `/Zs /std:c++17` with the same warning policy. No linked C++17 product is claimed. |
| Commit snapshots | 38 targeted `/Zs` checks pass against the prepared intermediate source/header snapshots: 26 production checks in C++17 and 12 test checks in C++20, retaining `/W3 /WX`. The index is compared with these snapshots during staging. Artifacts are under `.ai/commit-ag-20261108/`; no complete intermediate product build is claimed. |
| Local controls | Working-tree dependency/cycle checks, six boundary fixtures, changed paths/shared-Core records under the current explicitly extended policy, JSON and whitespace checks pass. This does not certify the historical task/official-baseline changed-path comparison. |

Initial compilation/link, fixture and unsupported offscreen-platform attempts
are separate from the final successful checks. The restart fixture now imports
the same keys/scripts through extended-key descriptors: this Core's literal
`tr(WIF)` public serialization/constant-key lookup loses odd-Y private-key
availability after reload. The new fixture regression explicitly verifies both
parities, locked-state denial and encrypted reload; the general descriptor
reader is outside these corrections. No full product rebuild, daemon
functional run, fuzz campaign, sanitizer or complete suite was executed. Those
operator/CI checks remain required in the test runbook.

## Checkpoint fences, stop exclusion and exact restart

Review follow-up based on `002375aa29993dd387294ce3e7e05e39f2a9f1cc`,
checked on 2026-11-07. Contracts and migration behavior are in the implementation
and integration guides; focused selectors are in the test runbook. This adds
independent client-order metadata and terminal recovery archival keys, while
preserving wire, PaymentSession and tombstone formats and request-hash bytes.

Thirty-six C++ source units were freshly compiled (26 production, ten test/fuzz),
plus regenerated Qt test MOC. MSVC 19.43.34810 / toolset 14.43.34808 uses
`/W3 /WX /Od /MT /std:c++20`; Qt is 5.15.10. Isolated native/Qt links reuse
remaining objects/libraries. These are not clean product builds or complete
transitive-header provenance. Commands, source/object/binary hashes and complete
logs are retained under `temp/paymaster-implement-002375aa/` in `compiled.jsonl`,
`runs.jsonl`, the native/Qt provenance JSON files and `verification.json`.

| Executed check | Bounded result |
|---|---|
| Native | 37 distinct cases / 27,890 assertions pass across the isolated native links. Covers pre-commit rejection without a checkpoint fence, retained post-commit uncertainty, immediate no-broadcast DD tracking/history, actual Stop/work exclusion, exact original orders including a pre-reservation sweep restart, opaque historical proofs, real 239/240-confirmation recovery archival/reorgs, exact replay, finance and ordinary DD/DB cursor regressions. Repeated cases count once. The final direct-facade replay case uses `native-v5`: stopped, absent and disabled managers with a locked wallet and unchanged complete DB/accounting. |
| Qt | Six selected functions pass on `qt.exe`, zero failures/skips: native-record/RPC/Qt exact-order roundtrip and related restore, fallback, action, signed-recovery and snapshot cases. Windows platform/Fusion; 22 lifecycle/data rows include 12 init/cleanup rows. |
| C++17 and persistence fuzz codec | All 20 modified production translation units and the extended persistence-fuzz codec pass current-source `/Zs /std:c++17`; fuzz uses `/Zc:preprocessor`. The codec also compiles in C++20. No fuzz campaign or linked C++17 product is claimed. |
| Local controls | Working-tree dependency/cycle checks, six boundary fixtures, changed-path/shared-Core records against HEAD policy, JSON and whitespace checks pass. |

Initial compile, selector and fixture failures remain in the logs; final fixtures
preserve wallet-height, key-lock, financial and independent-checkpoint assertions.
Archival bounds active recovery processing, not total disk history or existing
complete commit scans. No new daemon, full suite, functional, sanitizer,
Tidy-plugin or clean supported-platform product result is claimed. Those
operator/CI checks and commands remain in the test runbook.

## Exact execution, authorization commits and unavailable balances

Corrections based on `9bd53997af884691940a696d1c4030120419a887`,
checked on 2026-11-07. Thirty translation units were freshly compiled
(18 production, 12 test), including direct consumers of changed balance and
reservation layouts. MSVC 19.43.34810 / toolset 14.43.34808 uses
`/W3 /WX /Od /MT /std:c++20`; Qt is 5.15.10. Isolated links reuse remaining
objects/libraries and existing MOC, so they are not clean product builds or
complete transitive-header provenance.

| Executed check | Bounded result |
|---|---|
| Native | 37 distinct cases / 2,756 assertions pass on `temp/paymaster-commit-20261107/native.exe`: eight direct regressions, 27 related DD/store/recovery/backup cases and two transport cases. Covers exact stale-input vetoes, unknown authority before release, first provider recovery flag-write/commit rollback, reload, exact replay repair and existing ordinary DD accounting. |
| Qt | Six functions pass on `temp/paymaster-commit-20261107/qt.exe`, zero failed/skipped feature cases: unknown availability with retained owned total, watch-only, send/overview wallet binding, privacy and ordinary DGB balance. Windows platform/Fusion; init/cleanup are excluded. |
| C++17 | All 16 modified production translation units, the transport test and four Paymaster fuzz registrations pass `/Zs /std:c++17`. Fuzz checks use `/Zc:preprocessor` in both language modes. The additional provider-RPC/fuzz aggregate changes also compile in C++20; existing designated initializers elsewhere in Core remain outside this correction. No complete Linux/C++17 product build is claimed. |
| Intermediate commits | Forty targeted C++20 syntax checks pass against the exact source and changed-header snapshots of the ten-step series, including reached ordinary callers. This does not establish clean full builds of each commit. |
| Recovery negative control | Recompile only the original HEAD recovery translation unit against the current remaining objects. The unchanged new test fails with Exit 201 and ten assertions at missing flag/atomic rollback/reload/replay checks. Current code passes; this is a causal single-unit control, not a historical full build. |
| Architecture/local controls | Working-tree dependency/cycle checks, six positive/negative fixtures, approved-policy changed-path/shared-record checks, JSON and whitespace checks pass. The operator explicitly approved four additional shared header/test paths; dependency/forbidden-path rules and fixtures remain unchanged. |

The transport follow-up `4edb3a7f42`, checked on 2026-11-07, replaces five
designated aggregate blocks in `net.cpp` using the operator-approved scope
recorded in `6e8efb8908`. The actual `net.cpp` and unchanged `net_tests.cpp`
each compile in C++17 and C++20 with the MSVC toolchain above. An isolated link
of their C++17 objects with reused remaining objects/libraries passes 12 selected
cases / 144,663 assertions on `temp/paymaster-cxx17-transport-20261107/native-v3.exe`
with `--random=487619`: seven Paymaster network cases, ordinary node/listen-port
checks, BIP324 transport and two channel authentication cases. A token scan finds
no C++20 candidates in 148 Paymaster-owned C++ files or the shared adapter.
Exact commands, source/object/binary hashes and logs are retained in that
directory's `applied-verification.json` and adjacent artifacts. These targeted
results do not replace clean product builds, Linux/C++17 or the release gates below.

Commands, hashes, complete logs and failed attempts are retained under
`temp/paymaster-af-fixes-20261107/` (`compiled.jsonl`, `runs.jsonl`,
`native-v4.json`, `qt-v2.json`, `negative-recovery.json`, `verification.json`).
The additional C++17 adapter compiles, final relinks and repeated native/Qt
checks are under `temp/paymaster-commit-20261107/` (`compiled.jsonl`,
`runs.jsonl`, `native.json`, `qt.json`, `verification.json`).
Initial compile errors and Windows test teardown failures with 263-character
checkpoint paths remain in the logs. Final runs use a short workspace-local
temporary directory and retain every checkpoint assertion.
No full-product, functional, sanitizer or complete-suite result is claimed;
the operator/CI commands and prerequisites remain in the test runbook.

## Pool atomicity, recovery and derived-history integrity

Working-tree corrections based on `343cf789e8204762d9b768b9b79dccb8959a1896`,
checked on 2026-11-07. The implementation/operator guides own behavior and the
test runbook owns selectors. No consensus, wire or persisted record format
changed. Shared-Core additions are recorded in the change record.

Eighteen translation units (11 production, seven test) were freshly compiled
with MSVC 19.43.34810 / toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`.
Qt 5.15.10 MOC was regenerated and compiled for the new test slots. Isolated
native/Qt links reuse remaining objects/libraries; they establish neither a clean
product build nor complete transitive-header provenance. Commands, hashes,
full logs and failed attempts are retained under `temp/paymaster-af-20261107/`
(`compiled.jsonl`, `runs.jsonl`, `native-v3.json`, `qt.json`, `verification.json`).

| Executed check | Bounded result |
|---|---|
| Native | 64 distinct cases / 23,304 assertions pass after removing overlap: 16 new cases plus related fee/selection, recovery authorization, whole-slot refill, conflict/restart, notification/rollback, 100,000-event warm finance and ordinary database cursor regressions. Bulk comparator/fixture assertions are not separate security scenarios. |
| Qt | Six selected functions / nine feature cases pass, zero failed or skipped feature cases, Windows platform/Fusion. Includes structured uncertain recovery errors, explicit Own DGB selection, unresolved maintenance, and existing live send/recovery/timeout paths. Init/cleanup are excluded; existing style-property warnings remain in the logs. |
| Pool negative control | The unchanged new stale-snapshot test fails with prior application/wallet objects matching HEAD (Exit 201): the newly appended pool entry is lost. Current objects pass. This is a narrow causal check, not a historical complete-build result. |
| C++17 and local controls | All 11 modified production translation units pass `/Zs /std:c++17`. Working-tree dependency/cycle checks, six boundary fixtures, changed-path/shared-Core checks against HEAD policy, JSON parsing and whitespace checks pass. |

Initial compile and fixture failures remain in the logs. Fixture corrections
retain confirmation, budget and bounded-scan assertions; no validation, lint or
compiler policy was weakened. No new daemon, functional, sanitizer, complete
suite or supported clean-product build is claimed. Those operator/CI checks
and their copyable commands remain in the test runbook.

## Maintenance, approval and finance corrections

Working-tree corrections based on `c055dd7a9cdd64b248424724ebeb9c04b2fbb1bf`,
checked on 2026-11-07. Contracts are in the implementation/operator guides;
the test runbook owns selectors. No consensus or wire rules changed. Recovery
finance adds event kind 5; `SendController::View` adds an observation flag.

Thirty-three translation units (25 production, eight test) were freshly compiled
with MSVC 19.43.34810 / toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`.
This includes unchanged `wallet/paymasterdb.cpp` for the recovery-notification
overload and all five direct consumers of the changed send-controller layout.
Isolated native/Qt links reuse remaining objects/libraries and existing Qt
5.15.10/MOC; they are not clean product builds or complete header provenance.
Commands, source/object/binary hashes, failures and full logs are retained under
`temp/paymaster-packages-1-7/` (`compiled.jsonl`, `runs.jsonl`,
`native-v5.json`, `qt-v5.json`, `verification.json`).

| Executed check | Bounded result |
|---|---|
| Direct native corrections | Exit 0 in disjoint selections of 14 cases / 950 assertions and two cases / 17 assertions on `native-v5`. Covers maintenance conflict/restart and stale pool reuse, old-quote signing veto, preview entry points, atomic policy binding, recovery accounting/replay, exact maintenance fees and atomic historical repair, unavailable evidence, reputation read statuses and quote-template parity. |
| Related native regressions | Exit 0: 21 additional cases / 2,028 assertions on `native-v5`, including role-limited signing, V5 durable authorization, provider/recovery pre-signature guards, financial migration/notifications/rollback, setup parity and budget retention. The native selections are disjoint: 37 cases / 2,995 assertions. |
| Qt | Seven selected functions / 49 feature cases pass, zero skips; Windows platform/Fusion. Final six functions use `qt-v4`; reviewed reserve restoration uses `qt-v5` after a test-fixture-only revision correction. Init/cleanup are excluded. Existing style-property warnings remain in logs. |
| C++17 syntax | 22 modified production translation units pass `/Zs /std:c++17`. `wallet/rpc/paymaster_provider.cpp` fails at the pre-existing `RPCArgOptions{.skip_type_check = true}` initializer (also present in HEAD); its C++20 compilation passes. No complete C++17 build is claimed. |
| Preview negative control | The same ten preview assertions also pass with only pre-fix `paymasterproviderops.cpp` substituted from HEAD. This release configuration omits `DEBUG_LOCKORDER`; the control does not reproduce the lock assertion and is not causal runtime evidence for the lock fix. A complete lock-debug build remains required. |
| Local controls | Working-tree dependency/cycle checks, six boundary fixtures, changed-path/shared-Core-record checks against HEAD policy and whitespace checks pass. |

Initial include/fixture failures and isolated-link response mapping failures
remain in the logs. No validation, test or lint policy was weakened to resolve
them. No new daemon, functional, sanitizer, full-suite or complete supported
product-build result is claimed. The operator build/matrix commands remain in
the test runbook.

## Scheduler progress and local result authority

Product and test sources at `33624ebae6e265ac2beae97333968aab75335e2f`, checked
on 2026-11-07. The implementation guide owns the nonblocking finalization
and authenticated-local-authority contracts; the test runbook owns selectors.
No wire, persisted record format or shared class layout changed.

Five translation units (three production, two test) were freshly compiled with
MSVC 19.43.34810 / toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`, and linked
into an isolated native test executable. Remaining objects/libraries are reused;
this is not a clean product build or complete transitive-header provenance.
Commands, source/object/binary hashes, full logs and failed attempts are retained
under `temp/implement-ap1-ap3-2100dd9/`, including `native-v2-provenance.json`,
`compiled.jsonl` and `runs.jsonl`.

| Executed check | Bounded result |
|---|---|
| Direct regressions | Exit 0: six cases / 771 assertions. Covers index lag after durable commit, unchanged spent budget/exact replay, readable corrupt predecessor and recovery authority, retained messages across TTL pruning and repair, forged remote rejection, and precise native/RPC error contracts. |
| Related regressions | Exit 0: 33 additional cases / 2,286 assertions across PSBT, application results, local finalization failures, confirmed-payment observation, manual-lock ownership, automatic sync deferral, retained inbox messages and ordinary database tests. The selections are disjoint: 39 cases / 3,057 assertions. |
| Negative control | All three selected scheduler/predecessor/recovery regressions fail with the original `2100dd9e77` production objects and unchanged new test objects (Exit 201). The scheduler test releases its frozen queue after the bounded failure so teardown terminates. |
| C++17 syntax | The three modified production translation units pass MSVC `/Zs /std:c++17`. This is not a linked C++17 product or Linux/compiler-matrix result. |
| Local controls | Working-tree dependency/cycle checks, six boundary fixtures and whitespace checks pass. |

Initial fixture failures are retained separately from the final successful run.
No new daemon, Qt, functional, sanitizer or complete-suite result is claimed.
Clean supported builds and the remaining release matrix are still operator/CI work.

## Final witnesses, recovery history and explicit transaction completion

Working-tree corrections based on `83c8effe233406e4b09b36f0c5d3810e089f48eb`,
checked on 2026-11-07. The implementation guide owns the signature, combined
history-limit, observation and transaction-lifecycle contracts; the test runbook
owns the new regression selectors. No wire or persisted record format changed.

Twelve distinct translation units (six production, six test) were freshly
compiled with MSVC 19.43.34810 / toolset 14.43.34808,
`/W3 /WX /Od /MT /std:c++20`. Native, daemon and Qt links are isolated and reuse
remaining objects/libraries; Qt uses the existing static 5.15.10 and MOC.
They do not establish complete transitive-header provenance or clean product
builds. Commands, hashes, full diagnostics and source snapshots are retained in
`.ai/implement-ap1-ap4-83c8eff/` (`source-freeze-final.json`, `compiled.jsonl`,
product provenance and `runs.jsonl`).

| Executed check | Bounded result |
|---|---|
| New and related native regressions | Exit 0: selections of 11 cases / 9,413 assertions and 35 cases / 9,539 assertions. Six new cases cover real-key final-witness hash modes/roles/metadata, combined normal/recovery admission and exact replay at quota, bounded recovery cleanup and failure/restart protection, targeted finance read errors, and batch destruction with reused owner addresses. Database rollback and the independent checkpoint-ahead fence are asserted separately. |
| Final native consumer/ordinary-DB selection | Exit 0: 13 cases / 38,125 assertions on `native-v2`, including the six new cases, session-index commit/abort/failure/reconstruction, native finance capture, checkpoint concurrency and ordinary prefix/range cursors on the configured BDB, SQLite and mock backends. The three native selections cover 53 distinct cases / 47,897 assertions after removing overlap; bulk quota/index assertions are not separate security scenarios. |
| Negative control | The three selected signature, finance-read and recovery-pruning regressions all fail with prior implementation objects (Exit 201, 105 failed assertions). New test objects are unchanged; this is a narrow causal check, not historical-release interoperability. |
| Descriptor functionals | Exit 0: AUTO (10.219 seconds), complete provider scenario (81.656 seconds) and reorg (27.484 seconds), using isolated Regtest directories, seed 1015350342 and port seeds 3381/3391/3401. Covers explicit ordinary DGB/DD sends, paid/public transfers, exact gross/sweep, lost results, alternative V5 recovery, safety depth, finance/backup, encryption/restart/unload and reconfirmation without duplicate accounting. The daemon is freshly linked; the existing CLI is reused. |
| Qt | Five selected feature functions exit 0 with no skipped feature cases: finance/backup, manual Activity results, ordinary wallet transactions, DGB balance breakdown and node-RPC model teardown. Windows platform/Fusion; init/cleanup are excluded. No full Qt pass is claimed. Existing style-property and QSignalSpy metadata warnings remain in the logs. |
| Local controls | Working-tree dependency/cycle checks, six boundary fixtures, shared-path/change-record checks against the unchanged HEAD policy, JSON parsing and whitespace checks pass. |

An initial isolated daemon link used the wrong project working directory and
failed before any test (LNK1181); the corrected link and all current-source test
selections above succeeded without changing compiler warnings or validation.
History/fault-injection fixtures do not simulate physical disk failure or a
measured remote denial of service. Clean supported product builds, Linux/C++17,
Tidy17 with the DigiByte plugin, sanitizers, full test/compatibility matrices and
operational release gates remain operator/CI checks.

## AUTO authorization, disconnect lifetime and retained financial work

Working-tree corrections based on `8cd998047fac1acf71c7e5dc18ff11de21861712`,
checked on 2026-11-06. Fresh AUTO requests with suitable own DGB require an
explicit ordinary `fee_mode=dgb` send; they cannot bypass Paymaster preparation,
approval or retry semantics by falling through to direct signing. Collaborative
retries retain their saved authority. Published connection leases remain owned
until node destruction. Signed unresolved maintenance retains its fee exposure
and reconciliation history, and authenticated client results survive local
failure and TTL pruning until acknowledgement. Typed session lookup distinguishes
absence, unreadable authority and present but ineligible sessions.

Quote, automatic-payment and submit coordinators now delegate named phases;
durable authority remains in the existing store and scoped work/message leases
span the complete operation. The implementation guide owns these behaviors,
and the test runbook owns repeatable selectors.

Forty-seven distinct production/test translation units were freshly compiled
with MSVC 19.43.34810 / toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`,
including 40 daemon/native/Qt consumers reached by `paymaster/manager.h` and
the changed network, domain, RPC, wallet and Qt units. Qt uses static 5.15.10.
Native, daemon and Qt links reuse remaining objects/libraries and unchanged
MOC; they are isolated links, not clean product builds or complete transitive
provenance. Commands, inputs, hashes, logs and failed attempts are retained in
`.ai/implement-r1-r5-8cd/`; `source-freeze.json` identifies the final sources.

| Executed check | Bounded result |
|---|---|
| New failure regressions | Exit 0: nine cases / 666 assertions, repeated on final `native-v3`, plus the new alternative-recovery DB-commit/TTL/exact-retry case (77 assertions). Covers real disconnect/message-reader lifetime, all recurring maintenance kinds, both result types, delayed enqueue/replay pruning, session classifications and local read/write/preflight failures. Recovery uses mined inputs, genuine signatures and ordinary mempool validation, starting from saved recovery authority. |
| Related native regressions | Exit 0 on `native-v1`: 53 additional cases / 2,715 assertions across application, PSBT/builder, fairness, maintenance, checkpoint, provider/recovery firewalls and ordinary lock ownership. Together the disjoint selections cover 63 cases / 3,458 assertions. Final production changes after this run only move returned optional payment results and remove unused adapter includes; they were freshly compiled and linked. |
| Qt | Four selected functions / 38 feature rows exit 0 on `qt-v2`: session action matrix, asynchronous send phases, manual submit confirmation and wallet-model destruction with pending RPC reads. Init/cleanup excluded. Action matrix and submit confirmation additionally pass on final `qt-v3`; no full Qt pass is claimed. |
| Descriptor functionals | Five scenarios exit 0 on `daemon-v1`: AUTO authorization, reorg, provider paid/public/recovery, backup, and RPC client protection. Final `daemon-v2` additionally passes AUTO including ordinary DD sends with Paymaster disabled (11.843 seconds), and the full provider scenario (85.000 seconds). All runs use isolated Regtest directories and random seed 1015350342; final port seeds are 3251/3261. The CLI is reused. |
| Local controls | Dependency/cycle checks, all six architecture fixtures, Python AST/registration, JSON parsing and whitespace checks pass; 28 current-current functional variants are registered. |

Initial extraction/test compiles and a Qt link exposed missing declarations,
ambiguous test types and a duplicate older object. The first new AUTO functional
attempt shared an HTTP connection between concurrent test calls; independent
connections corrected the fixture. Failed attempts remain separate from the
successful runs. No product validation, limits, checkpoint or test assertions
were weakened.

No persisted maintenance format changed. An unresolved signed transaction has
no proven irreversible-conflict release rule in the existing ledger, so its fee
exposure is retained conservatively; records already pruned by an earlier binary
cannot be reconstructed by this correction. Retained inbound results remain
process-local and subject to the existing count/byte quotas.

Clean supported product builds, Linux/C++17, Tidy17 with the repository plugin,
ASan/UBSan/TSan and full Qt/functional/compatibility matrices remain operator/CI
work. Flake8 6.1.0 is unavailable locally; AST checks are not a lint pass.
The build/test runbook provides the commands, prerequisites and acceptance
criteria for those separate release checks.

## Provider locks, client result durability and native disposition

Working-tree corrections based on `853cbc6719659000894d230ae97212e3efbc5ac7`,
checked on 2026-11-06. New provider capacity and signatures respect ordinary
coin locks; exact durable replay retains its existing authority. Normal and
alternative-recovery client results use the existing scoped lease/ACK model.
Provider processing uses one native disposition with compatible RPC encoding.
The implementation guide owns these behaviors and the test runbook owns coverage.

Twenty-one selected production/test translation units were freshly compiled
with MSVC 19.43.34810 / toolset 14.43.34808, `/W3 /WX /Od /MT /std:c++20`;
Qt uses static 5.15.10. The rebuilt consumers include the background service
that destroys returned processing results. Native, daemon and Qt test links
reuse remaining objects/libraries and unchanged Qt MOC. These are isolated
links, not clean product builds or complete transitive-header provenance.
Commands, hashes, full logs and retained failed attempts are under
`.ai/impl-ap12-853/`; the final product/test links use the `-v4` suffix.

| Executed check | Bounded result |
|---|---|
| Focused native selection | Exit 0: 85 cases / 2,921 assertions. Covers both provider slot-reservation APIs, denied signing without PSBT mutation, independent lock reasons, both result lease types, begin/write/commit and final-preflight failures, typed disposition/JSON and the existing Wire/application cases. |
| Related authority and ordinary locks | Exit 0: 11 additional cases / 1,347 assertions. Existing cleanup/unlock ownership, exact-final conflict protection, checkpoint concurrency and provider/recovery/firewall/automatic dispatch regressions. The two selections are disjoint: 96 cases / 4,268 assertions. |
| Qt | Four selected functions exit 0: manual activity serialization, submit confirmation, ordinary wallet transactions and DGB balance breakdown. Init/cleanup are excluded; this is not a full Qt pass. |
| New provider-lock functional | Final `locks-v8` exits 0, about 44 seconds: transient/persistent DGB and carrier locks, reload, first-signature veto, retained reservations and a completed payment. Existing DD-token RPC unlock protection remains enforced; finite funding supplies the next whole slot without reducing its fee ceiling. |
| Existing provider functional | Exit 0, 100.344 seconds: paid/public transfers, lost results, alternate recovery and safety depth, finance/backup, encrypted restart and unload. |
| Existing payment/reorg functional | Exit 0, 17.860 seconds: authenticated rejection, real payment, reorganization and reconfirmation without duplicate accounting. All three successful functional runs use seed 1015350342, separate Regtest directories and port seeds 2901/2861/2881 respectively. The current daemon is freshly linked; the existing CLI is reused. |
| Local controls | Dependency/cycle checks and all six architecture fixtures pass. Python AST/registration and whitespace checks pass; 27 current-current functional variants are registered. |

Initial diagnostic links included duplicate older objects, followed by a stale
background-service consumer of the changed result layout. Those link/test
failures are retained separately from the successful links with that consumer
freshly compiled. Earlier new-functional attempts exercised invalid fixture
assumptions about DD unlock, delivery, minimum change and subsequent slot
funding; no product rule, limit or existing assertion was relaxed.

Flake8 6.1.0 was unavailable; an isolated workspace installation could not
obtain it from the available package source. AST checks are not a lint pass.
Clean supported product builds, Linux/C++17, Tidy17 with the repository plugin,
sanitizers and complete Qt/functional/compatibility/release matrices remain
operator/CI work.

## Request classification, dispatch and native observations

Working-tree changes based on `095e41ca147929dd39972047e20e2dbd3211ad36`,
checked on 2026-11-06. Expired/divergent normal submits are consumed only after
validating local authority; exact retained finals remain recoverable after expiry.
Request types now rotate with independent provider/type/group/session cursors.
Finance and automation use native typed snapshots; Qt and CLI share policy defaults.
The implementation guide owns behavior, and the test runbook owns selectors.

Eighteen selected native/Qt translation units, including affected tests and
Manager allocation/destruction consumers, were freshly compiled with MSVC
14.43.34808 (compiler 19.43.34810), `/W3 /WX /Od /MT /std:c++20` and the existing
project flags. Qt uses static 5.15.10. Native, Qt and daemon executables are
isolated links with reused remaining objects/libraries, not clean product builds.
Commands, source/header/object/binary hashes and full logs are retained under
`.ai/implement-u1-u3-095e-20261106/`; `source-freeze.json` identifies the final
sources and active link inputs. Earlier setup/link attempts remain separate.
Queue traffic uses rejected or replayed markers: it proves dispatch and retained
authority, not fresh successful payments under hostile load. The narrow
deadline-crossing exception/reload path was additionally reviewed statically.

| Executed check | Bounded result |
|---|---|
| Request/submit and wire selection | Exit 0: 72 cases / 3,098 assertions. Includes sustained admitted competing requests in both directions, capacity deferral, provider/type/group/session fairness, three submit expiry variants, valid divergent signatures, protected private/final provider evidence and local-corruption retention. Rejected traffic leaves DB/checkpoint unchanged. |
| Native observations and encoding | Exit 0: 14 cases / 267 assertions. Complete application suite plus selected activity, automation, finance and error cases; one observation time, known zero/false, optional valuation, capital categories and existing RPC failure semantics. |
| Related authority and checkpoints | Exit 0: nine cases / 890 assertions. Exact durable final/budget recovery, pre-signature firewall, retained read failure, stale-work handling and both checkpoint concurrency cases. These three native selections are disjoint: 95 cases / 4,255 assertions. |
| Qt | Five selections exit 0: configuration workflow, two guided-default rows, save/refresh and finance/backup. Init/cleanup are not feature cases; no full-Qt pass is claimed. |
| Descriptor provider functional | Exit 0, 85.234 seconds; random seed 1015350342, port seed 2461. Fresh isolated daemon and reused CLI; real paid/public transfers, finance/backup, exact gross/sweep, lost replies, alternative recovery, encrypted restart/unload and log privacy. Separate Regtest directories only. |
| Local controls | Working-tree dependency/cycle check, six architecture fixtures and whitespace checks pass. Existing policy, workflow and operator changes were preserved. |

Full supported product builds, Linux/C++17, Tidy17 with the repository plugin,
sanitizers, full functional/Qt/compatibility matrices and operational release
gates remain operator/CI work. These isolated results do not certify them.

## Fair dispatch of provider submissions

Working-tree correction based on `095e41ca147929dd39972047e20e2dbd3211ad36`,
checked on 2026-11-05. Submit processing alternates normal and recovery work
per provider, with one message per eligible call. Independent type, netgroup and
session cursors advance on lease acquisition; another type's acknowledgement
cannot reset their rotation. Local uncertainty still retains the message and
financial authority. Canonical behavior and repeatable commands
are in the implementation guide and test runbook.

The manager, processing, wire/security/identity test units and the reached
`Manager` allocation/destruction consumers (`init.cpp`, `node/context.cpp`)
were freshly compiled with MSVC 14.43.34808, `/Od /MT /WX /std:c++20`.
The private manager layout changed. This is an isolated link with reused
product/harness objects, not a clean build; old test suites were excluded.
Commands, source/object hashes, seeds and full logs are retained under
`.ai/fix-ab-095e41ca-20261105/build-a-final/`; earlier diagnostic logs remain in
the adjacent `build-a/` directory. Final test binary SHA256:
`10cfa3a3b22c825d79e1d2eab0d101dac2f46f2f499a790e1a6b2fa98532e749`.

| Executed check | Bounded result |
|---|---|
| New regressions | Exit 0: six cases / 428 assertions. Twelve eligible service cycles per traffic direction, opposite-type progress within two calls, unchanged database/checkpoint, retained same-session messages, provider isolation, fallback and lease exception/prune behavior. Interleaved acknowledgements and retained messages preserve group/session rotation in both classes. Stale markers prove dispatch/classification, not completed payments under flood. |
| Existing queue and authority coverage | Exit 0: 71 cases / 2,649 assertions, including the complete wire suite and selected readiness, normal-submit and recovery authority/replay tests. Four new queue cases overlap; the two successful selections cover 73 distinct cases / 2,933 assertions. |
| Negative control | The same new traffic tests linked with the pre-fix processing object fail on the normal-submit starvation assertion (Exit 201); the symmetric recovery case passes. |
| Independent-cursor negative control | An isolated manager variant using the shared acknowledgement cursors fails eight group/session-order assertions (Exit 201); the final independent dispatch cursors pass all four ACK/retained and normal/recovery contexts. |
| Local controls | Working-tree dependency/cycle checks, five boundary fixtures and whitespace checks pass. No policy or workflow was changed. |

Two initial test-fixture failures are retained: repeated markers overloaded a
netgroup queue, and sharing one fixture across both traffic directions crossed
its saved quote's expiry. Final tests use one marker and one competing arrival
per cycle in independent fixtures. No queue limit, expiry rule or assertion of
unchanged authority was relaxed. Clean supported builds of all consumers,
Linux/C++17, repository Tidy17/plugin, sanitizers and full functional/Qt matrices
remain operator/CI checks; earlier binaries do not certify this layout change.

### Local architecture checks

On 2026-11-06 the operator removed the Paymaster-specific hosting and separate
owner-approval requirements. The dedicated GitHub boundary workflow and the
checker veto on control-file changes are removed. Dependency, cycle, scope and
shared-Core record checks remain, as does the existing Paymaster Security CI.
Earlier hosting proposals and observations remain historical artifacts under
`.ai/fix-b-target-20261106/`; they were never installed. Historical boundary
rejections below describe the checks at those revisions, not current hosting
requirements. No remote settings, refs or PRs were changed.

Verification on 2026-11-06: all six architecture fixtures and the working-tree
dependency/cycle check pass. The new fixture permits check-file changes while
retaining consensus-scope and shared-Core record failures; candidate policy
replacement and cycle-helper execution protections still pass. JSON parsing
and whitespace checks pass. Flake8 is unavailable locally. The five A source
and test files are byte-identical to the tested snapshot; no native rebuild
or runtime test was needed for this tooling/documentation change.

## Request identity, carrier arithmetic and finance paging

Source candidate `bfad9a900a83a50491f278e8b55e65186bc8983a`,
based on `e019ec279b850974e1ea42c5b712b91faa4a23ff`, checked on 2026-11-05. Both accepted client-resume paths now compare the complete
canonical order; preferred-offer checks reuse the first-attempt binding.
Historical Restricted bindings remain readable without renewing authority.
Client reconstruction reuses `ComputeCarrierSuccessor`, moved unchanged into
the existing amount module. Finance paging uses revision-bound event identities
and stores each page's events once. Tidy CI retains complete diagnostics and
the actual pipeline status, including a silent successful analysis.

Changed native translation units and the affected provider Qt units, test unit
and regenerated MOC were freshly compiled with MSVC 14.43.34808,
`/Od /MT /WX /std:c++20`; Qt uses static 5.15.10. These are isolated links with
reused objects/libraries, not clean product builds. Commands, source/header/object
hashes, seeds, failures and full outputs are retained under
`.ai/implement-e019-c/`, `.ai/verify-a-e019-20261105-r1/`,
`.ai/implement-e019-qt/` and `.ai/implement-e019-ci/`.

| Executed check | Bounded result |
|---|---|
| Native amount/PSBT and historical request binding | Exit 0: 14 cases / 540 assertions, including carrier minimum/maximum and 0/1/99/100-cent fee outputs, exact transaction reconstruction and historical Restricted request identity. |
| Checkpoint concurrency | Both unchanged cases pass twice with the same isolated binary and short workspace TEMP/TMP: 2 cases / 15 assertions per run; repeats are not additional coverage. Long artifact paths still abort. The captured stack resolves through filesystem `remove_all` in `BasicTestingSetup` teardown and `terminate`/`abort`; no checkpoint assertion or product guard was relaxed. Earlier write-assertion/abort results and incomplete object provenance remain separate from these successful runs. |
| Qt | Four selected functions exit 0: new finance paging, existing finance/backup workflow, explicit queue effects/start failure and ordinary DGB balance. Existing stylesheet and QSignalSpy warnings remain; no full-Qt pass is claimed. |
| Descriptor provider functional | Exit 0, 94.875 seconds; seed 1015350342, port seed 1861. Covers both new RPC retry regressions, unchanged resume after tighter policy, user-paid/public payments, exact gross/sweep, recovery and encrypted restart/unload. Freshly linked daemon and existing CLI. |
| Tidy pipeline regression | Seven isolated Bash executions verify old/new silent/informational success, stderr-only analyzer failure and failed log output. Bash syntax passes. This uses a simulated analyzer and is not a Tidy/plugin analysis. |

The first full provider run reached the new regressions and then exposed an
existing comparison of a quote replay with the status endpoint's additional
`observed_at`. The correction checks that observation separately as a positive
integer and preserves exact comparison of every other field; the full rerun
passes. Initial diagnostic links with missing test-main inputs, failed long-path
runs and a debugger-only reader pass are retained and are not passing evidence.

The shared CI-line correction was explicitly requested as review work package F;
its ordinary callers and regressions are recorded in the change record. Boundary
policy and hosting settings were unchanged at that checkpoint. Complete clean
builds, Linux/C++17, supported Tidy17/plugin, sanitizers and full
matrices remain operator/CI work. The short-path checkpoint runs do not certify
arbitrary Windows path lengths or a complete transitive build provenance chain.

## Manifest amounts, authoritative status and inbound classification

Working-tree corrections based on `3c850446b45f865de5bab494ab03fd3283203085`,
checked on 2026-11-05. This review's R3–R5 cover bounded manifest arithmetic,
latest-attempt status bindings and exact local-authority error regressions.
Three changed production and three changed test translation units, plus the
wallet PSBT test unit, were freshly compiled with MSVC 14.43.34808,
`/Od /MT /WX /std:c++20`. Native and daemon links reuse other objects and
libraries; they are not clean product builds. Commands, source/object/binary
hashes, seeds, patches and full logs are in `.ai/fix-r3-r5-3c850446/`;
`source-freeze.json` binds the final sources and executables.

| Executed check | Bounded result |
|---|---|
| Native final selection | `native-fixed-tests` exits 0: 20 distinct cases / 1,752 assertions. Covers serialized/rehashed extreme amounts and valid boundaries, 14 current-attempt corruption scenarios through capture/get/list/resolve, unquoted fallback, reorg observations, retained authority and exact error classification. The earlier six-case selection overlaps and is not additional coverage. |
| Status regression before correction | The two new snapshot cases fail against the previous implementation: 93 of 340 assertions fail. Both pass in the final selection; old provider/fee terms are no longer substituted. |
| Functional provider fallback | Descriptor `wallet_paymaster_failover.py` exits 0, 84.70 seconds: contended capacity, a different provider with the same reserved DD inputs, signed fallback exclusion and unsigned closure. |
| Functional payment/reorg | Descriptor `wallet_paymaster_reorg.py` exits 0, 39.05 seconds: authenticated conflict/recovery rejection, real payment, reorg and reconfirmation without duplicate accounting. Both runs use seed `1015350342`, port seed `732`, isolated datadirs, freshly linked daemon and reused CLI. |
| Local controls | Five boundary fixtures, working-tree dependency/cycle checks and whitespace checks pass. Separate policy/product patches and an unapproved policy-first fixture are retained with `boundary-package.json`; that fixture's product comparison passes. The task-baseline comparison still rejects the control/scope changes; the official baseline still requires bootstrap. |

The initial new amount test needed named default-initialized objects for MSVC;
the initial daemon link duplicated the old client-view object. Both were fixed
before the successful runs, with their failed logs retained. Neither failure
is counted as a product runtime regression.

The former package D hosting requirement was removed on 2026-11-06. Its local
proposal was not installed, and no hosting settings were changed. Clean supported builds,
Linux/C++17, repository Tidy, sanitizers (including UBSan for the new amount
vectors), Qt and complete matrices remain operator/CI checks in the
[runbook](digidollar-paymaster-testing.md).

## Recovery, coin-lock ownership and Qt continuation corrections

Working-tree candidate based on `988bb8e621c42b33d1da337fc2aead4c19608026`,
checked on 2026-11-05. All changed C++ translation units and the reached
wallet/model allocators were freshly compiled with MSVC 14.43.34808,
`/Od /MT /WX /std:c++20`; Qt uses static 5.15.10, Windows/Fusion.
These are selected compiles and isolated Native/Qt/daemon links with reused
dependency libraries, not clean product builds. Commands, response files,
source/object/executable hashes, seeds, exit codes and full logs are retained
under `.ai/implement-988bb8e6/`; `source-freeze.json` binds the final sources.

| Executed check | Bounded result |
|---|---|
| Native ownership and recovery selection | Final `native-test-attempt3` exits 0: 18 distinct cases / 1,511 assertions. Covers active manual locks through cleanup/expiry/reload, corrupt and legacy lock records, write/commit failure, capacity absence versus local damage and automatic quote/stale-submit progress. The five-case intermediate repeat overlaps and is not additional coverage. |
| Qt selections | Final reruns exit 0 for ten functions, including 13 setup data rows, exact CSV amount round-trips, blocked node RPC during model destruction, generic queue shutdown, ordinary wallet send/balance and DD Overview error/polling cases. Init/cleanup are excluded from the function count. Existing stylesheet-property warnings remain; this is not a warning-free/full-suite claim. |
| Functional backup adoption | The registered descriptor test exits 0, 31.22 seconds: independent null-plan and changed-plan rejection, adoption, old-copy fencing, restart and a new signed payment. |
| Functional payment/reorg | Descriptor test exits 0, 28.39 seconds: authenticated conflict/recovery rejection, real payment, reorg and reconfirmation without duplicate accounting. Both functional runs use seed `2559293670`, port seed `512`, separate datadirs, freshly linked daemon and reused CLI. |
| Local controls/source checks | Five boundary fixtures and working-tree dependency/cycle scan pass. Changed Python AST, JSON and whitespace checks pass. Existing forbidden/control paths and checker are unchanged; exact ClientModel/Overview/shared-project scope and stronger CI triggers are separately reviewable in `control-review.patch`. |

The first isolated native link retained one duplicate old object; the first
daemon link used the wrong working directory. Those harness errors were corrected
without product changes. Initial Qt setup/ordinary-wallet runs then failed with
heap corruption: the link map selected old `make_shared<CWallet>` and
`make_unique<ClientModel>` COMDAT allocators alongside the new constructors.
Recompiling the remaining explicit Qt allocation consumers and verifying the
new map removed that mismatch; all ten final Qt selections passed. Initial
failures and final reruns remain separate in the artifacts.

Final Native/Qt/daemon SHA256 respectively:
`eecee7ff6e04abcd54375eafefbd02a2138217e8a408bc719ea4943039cd084b`,
`2e8a16d4a8d6e16ccd78328239767367d7d3ee01fe0712ef8ab43dd3d801ef7e`,
`198baa40b5068cb72a2e659de80bdadb6e53cd9180bb44f31ca479574c7090b3`.
CLI SHA256: `ca6fff5d506907f59a30a78a8d7e5ee0b6da44bf8518fb0a6c2d2e6c2c1954ae`.

At this checkpoint the pinned pre-correction policy rejected control changes
and the new shared paths; the proposed product-only scope check passed.
No hosting settings were changed. Clean complete builds (including Qt without
wallet), Linux/C++17, Tidy with the repository plugin, sanitizers, full suites and
release/operator gates remain required under the existing test runbook.

## R1–R6 follow-up verification

Working-tree corrections based on `204d67b03be00a77eccb3875fe414a48291555b6`,
checked on 2026-11-05. Changed translation units, tests and affected Qt layout
consumers were freshly compiled with MSVC 14.43.34808, `/Od /MT /WX /std:c++20`,
and static Qt 5.15.10. These are isolated links with reused dependencies, not
clean product builds. Commands, patches, compile/object hashes, seeds, exit
codes, full logs and `source-freeze.json` are retained in
`.ai/fix-r1-r6-204d67b0/`. This follow-up uses its own R1–R6 numbering.

| Executed check | Bounded result |
|---|---|
| R1 C++17 header | Actual `paymaster/error.h` compiles with MinGW GCC 13.2, `-std=c++17 -Wall -Wextra -Werror`; runtime prefix/fallback/length checks pass. This is not a Linux or full C++17 build. |
| R3/R5 native regressions | Baseline exposes the rollback display error and unauthenticated saved quote. Corrected final selection passes 4 cases / 89 assertions (`r35-final`); related budget, signing, persistence, replay and lock selection passes 23 / 1,348 (`native-related-final`). Total: 27 distinct cases / 1,437 assertions. |
| R2/R4 Qt | Seven selected functions pass, including nine setup rows, seven live-recovery rows, signed/unsigned expiry, ordinary DD send and shared wallet queue checks. A delayed privacy reply crashes the old setup implementation (`r4-red`, exit `0xc0000374`); all four new privacy rows pass with the guard. Qt schema consumers were tested before the separate RPC help correction below. |
| R6 functional registration | Runner lists 26 current-current variants. All seven newly registered descriptor variants pass individually. The no-change-client and reserved-capacity runs first expose a `resolvepaymastersession` result-schema error; its correction retains strict checking and both pass on retry. The other five runs also pass. Full 26-variant execution remains operator work. |
| Local boundaries and source checks | Working-tree dependencies/cycles and changed-path/shared-record checks against the existing HEAD policy pass; Python AST and `git diff --check` pass. These checks do not establish remote enforcement or final owner acceptance. |

Final native executable `native-final.exe` SHA256:
`30210de7276e496e75a2a8c8f89ea5d443fcf98440d54c1b209206c1cdcea658`.
Qt executable `qt.exe` SHA256:
`4d99fa17c93e688e1e4175d5c9490d0f50a025e6160e83b1f48575fe638f28d5`.
Functional runs use `daemon-before-schema.exe` SHA256
`5f30dd384563dacf19cb55c85e7b0595bd5220736b17a7d850ac113296f5ca14`
for announcement refresh, legacy policy and offer models; corrected `daemon.exe`
SHA256 `4e25a5b7a84647a4f39d198129d023bff7f1e8ce63263a281cd77ac76293925b`
for the other four. CLI reuse and exact per-run selections are recorded with
the artifacts. No clean build, full suite, sanitizer or release-gate pass is
inferred from these checks; the operator commands remain in the
[runbook](digidollar-paymaster-testing.md).

## Earlier review corrections and extraction candidate

Starting source: `98c717f738e765cf1dbbbb94ed95afbda118b382`.
Code candidate checked on 2026-11-04: `f28c2dcdc041d27d9799cf9da93da5b346b685e0`.
The task and official comparison bases
remain those in the [change record](design/paymaster-change-record.json).

Changed translation units and tests were freshly compiled with MSVC 14.43.34808 x64
and `/Od /MT /WX /std:c++20`; Qt checks used static Qt 5.15.10, Windows/Fusion.
Executables were isolated links with reused objects/libraries, not clean product
builds. Exact selections, source diffs, response files, executable provenance,
exit codes and full logs are retained under `.ai/paymaster-implementation-98c717f7/`.
Failed baseline/fixture attempts remain separate from successful runs.
`source-freeze-f28c2dcdc0.json` verifies the committed source against those
compile/run manifests. Unchanged dependency libraries and header dependencies
are not a complete clean-build provenance chain. Native/Qt runs from O2 onward
record the fixed `RANDOM_CTX_SEED` in their JSON; earlier runs did not explicitly
set that seed. Initial R1 runs hit a Windows long-temporary-path failure also
reproduced with the unchanged executable; subsequent runs use a short test path.

| Executed check | Bounded result |
|---|---|
| Quote conflict/retry correction (R1) and saved-quote signature follow-up | Regressions fail against the preceding product and pass after correction: initial selection 7 cases / 550 assertions; signature/identity follow-up 9 / 700. Logs: `r1-baseline-test-shorttmp`, `r1-fixed-test`, `r1-followup-{baseline,fixed}-test`. These selections overlap. |
| Persisted client reads and action gating (R2) | Baseline list/resolve/view regressions fail; corrected getter, view, confirmed-payment and application selection passes 14 cases / 597 assertions (`r2-{baseline,fixed}-test`). Corrupt/future state is not treated as absence. |
| Manual Activity presentation (R3) | The existing Qt function fails on deferred-result presentation before correction, then passes with native result serialization and malformed/conflicting-result coverage (`r3-{baseline,fixed}-test`). One feature function; init/cleanup are not extra cases. |
| Related status fallbacks (O2) | Baseline regressions fail; corrected recovery/result selection passes 13 cases / 1,033 assertions (`o2-{baseline,fixed}-test`). The retained-message and stored-replay fixtures do not establish a complete fresh recovery payment. |
| Client/provider phase extraction (O3/O4) | Client capacity and quote stages each pass the same 8 cases / 414 assertions. Provider capacity, recovery and quote stages each pass the same 15 / 994. Logs: `o3-{capacity,quote}-test`, `o4-{capacity,recovery,quote}-test`; repeated stages are not additional coverage. |
| Setup extraction and separate guided-task correction (O5) | Five setup-boundary rows, theme and layout selections pass, including wallet removal during an open wizard/pending preview. A separate local-error baseline still fails after correcting RPC mocks to the real structured format; its fix passes 34 capital-task rows, 13 restoration rows and one structured-error function. Logs: `o5-switch-test`, `o5-layout`, `o5-paymasterGuidedSetupRendersConsistentTheme`, `qt-local-error-*`. Counts exclude init/cleanup. |
| Authenticated conflict/payment/reorg scenario (O1) | `pm98-reorg1` exits zero: conflicting request ID over authenticated v2 transport is consumed, an unrelated recovery is rejected, and the genuine payment is included, reorganized and reconfirmed without duplicate accounting. Binary/source details are in `pm98-reorg1-binaries.json` and its run record. This is the recorded intermediate candidate, not the final-source rerun. |

The closing checks below use source matching the code candidate. Their native
selections are disjoint; all selected tests passed. Unselected native tests are
reported as skipped by Boost and are not counted as coverage.

| Final-source verification | Actual result |
|---|---|
| Native selections | Exit 0: 15 cases / 994 assertions in `o4-quote-test`, plus 29 / 2,114 in `final-native-complement`; 44 distinct cases / 3,108 assertions, including three ordinary DB cursor cases. Executable: `o4-quote.exe`. |
| Qt selections | Exit 0: six sender functions (`o6-*`, including 17 live-send and 19 cancellation rows), manual Activity, six manual-submit confirmation rows, and four ordinary `WalletTests` functions (`final-*`). Twelve functions, with init/cleanup excluded. Executable: `o6-send.exe`. Existing layout/property and QSignalSpy warnings remain in logs; these are not warning-free/full-suite claims. |
| Functional selection | Exit 0 in `pm98-reorg2.log`, 24.36 seconds: real v2 conflict, subsequent payment, reorg and reconfirmation; RPC contract checking retained. Seed `2563184631`, port seed `267`. `final-daemon.exe` was freshly relinked; the existing CLI was reused. Exact test/CLI hashes are in `pm98-reorg2-binaries.json`. |
| Boundary checks and comparison bases | Code candidate passes the pinned `98c717f7` checker/policy and five extracted fixtures. The `33c680cba1` comparison rejects historical control changes and shared files outside its older policy; the official `d7265fb05e26e1e799876bcd526225e4826c3ba8` base rejects missing policy/bootstrap. Evidence and separate diffs are under `.ai/ap5/runs/f28c2dcdc041d27d9799cf9da93da5b346b685e0/`. Neither historical rejection is converted into a pass. |

Executable SHA256 fingerprints:

| Executable | SHA256 |
|---|---|
| `o4-quote.exe` | `6b0c2103eeaa8b313281ae775739121cafddd1a925660c090bb4e9c53db2c091` |
| `o6-send.exe` | `6c8225c9efecfff6595bcc6b664b95c7312fb6c969d5d03b88e63d96c50d71a7` |
| `final-daemon.exe` | `9c6258233423397e884fdf2368492e62f75757eda37c285048ccbf3078d067b8` |

Do not sum overlapping selections or infer a protocol/compatibility pass from
source searches. Protocol-definition/diff review and executed behavioral tests
are separate evidence. The earlier potential `_Rep` leak diagnostic remains
unresolved; successful targeted assertions neither confirm nor disprove it.
Functional Python syntax and whitespace checks passed. `flake8` was unavailable;
the workspace-only installation attempt failed, so no flake8 pass is claimed.

On 2026-11-05 the operator approved and the implementation applied the bounded
MSVC project change: Release-only `/bigobj` for `paymasterwidgettests.cpp`, with
its integration need recorded in the shared change record. Two runs of the
existing Qt project synchronizer preserve the option. MSBuild item evaluation
confirms that Release retains its inherited flags and Debug remains unchanged.
The prior isolated compile and Qt executable above already use `/bigobj`; their
source/object hashes still match. Those compiles/tests were not rerun for the
project metadata change. Evidence is retained in
`.ai/paymaster-implementation-98c717f7/r3-msvc-bigobj/applied-verification.json`.

The project path was outside that checkpoint's pinned boundary policy; scope
approval did not turn its strict check into a pass. The policy was not expanded.
Complete Windows/Linux product builds,
Linux/C++17, Tidy with the repository
plugin, sanitizer runs and the release gates below remain operator work using
the [runbook](digidollar-paymaster-testing.md). These isolated results do not
establish those checks.

The checker, policy, fixture tests and former workflow at `98c717f7`, their
extracted hashes and comparison runner are retained under `.ai/ap5/` as
historical local evidence. The full-fork MSVC
`int128` adaptation remains subject to its separate platform/equivalence proof.

## Required candidate gates

| Gate | Required evidence |
|---|---|
| Product build | Clean app, daemon, CLI and test builds for supported platforms; exact revision/toolchain. |
| Core invariants | Exact transaction/fee/signature, budgets, replay, recovery and persistence regression groups. |
| Lifecycle | Encryption/unlock, startup/history readiness, shutdown/restart, backup/adoption/rollback and retirement. |
| Liquidity | Finite versus recurring approvals, whole-slot refill for both assets, live capacity below target and fee caps. |
| End-to-end clients | Exact authorization, cancellation, response loss, failover, reorg and confirmed-recipient-only success. |
| GUI and CLI | Shared settings/approval semantics, async readiness, consistent balances/offers and headless maintenance. |
| Compatibility | Ordinary DGB/DD paths, feature disabled, historical wallet/node interoperability. |
| Adversarial operation | Sanitizers/fuzz/load, real Tor reachability and prolonged operation, hostile relay. |
| Durability and review | Physical storage failure coverage and independent review of financial/lifecycle boundaries. |

Use the [runbook](digidollar-paymaster-testing.md) for commands and the
[threat model](paymaster-threat-model.md) for residual risks. Record a pass only
against the candidate and built executable. Remaining tests are not waived by
successful manual regtest payments.

## Historical checkpoints

These results apply only to their recorded source/build. They do not establish
passes for the current candidate and must not be summed: selections overlap.
Local native checks used MSVC 14.43/static Qt 5.15.10 and isolated links against
existing dependencies unless stated otherwise. Missing binary hashes or logs
are not reconstructed from the test counts.

| Source / date | Retained evidence | Scope or limitation |
|---|---|---|
| `7f30be59f7` through `ef213fb746`, 2026-11-04 | Inbound/pending-balance corrections: red/green regressions, 121 distinct selected native cases / 3,936 assertions, focused payment/reorg and local boundary checks passed. | Isolated MSVC links; overlapping F2 reruns excluded. Detailed provenance and limitations remain in this file at `98c717f7`. |
| Corrections based on `b3b26ccbda5a`, 2026-11-04 | Wallet safety: 18 cases / 449 assertions and a separate 72 / 4,012 selection passed, covering lock ownership, readiness, reload and selected ordinary-wallet paths. | Recorded working-tree corrections and isolated links; no complete store suite or clean product build. Details remain at `98c717f7`. |
| `6ad3fa7242` through `75d9351e46`, 2026-11-04 | Optimization: 21 native cases / 8,673 assertions, seven ordinary DB cases / 935 assertions, 43 selected Qt functions and local boundary checks passed. | Finance reruns overlap; operation-count tests are not throughput evidence. Isolated links and no remote control approval; details remain at `98c717f7`. |
| `33c680cba1`, 2026-11-04 | Prior optimization: targeted identity, selection/index, finance and security checks plus selected Qt workflows passed; four boundary fixtures passed. | Earlier source and isolated links; detailed evidence remains in that revision of this file. |
| `1789c803be`, 2026-09-27 | 284 selected unit cases / 10,767 assertions; nine functional tests. | Older RC2 branch. |
| `e5cfa2da3e`, 2026-10-06 | Twelve translation units; 26 selected Core/Qt cases. | No normal product link or functional run. |
| Retention and recovery corrections, 2026-10-10 | Related selections: 48 cases / 10,012 assertions and 28 / 1,542. | Overlapping focused tests; many assertions come from quota fixtures. |
| `01aaf13df9`, `e7c2c8c4bd`, 2026-10-15 | Selected compiles, busy-wallet and sync-presentation Qt checks. | No full GUI or release acceptance. |
| `685a6b4f2c`, `b66320e4cf`, 2026-10-16 | Funding-diagnostics functional variant; selected Qt checks; setup suite 29 cases / 605 assertions. | Isolated links. The then-failing full pool release was corrected by the next row. |
| `c7750a18a1`, `0ab4289107`, 2026-10-17 | Maintenance regression reproduced before the fix; 10 wallet cases / 455 assertions; full descriptor pool-setup, lifecycle and provider scenarios passed. | Isolated unit/daemon links and existing CLI. |
| `e4195962a0`, 2026-10-17 | Corrected checkpoint fixtures and commit-failure quarantine: 7 cases / 992 assertions. | Test-only change; checkpoint protection retained. |
| `e17c96415d`, `fe6536afc3`, 2026-10-17 | Checkpoint/read replacement and guarded functional retries: 3 wallet cases / 270 assertions; four formerly failing functional variants passed. | Windows handle failure reproduced separately; concurrent regression is scheduling-dependent. |
| `31d36a6b7a`, 2026-10-17 | Operator reported all 19 current-current functional variants passing, 709 seconds wall time, after provider-guard fixture corrections. | Normal Release daemon/CLI; summary omitted executable hashes, complete logs and seeds. Historical interoperability was excluded. |
| `6cea92c461`, 2026-10-18 | Three corrected Paymaster Qt functions passed locally; operator subsequently reported the full `PaymasterWidgetTests` selection passed. | Isolated `gui-followup-20261018/qt.exe`; full-repeat totals and warning details were not supplied. |
| `628321a743`, 2026-10-18 | Overview teardown, reservation balance and privacy-mask checks passed. | Three focused functions; earlier teardown crash was not deterministically reproduced. |
| `c231521234`, `82c0b31493`, 2026-10-18 | Eleven focused DD widget functions, mint-record (9 Qt rows), transaction-record (12 rows) and two related Paymaster functions passed; operator reported complete `DigiDollarWidgetTests` passed. | Isolated `build_msvc/paymaster-refresh-check/dd-gui-regressions-20261018/qt.exe`, Windows/Fusion. Wave 19/table passed in the earlier operator selection; no combined all-Qt or clean product build. |

Intermittent Windows bind failures did not recur in the completed functional
matrix; their cause was not established. Qt row totals include fixture/data
rows. Historical warnings and separate component passes do not certify a
current full suite. Current commands belong in the [runbook](digidollar-paymaster-testing.md).

## Open boundaries

The [threat model](paymaster-threat-model.md#residual-operational-risks) records
rollback, cloned-provider, public-sponsorship and privacy limits. Physical
storage failures, real Tor/hostile load, independent review and current full
builds/suites still need the evidence required above. SQLite page-limit and
commit-denial checks do not establish power-loss or fsync coverage.

## Traceability

The full earlier evidence, seeds, failure reproductions and former acceptance-ID
mapping remain in Git:

```sh
git show 98c717f7:doc/digidollar-paymaster-release-gate.md
git show 5ddc3e268e:doc/digidollar-paymaster-release-gate.md
git show e7c2c8c4bd:doc/paymaster-threat-model.md
```

Record only bounded candidate evidence here. Keep complete logs/fingerprints
with build artifacts, commands in the runbook and resolved investigation details
in Git. Never promote a historical pass to a current-revision release pass.
