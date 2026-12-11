# Paymaster release gate and evidence

**Complete release certification is pending.**
Each entry identifies the source state and test executables it covers.

## Expiring Paymaster quotes on the isolated Regtest branch

The quote creator sets the last valid block to the synchronized active tip
plus 80 while the local expiry rule and DigiDollar are active. The signed
quote already contains the full unsigned transaction. Rebuilding the PSBT
copies its validated expiry encoding, and the same-payment replacement
keeps that version and input sequence. New wallet signatures and the
exact-transaction relay path check the next active block. Historical
confirmation remains observable.

Clean Windows x64 Release builds of `digibyted` and `digibyte-cli` passed
with the v143 toolset and the installed static vcpkg dependencies. The
reference daemon was built from `5c16633ef4`, the isolated daemon from
`f256820633`. SHA-256 for the two daemons, respectively:

```text
7773b5be33b0e8051b8a26e29035dfc38b836440adb520fc9413e3db78fdd0f8
cdf4eb593f029c065516a4374662ff017e03db0ce5dd34d1efdefc943f75e0a6
```

The wallet's expiry checks use the same buried DigiDollar activation as
block and mempool validation. The maturity proof checks the expiry rule
at H, the active coin view and the original signed input commitments. It
binds the coin view to the active tip and requires the wallet to have
processed that tip outside a rescan.
An unspent match for every input rules out confirmation of any
authenticated same-input variant. The isolated Windows tests passed
H+239 versus H+240, a mismatched chainstate tip, later activation, a
spent input and a source created after H. The live wallet test also
withdrew the proof after disconnecting H+240 and recovered it when that
block returned. The reserve transition records the authenticated expiry
block and the prior owners with the wallet's accounting. The client
RPC exposes the committed release in `payment_view.expiry_reservations_released`.

Run the configured expiry cases from the test checkout with `DIGIBYTED`
and `DIGIBYTECLI` pointing at the built executables for the isolated branch.
Use the ordinary daemon for `DIGIBYTED` in the two-node compatibility case
and give the isolated daemon's path as `--expiry-candidate`.

```text
python test/functional/wallet_paymaster_rbf_compatibility.py --configfile=test/config.ini --descriptors --expiry-candidate=PATH
python test/functional/wallet_paymaster_rbf_compatibility.py --configfile=test/config.ini --descriptors --expiry-candidate=PATH --expiry-stem
python test/functional/wallet_paymaster_failover.py --configfile=test/config.ini --descriptors --expiry-scenario=original
python test/functional/wallet_paymaster_failover.py --configfile=test/config.ini --descriptors --expiry-scenario=replacement
python test/functional/wallet_paymaster_failover.py --configfile=test/config.ini --descriptors --expiry-scenario=unconfirmed
```

All three merchant runs passed on the isolated daemon. Original and
replacement each confirmed at H with 100 and 401 DD cents paid to the
two recipients, one voucher redemption, and one charge at the fee of
the winning variant. Both unconfirmed variants were rejected for the next
block at tip H. That run kept the highest provider fee reserved at H+239,
recorded no provider charge or client fee, and verified the proof at H+240.
The Dandelion run passed stem-only admission, eviction at H, and
readmission following disconnection of H.

The two-node public-pool run passed the same-block comparison at H and
H+1, eviction of a DGB descendant at H, block template exclusion, restart,
and reindex. It also checked the default-disabled schedule, rollback below
activation, invalid heights, and rejection of the option on mainnet,
public testnet and Signet. The ordinary node accepted the late block, and
the isolated node rejected it with `bad-dd-expired` during submission
and reindex.

The wallet release build generated 29 Visual Studio projects and rebuilt
the Windows x64 Release daemon and CLI with zero warnings and errors. The
daemon SHA-256 is `509554078af4fff64073e492f43d49096e961bd1d310096e9416684455cb1e42`.
The three marked merchant scenarios passed on this binary. The unconfirmed
scenario verifies the client lock and highest provider fee at H+239,
the committed release and zero charge at H+240, and restoration when
the maturity block is disconnected. It reopens both released wallets,
spends the freed DD input through the ordinary wallet, and restores the
client lock and provider budget after a reorg below expiry activation.
The functional wallet-lock, ordinary DigiDollar amount and legacy Paymaster
reorg tests also passed on this binary.

## Regtest expiry activation plumbing (2026-12-11)

The Regtest candidate accepts `-ddtransferexpiryheight` and defaults to an
unscheduled deployment. Block validation, public and stem pools, and mining
share the same next-candidate or block height rule. A focused Windows x64
Release compile checked the changed chain-parameter, initialization,
consensus, validation and mining units. The isolated expiry unit passed
with the disabled case, inclusive H and malformed encoding.

The activation commit changes the `Consensus::Params` layout. Use a clean
daemon rebuild to test this configuration. The binary comparison below
covers the preceding fixed-height experiment.

## Regtest expiry compatibility experiment (2026-12-11)

This trial uses the single `0x80` transfer flag, zero locktime and the first
input sequence `0x80000000 | H`. The trial activation on Regtest is fixed at
height 113. An unchanged node and the candidate both accepted the same
otherwise valid block at H. On a separate branch with unspent inputs, the
reference accepted the same marked transfer in a block at H+1. The candidate
rejected that block as expired and accepted an unmarked control with the same
sequence at the same height. Both peers accepted the marked RBF replacement
with the same height and input set. The test exercised pre-activation, the
height limits and zero-locktime encoding. It also checked that changing the
signed height or moving its input invalidates the signed transaction. Case
H=1080 serializes the first sequence as `38 04 00 80`.

Both Windows x64 Release executables were relinked with the same build inputs
and separately compiled `validation.cpp` objects. Reference validation source
is from `40c431f62c`. The executable SHA-256 values were
`02e1d72e6edb06edaa4b49b17f87826c49d1bb38733fbcb45a327954f284feb0`
for the reference and
`26bae9a844e5cecaecf7bc1e6c31e6aa746cee9c13df187be9a85a6b95bee67d`
for the candidate. Both used the default opt-in replacement policy.

This result belongs to `experiment/paymaster-regtest-expiry`. A configurable
deployment, tip-change handling for Dandelion and exact wallet reserve
release after the security depth are separate implementation and verification
work. The integration branch continues to use its existing consensus rules.

## Opt-in replacement template and relay (2026-12-11)

The focused transaction-builder tests cover construction of two consecutive
fee increases from the same authorized template, with identical inputs,
DD outputs and metadata. They reject a changed predecessor transaction ID,
insufficient remaining DGB change and fees above the authorized cap.
`wallet_paymaster_rbf_compatibility.py --descriptors` passed on the unmodified
stage 6 node. Two legacy-policy peers accepted two sequential replacements
of a two-recipient transfer and rejected a one-satoshi fee increase. After
the second replacement confirmed, a reorg confirmed the original instead.
Each chain paid exactly 100 and 401 DD cents. Durable Paymaster authorization
and accounting for replacement variants are still pending.

A focused rebuild with opt-in and its DGB ceiling covered by the signed
intent passed 200 Paymaster tests. The client and provider derive the same
first-input sequence before constructing the original PSBT. The fee ceiling
survives serialization, changes the signed hash and must leave standard DGB
change in the provider slot.

The Regtest merchant batch passed with opt-in, a variable initial fee and a
signed 20,000,000 satoshi ceiling. The receipt retained the ceiling replay
binding, a changed ceiling for the same request was rejected, and the original
payment confirmed with the first-input BIP125 signal. The focused tests also
passed a domain-separated approval signed by the original wallet's DD input
key. A changed or expired approval failed before it could authorize a variant.
Another 91 focused builder and wire tests exercised the provider's signed
reply. The reply authenticated the exact approval and its provider-only
witnesses. Altering the PSBT invalidated the reply.

A focused rebuild passed 148 builder, wire and provider-policy tests,
including ordered history validation and the highest-fee reservation for
sequential conflicting variants. The wallet store units compiled with the
checkpointed provider and client signature paths. Transport and confirmation
accounting still need end-to-end verification.

A focused rebuild of the same 148 cases also passed the historical commit
validation for a fully signed replacement. The versioned record retained
the original order and authenticated the winning transaction and its exact
DGB fee from the two replacement approvals. Trailing authorization bytes
failed validation. The wallet database and finance units compiled with the
new record.

The provider's first-confirmation path now considers the original payment
and all authenticated, checkpointed variants. The budget test passed a
restart with one confirmed charge at the winning fee, restoration of the
highest live reservation on disconnection, and one charge at the original
fee after reconfirmation. The 148 focused cases and the existing provider-first
wallet confirmation and replay test passed after rebuilding the affected
wallet objects. A live replacement confirmation, automatic reconciliation
after a reorg, and transport still require end-to-end coverage.

The client status and tip reconciliation now consult retained variants of
the original order. A confirmed variant takes precedence over a pool
entry, and the reported transaction and DGB fee follow the observed
variant. The original signed artifact remains available for an exact retry.
The focused rebuild passed 177 builder, wire, provider and application
cases and two wallet regressions for durable retry and provider-first
confirmation. Live replacement reporting still requires the transport path.

The provider's tip reconciliation restores the highest saved liability
when the previously booked transaction leaves the active chain. The pool
keeps the common inputs reserved while the variants remain live. Both
client confirmation and provider budget settlement check inclusion of the
exact witness hash in the active block. The focused set of 177 cases and
the two wallet regressions passed again after rebuilding the touched units.

The committed provider path can replace the booked transaction when an
authenticated sibling confirms after a reorg. The finance-store test
passed both directions through the same event, rejected modified DD
income, and verified rollback of the event, totals and transaction index
in an aborted wallet transaction. The 177 focused cases and the two
wallet regressions passed again. This verifies the storage transition and
ordinary replay. The live Paymaster reorg scenario remains part of the
end-to-end gate.

The Regtest replacement workflow passed
`wallet_paymaster_failover.py --descriptors --merchant-batch
--estimate-network-fee --fee-replacement` with a rebuilt Windows daemon.
Two privately authorized fee increases propagated using default opt-in RBF.
Client finalization left the preceding transaction in the pool until explicit
publication. The last replacement confirmed with both exact DD outputs and
one miner-fee event. A longer fork confirmed the original and the provider
kept one event at the original fee. The test exposed a stale transaction
entry in the warm finance cache. The fix and the warm-cache regression
passed both the native finance test and the live scenario.

Qt's client action matrix passed all 19 checks, including the independent
miner-fee action on a Core-authorized session. The live exchange used RPC.
The current interface passes the approval and reply over an operator-chosen
private channel.

## Variable initial DGB fee (2026-12-11)

A focused Windows x64 Release build passed 182 Paymaster transaction-builder,
provider, wire, sponsorship and application tests. The fee tests cover integer
rounding, missing rates, lower and upper caps, and reserved Taproot change.
The Regtest public and merchant batch scenarios passed with estimation enabled.
The public scenario compared a single recipient and two recipients at the same
rate, refused a fresh quote above the cap, and reproduced the original PSBT and
approval after the provider's rate changed. In both batches the confirmed
miner fee matched the signed quote and the sole provider accounting event.

## Public sponsored batch (2026-12-11)

A focused Windows x64 Release rebuild passed 167 client, transaction-builder,
wire, sponsorship and provider tests. Coverage includes legacy single-recipient
encodings, the maximum batch amount and metadata limit, ordered input-proof
and output bindings, exact replay after serialization, and one miner-fee
reservation that counts every recipient toward the concurrent quote limit.

The relinked daemon passed `wallet_paymaster_failover.py --descriptors
--sponsored-batch`. A wallet with no DGB published after the provider went
offline. One transaction paid 100 and 401 DD cents at output indexes zero and
one, with zero service fee. Reordering the accepted request failed. The
receipt became unconfirmed on block invalidation and returned with the same
TXID and outputs when the block was reconsidered. The provider recorded one
miner-fee event matching the confirmed transaction.

The merchant batch variant passed 168 focused native tests and
`wallet_paymaster_failover.py --descriptors --merchant-batch`. The voucher's
signature binds the ordered recipients. Reordering the invoice failed before
quote preparation. A second wallet with separate funded inputs attempted to
redeem the first wallet's active voucher and received no quote. Its unsigned
request closed safely. The first wallet paid both recipients in one confirmed
transaction and retained the same receipt through the reorg test.

## Merchant invoice voucher vectors (2026-12-11)

A focused Windows x64 Release rebuild passed three native wire cases with
186 assertions. The independent Python decoder verified the same fixed
voucher bytes, Schnorr signature, redemption key and eight validation cases.
These include exact expiry, a changed network, invoice or recipient, and
one cent or one satoshi above the authorized amount. The vectors cover the
voucher format and validation. Transport and redemption are not active yet.

A subsequent focused Windows x64 Release rebuild passed 78 native cases with
3,469 assertions. This covers the V8 quote envelope and the provider wallet
transaction that binds one voucher to one order, quote, budget and reserve.
Two distinct orders competed for one voucher in the test. Only the winning
order obtained a quote. A failed signature commit left the voucher reserved
and returned no signature. After commit and reopen, the same approval returned
the exact persisted response, including after expiry. An older wallet copy
could not sign.

A focused rebuild for the distinct merchant policy and signed discovery
offer passed 94 native cases with 15,306 assertions. Offer selection requires
the issuer's signed capabilities, the matching invoice and the exact payment
amount. Ordinary selection omits the merchant-only offer. The provider
configuration and issuance are exercised separately in descriptor Regtest.
Fresh Windows x64 Release daemon and CLI builds configured a merchant provider,
relayed its signed offer, issued two independent vouchers for one invoice,
and rejected issuance by an ordinary provider and above the configured fee cap.
The focused transport, wire, client selection and provider wallet tests passed
126 cases with 19,817 assertions. The existing paid provider-first switch also
passed on the relinked daemon.

A later focused Release build passed 131 native cases with 19,998 assertions.
The descriptor Regtest rejected a changed invoice and a changed recipient
amount. A wallet with no DGB paid exactly 500 DD cents with zero service fee
after the provider disconnected. The provider rejoined after confirmation and
recorded one transfer event matching the on-chain miner fee. The complete
public-sponsored provider switch also passed on this daemon.

The focused Release build for the versioned customer tariff passed 137 native
cases with 20,049 assertions. The discounted descriptor Regtest charged five
DD cents against a reference cost of ten on a 500-cent invoice. It rejected a
four-cent voucher ceiling, held the exact five-cent daily allowance, and
recorded the same service fee and miner fee after confirmation. The native
tests reject a voucher when the signed offer's tariff changes. The free
voucher also passed on the same rebuilt daemon.

## DigiDollar invoice link codec (2026-12-11)

The focused MSVC daemon also completed the descriptor Regtest through the
automatic `senddigidollar` wallet adapter for both merchant tariffs. Each run
rejected a substituted amount and DGB/automatic fee modes before authorization.
With the provider offline after approval, the client published and the
recipient received exactly 500 DD cents. The provider reconciled one matching
miner-fee event and the wallet charged zero or five DD cents, respectively.

The focused MSVC Qt application and test binaries linked from updated source.
`ddReceiveRequestDialogFormatsURIAndAmount` covered ordinary DD URI formatting.
`ddPaymentServerDispatchesInvoices` rendered the bound QR, delivered its URI
through a Qt file-open event, checked the locked recipient and amount, and
exercised Clear, unknown required parameters and ordinary DGB dispatch.
`URITests::uriTests` and 83 native wire and sponsorship tests passed.
System scheme association is configured by the operator. Physical scanning and
the clean product build remain operator checks.

A focused Release rebuild passed 83 native wire and sponsorship cases with
3,461 assertions. The native codec and an independent Python implementation
produced the same canonical link digest with exact cents and percent-encoded
text. The native tests also rejected duplicate fields, unknown required fields,
the wrong network, a substituted sponsor and an expired voucher. The Qt
entry points require separate integration and verification.

A rebuilt Windows x64 Release daemon issued both a free and a discounted
invoice link over RPC. Each descriptor Regtest compared the native link
byte for byte with an independent Python encoding and confirmed the payment
from that link. Requests with a missing voucher, a substituted commitment,
or an unknown required parameter were rejected before quote preparation.

## Provider-first send and switch in Qt (2026-12-11)

A focused Windows x64 Release rebuild covered the Qt controls, RPC adapter
and daemon. The relinked Qt test executable with the updated wallet backend
passed the provider-first switch and publication tests, the three wallet
cancellation round trips and the existing offline-provider recovery test.
The relinked daemon passed a two-provider switch through `senddigidollar`
and the ordinary AUTO/DGB regression. A separate descriptor Regtest
restarted the client with Dandelion and again after publication, verified
the exact retry and mined the transaction after the local stem embargo.

## Linked provider switch through RPC (2026-12-11)

A focused Windows x64 Release rebuild passed nine native cases with 319
assertions. These covered the closed-order gate, a failed successor commit,
exact replay, and rejection of a second successor. Four descriptor Regtests
used two independent providers, with both paid and public-sponsored offers
and an outage before or after the first provider signed. Only the linked
payment confirmed. It reused the original DD input, and the original
provider's reservations remained visible.

## Qt publication of a retained provider-first session (2026-12-11)

A focused Windows x64 Release Qt build and relink passed 22 test rows.
The publication test verified explicit confirmation of the exact commitment,
cancellation of the dialog, and withdrawal of the action by a fresh Core
snapshot. The existing session action matrix, wallet cancellation round trips
and offline provider switch regression also passed.

## Client publication of provider-first payments (2026-12-11)

A focused Windows x64 Release rebuild passed 16 native cases with 1,044
assertions. The relinked daemon passed paid and publicly sponsored publication
through RPC with the provider service stopped, including exact retry, a
mismatched commitment, confirmation, and a single service-fee debit. The
sponsored case also restarted the client with wallet broadcasting disabled,
verified that unsigned cancellation remained available, then re-enabled
broadcasting and published the retained payment. The legacy paid privacy
Regtest passed on the same daemon.

## Offline provider-first cancellation (2026-12-11)

A focused Windows x64 Release rebuild passed 11 native cases with 365
assertions. These covered cancellation before and after the provider reply,
a failed cancellation commit, a late reply, and refusal to cancel an open
session from an older backup. The relinked daemon passed the paid and publicly
sponsored descriptor Regtests after disconnecting the client. The client
released its input and service-fee hold, balances were restored, neither
mempool contained the transaction, and the provider's fee hold persisted.
The existing descriptor failover Regtest also passed.

## Negotiated provider-first signing on Regtest (2026-12-11)

A focused Windows x64 Release rebuild passed nine native cases with 374
assertions. The relinked daemon passed the paid and publicly sponsored
descriptor Regtests with strict RPC result checking. Each exercised the
authenticated capability and approval exchange, verified that only the
provider inputs carry witnesses, replayed the exact PSBT, and checked that
the exchange produced no mempool entry or recipient funds. The provider
advertises this capability on Regtest.

## Confirmed provider-first payment accounting (2026-12-11)

A focused Windows x64 Release rebuild passed 83 cases with 4,199 assertions.
The confirmed-payment test mined the transaction, checked the exact provider
witness and wallet observation, verified that a failed commit left the
reservation intact, and replayed the confirmation without charging twice.
The existing paid and sponsored privacy Regtests passed with the relinked
daemon using the legacy payment path.

## Provider-first approval and signature retention (2026-12-11)

A focused Windows x64 Release rebuild and relink passed 130 cases with 20,734
assertions. Three additional cases passed with 326 assertions and covered
concurrent quote admission, contention for one pool slot, and mature
active-chain conflict evidence. The provider tests covered failed commits, exact replay after
restart, refusal of an older backup, authenticated cancellation before
signature exposure, and settlement after an active-chain input conflict
reaches the safety depth. The client test verified durable approval and
provider response bytes across reopen with the client transaction witness
still absent. The native and Python vector readers passed 14 fixed cases,
including V7 paid and public-sponsored requests and two downgrade cases.
The relinked daemon ran the existing paid and sponsored descriptor privacy
tests and descriptor failover test on the legacy payment path.

The provider-first capability was disabled for these runs.
Logs are in `.ai/paymaster-plan-baseline/`.

## Role-restricted signing in either sequence (2026-12-10)

A targeted Windows x64 Release rebuild of the Paymaster PSBT validator, wallet
signer and two PSBT test translation units passed 14 cases with 1,367
assertions. The wallet test covers producing a provider-only PSBT, rejecting a
wrong first signer and a corrupt provider witness, and retaining the exact
provider witness through client signing. A daemon relinked with the two
changed production objects passed both descriptor public-data comparisons
and the descriptor failover test on the existing payment path.

A subsequent focused Windows x64 Release build passed 121 client, wire and
transport cases with 19,637 assertions. They cover a proof bound to the Direct
channel and signing order, the V3 order hash, the V7 approval bound to the exact
quote, and rejection of a reply that carries a client witness. The mode still
requires the live provider worker and its durable response and replay transition.
The relinked daemon passed both descriptor public-data comparisons and the
descriptor failover test using the legacy payment path.

## Wire and public-data baseline (2026-12-10)

The Windows x64 Release baseline uses product source at `0a2960cfba`. A targeted
rebuild of `paymaster_wire_tests.cpp` passed 73 cases with 3,279 assertions. The
independent Python decoder passed the same ten fixed interoperability vectors.
The paid and sponsored descriptor Regtests each confirmed a regular DD
transfer and a Paymaster transfer. The descriptor failover test also passed.
Those three Regtests used the existing baseline daemon and CLI. This stage
added tests and documentation.

## Renewing an expired unsigned recovery (2026-12-07)

On the Windows x64 Release build, the descriptor Regtest expired an unsigned
draft after the alternate provider had issued its capacity proof and response.
The same provider accepted a fresh draft inside the existing replay window.
The expired commitment was rejected, and confirmation settled only the
newly approved same-input return. Seventeen focused native tests passed with
1,301 assertions, including legacy recovery validation and provider expiry.
Logs are in `.ai/paymaster-recovery-capacity/`.

## Signature exposure during provider interruption (2026-12-07)

The Windows x64 Release daemon, Qt application and focused test binaries
were rebuilt with MSVC 14.43 and Qt 5.15.10 against existing build outputs.
The descriptor Regtest covered cancellation before signature handoff and
confirmed same-input recovery after handoff and client restart. The descriptor
offer-selection test also passed. Five wallet store tests passed with 567
assertions, including database commit failures
and restoration with a clock rollback. Qt covered the action matrix,
offline-provider cancellation, authorized recovery and ordinary DigiDollar
availability. Logs are in `.ai/paymaster-signature-exposure/`.

## Linked replacement after confirmed recovery (2026-12-07)

The Windows x64 Qt application and test executable were incrementally rebuilt
against the existing verified wallet library. Qt tested an exact recovered
outpoint in the replacement request, an excluded original provider, refusal
to open a replacement draft without its return artifact, and a one-shot
transport retry that leaves the polling parameters unchanged. The session
action matrix, authorized recovery path and ordinary DigiDollar actions
also passed.

The existing native wallet executable passed both the exact order binding
and reorg-sensitive payment observation tests, with 303 assertions.
Build and test logs are in `.ai/paymaster-linked-replacement/`.

## Client cancellation after provider interruption (2026-12-07)

Windows x64 Release on `e779305df9` plus the current client cancellation
changes. Recompiled the changed wallet and Qt sources with MSVC 14.43 and Qt
5.15.10 and relinked `digibyted`, `digibyte-qt` and the selected test
executables against the existing Windows build outputs.

- Qt covered the visible cancellation action, unavailable recovery provider,
  reservation protection, and opening another payment only after Core
  confirmed cancellation. The session action matrix and all unsigned
  recipientless cancellation cases passed.
- The native expiry regression passed all 36 assertions. A status check
  retired the expired unsigned recovery without a new block and kept the
  original input reserved.
- The extended `wallet_paymaster_failover.py --descriptors` passed with seed
  `5085629764313323910`. The `--descriptors --v2transport` run passed with
  seed `20261207` after the fixture's reconnect waited for the intended
  peer independently of short-lived Direct sockets. The test covers a
  provider disconnect before signing and
  process shutdown after signing, client restart, unsafe cancellation
  refusal, exact alternate-provider recovery and both sides' accounting.
  The original fee remains reserved at one confirmation for reorg safety.
- The previous failover fixture read `provider_id` before Core bound an
  attempt. Extending it exposed a second failure in strict RPC validation.
  The provider returned `deadline_elapsed` inside `recovery` without it in
  the result schema. The rebuilt Windows daemon and Qt executables share
  the corrected schema across the client and provider RPCs.
- Four targeted Qt checks and seven native store, recovery and DD input
  selection checks passed. Adjacent Regtest selections passed for Paymaster
  reorg, lock ownership, ordinary DD sending with Paymaster disabled and
  mixed-output DigiDollar accounting.
- Working-tree boundary checks and all seven boundary fixtures passed.

Build and test logs are in `.ai/paymaster-client-exit/` and
`.ai/paymaster-outage-checks/`.

## Provider lock reporting and standard CLI build (2026-12-07)

Windows x64 Release on `ad7916b53f` plus the local RPC schema, lock display
and CLI link fixes. The incremental one-job MSBuild invocation built
`digibyte-cli`, `digibyted`, `digibyte-qt` and `test_digibyte-qt` with exit 0.
The stock CLI project linked its declared consensus and secp256k1 libraries
without a local targets import. The binary reported v9.26.7 and advertised
`-paymastersetup` and `-paymasterstatus`. The Autotools dependency list was
aligned with the existing transaction-tool link order. No Autotools build
was executed in this check.

| Regtest selection | Result |
| --- | --- |
| `wallet_paymaster_locks.py --descriptors` | Passed in 23 seconds. Checks manual lock reload, a single entry when both protections apply, distinction from idle pool liquidity, and continued lock reporting for the reserved carrier after manual unlock. |
| `wallet_paymaster_reorg.py --descriptors` | Passed in 27 seconds with strict RPC result validation. |
| `wallet_basic.py --descriptors` | Passed in 99 seconds, including ordinary wallet lock/unlock RPCs. |

The three variants ran sequentially and the runner exited 0. Seven boundary
fixtures and working-tree dependency checks also passed. Build arguments,
functional logs, the source diff and executable fingerprints are in
`.ai/paymaster-lock-cli-fix/`.

## Incremental Windows build (2026-12-07)

Source `ad7916b53f4a5b991afc98ac5b45fa7db157f487` with a working-tree change to
the Paymaster RPC result schemas and the lock fixture. Windows x64 Release,
MSVC v143/14.43, static Qt 5.15.10, one MSBuild job. The daemon, GUI and Qt test
binary built with the normal project targets. The CLI linked with a local
targets import adding `libdigibyte_consensus` and `libsecp256k1` after the
standard CLI link failed with `LNK2019`/`LNK1120`. The focused native binary
contains seven test source files. Its alternate output name produced MSB8012,
so the test launcher explicitly used `test_digibyte-paymaster-focused.exe`.

| Check | Result |
| --- | --- |
| Native focused | 14 selected cases, 1,798/1,798 assertions, exit 0. Covers the fixed-width MSVC integer implementation, liquidity targets, exact provider authority and role locks, unavailable finance and DD inputs, SQLite/native checkpoint replay, and index readiness. |
| Qt | Six selected functions, 19 data rows excluding init/cleanup, all passed. Covers guided setup, finance paging, send closure, ordinary DD availability and ordinary DGB wallet controls. |
| `wallet_paymaster_reorg.py --descriptors` | Passed in 31 seconds with strict RPC result validation. Earlier runs exposed schema gaps in send, session inspection and receipt replies. The shared schemas now describe the actual observation, original order and retained attempt fields. |
| `wallet_paymaster_locks.py --descriptors` | Failed. The diagnostic rerun reached the final assertion. The carrier remained reserved in the pool and was not spendable through ordinary DD listing, but disappeared from `listlockunspent` after the manual unlock. The lock-list assertion remains enabled. |
| Architecture | Seven boundary fixtures passed. The committed documentation comparison and working-tree dependency check passed. |

The local artifact directory `.ai/paymaster-ad7916b/` contains build arguments,
logs, the candidate diff and SHA256, executable fingerprints, and exact test
selectors. The [candidate gates](#required-candidate-gates) still require
a clean rebuild and the broader platform, sanitizer, and compatibility checks.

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
