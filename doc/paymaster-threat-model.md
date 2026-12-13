# Paymaster threat model and security review index

Scope: the implementation described in [PAYMASTER.md](../PAYMASTER.md).
This is a source-grounded review index, not independent certification or a
claim that all tests passed at HEAD. See [release evidence](digidollar-paymaster-release-gate.md).

## Assets, actors and trust boundaries

Protect client DD, provider DGB/DD, private keys, explicit fee authority,
spending budgets, durable request identity and recovery evidence. Either remote
party, directory peer or network relay can be malicious. Treat RPC clients,
wallet backups and local storage as separate boundaries; authenticated local
RPC is not a public payment API.

The client trusts local validation, not provider claims of payment success.
The provider validates exact transaction intent and its own exposure rather
than trusting client PSBT metadata. Encrypted transport is not provider identity.
The GUI cannot grant authority by displaying an offer or clearing a form.

## What each observer can see

For a batch, each authenticated quote provider sees the entire group and
the transaction links all recipients publicly. The voucher and tariff remain
private to the merchant, payer and provider. The invoice URI carries commitments
and the aggregate amount. The Qt console filters voucher issuance and both
send commands. Keep private voucher arguments out of shell history.
Funding mode changes the DD outputs and provider inputs. Both modes use the
same Direct authentication, quote and signature sequence.

| Observer | Data available at that boundary |
|---|---|
| Discovery peer | The signed provider announcement includes identity, reachability, offer terms, and admission outpoints with their creating transactions. The announcement contains no client order, recipient or operational capacity proof. |
| Direct provider | Before channel authentication the listener sees the connection and the challenge for its provider identity and genesis. After authentication the capacity request gives request/session IDs, nonce, funding class and carrier requirement. The subsequent intent reveals client DD outpoints, exact recipient script and cents, change script and input-control proofs. Once submitted, the provider has the template and usable client transaction witnesses. It can correlate attempts it handles. |
| Client wallet | The signed capacity proof identifies the provider's proposed operational DGB outpoint and, for a paid quote with a service fee, the DD carrier. The client can compare these against admission announcements and prior offers. The quote adds the full set of transaction inputs, outputs and both fees. |
| Merchant | A merchant can verify the receipt against its destination and confirmed DD amount. From the public transaction it can also see input outpoints and other outputs. Disclosure of an invoice, identity or a local request ID requires a separate channel. |
| Transport intermediary | BIP324 protects Direct message content. Socket endpoints, timing and traffic size can still be observable. Tor changes who sees each connection endpoint. It leaves the transaction's public contents intact and provides no guarantee against timing correlation. |
| Blockchain observer | An ordinary DD transfer and either Paymaster mode expose the DD transfer type, input outpoints, witness, recipient/change scripts, DGB amounts and DD cents encoded in transfer metadata. The paid mode exposes its extra DD output. Fees below 100 cents are combined with a carrier return, while fees of 100 cents or more use a standalone output. A sponsored transfer has no service-fee output or funding-mode label. Public knowledge of slot funding, amounts and spending patterns may link activity across orders. Reusing an input across provider attempts discloses a common outpoint to each provider that received that intent, even if only one variant becomes public. |
| Local logs and wallet data | Logs depend on debug categories. Network diagnostics can reveal connection and message information, wallet/relay diagnostics can disclose transaction IDs or failures, and status inspection can reveal order IDs. Wallet records contain exact authority and transaction artifacts. Limit access to both and use synthetic test data when exporting diagnostics. |

The [public-data Regtest comparison](digidollar-paymaster-testing.md#wire-vectors-and-public-data-baseline)
checks actual mined transactions and uses a separate wallet-side slot list to
attribute inputs. Addresses and amounts are directly visible. Ownership and the
identity of the recipient, any provider inference from public data, and the
connection that originated relay require outside evidence or inference.

## Required invariants and review locations

| Invariant | Implementation / verification focus |
|---|---|
| No extra client spend or recipient substitution | Exact manifests, commitments, `txbuilder`, `psbt`, wallet PSBT/finalization tests. |
| No provider signature outside approved terms | Provider policy, admission, input ownership and exact final transaction validation. |
| Fee and budget enforcement survives retry | Client/provider ledgers, retained commit authority, store/security tests. |
| Capacity proof before sensitive intent | Protocol, channel authentication, transport/admission tests. |
| Replays do not create another payment | Canonical request IDs, atomic store transitions, send/recovery tests. |
| Timeout does not release signed exposure | Reservations, retained bytes, chain reconciliation, reorg/lifecycle tests. |
| Work and storage are bounded | Wire size, inbox/queue limits, session cap, eligible unsigned pruning. |
| Wallet lifecycle does not reset authority | Restore guard, independent checkpoint, backup/adoption/rollback tests. |
| Setup/refill spends only approved funds/fees | Shared setup, finite commands, maintenance limits, whole-slot refill tests. |
| Ordinary DigiByte checks remain intact | Integration boundaries and ordinary DGB/DD regression coverage. |

Consensus/script checks, wallet history/index readiness and final transaction validation are
mandatory. Performance or UI changes must not bypass them.

## Signing, accounting and recovery details

Capacity validation binds genesis, provider/session/request, nonce, reference
block, expiry, resource-control proofs and creating transactions to live inputs.
The later quote must match the persisted resource snapshot and funding roles.
Channel authentication is an additional transport binding, not a replacement
for financial capacity validation.

Local manifests bind exact inputs/destinations, fees, policy, capacity and
transaction template. Signing is role-scoped and requires `SIGHASH_DEFAULT`;
unknown/substituted fields fail closed. Without an accepted exact commitment,
high-level calls remain preparation-only regardless of the `prepare_only` flag.
Provider final bytes, authority, accounting and pool state commit before broadcast.
Historical spent-prevout reconstruction requires an opaque exact-final preflight
proof bound to the transaction/witness and current chain observation. A txid,
presence enum or caller-supplied boolean cannot enable that reconstruction.
A witness variant of the same template counts as present only when the node
itself validated it in a pool or an active-chain block; a local or supplied
variant never establishes presence.
Clients validate txid/wtxid, all inputs/outputs/witnesses and actual-prevout
script execution against the trusted PSBT, with applicable mempool preflight.
Late negative results cannot overwrite a final commit or release its authority.

Provider limits bound per-transaction, reserved and rolling spending/completions
as well as request counts. Paid maintenance has separate explicit approval.
Client outstanding fee reservations continue to count even after 24 hours;
spent fees age out of the daily window. RPC options cannot raise wallet limits.
These limits do not cap recipient spending or implement an agent-wide budget.
Accounting uses durable atomic transitions and monotonic accounting time.

Ordinary provider fallback ends before a user PSBT exists and preserves client
inputs. `retry_same` creates no new quote, attempt or signature. Authorized
`cancel_to_self` can use a distinct eligible user-paid provider, with inherited
privacy requirements and exact original client inputs/fresh wallet-owned returns.
It needs explicit acceptance of its own recovery commitment. Without suitable
DGB or a reachable eligible provider, recovery can remain delayed.

Conflicting signed capacity/quote claims produce durable evidence and local
provider blocking. A staged first signed claim is evidence, not spending
authority. Database/local-authority failure is distinct from an invalid remote
artifact and must not acknowledge work as successfully consumed. Queue leases
protect ownership across persistence operations. Ordinary coin selection still
protects pool/session inputs when safety state cannot be read.

## Recorded findings and disposition

The identifiers below preserve traceability to the detailed pre-consolidation
review at `e7c2c8c4bd:doc/paymaster-threat-model.md`. Corrections are source
changes with selected regression evidence, not proof against every variant.

| ID | Finding / result | Current handling and remaining limit |
|---|---|---|
| TM-001 | Rolling budget pruning invalidated evidence needed by retained signed commits. | Retained exact commit authority supports historical execution/retry without new approval or recreated budget. |
| TM-002 | Expired unsigned provider history could grow without bound. | Normal sessions and alternative provider recoveries share an 8,192-record admission cap. Eligible unsigned records are pruned after replay retention, at most 64 of each kind/pass; signed/ambiguous history remains protected. |
| TM-003 | Stale backup could forget signed liabilities and reset spending budgets; reproduced using SQLite/regtest. | Restore guard before load callbacks and independent checkpoint; reviewed adoption only. Rolling back wallet and matching checkpoint together remains outside protection. |
| TM-004 | Two encrypted relay legs could forward authentic messages while exposing payment metadata. | Identity/session/genesis/nonce-bound channel proof before metadata. Real encrypted two-leg test exists; full hostile TCP relay and traffic-analysis coverage remain open. |
| TM-005 | Mutation and budget-race scenarios. | Selected defensive tests; no general claim that all races are excluded. |
| TM-006 | Lost replies, replay and reorganization. | Durable exact replay and local reconciliation; signed recovery exposure retained through 240 confirmations. Provider conflict closure additionally requires exact shared-input/ancestor and active Merkle evidence at that depth, with current-tip recheck and bound checkpoint accounting. Deeper/pruned history is not an unlimited guarantee. |
| TM-007 | Storage/durability failures. | Simulated transaction failures and real SQLite page-cap/commit-denial reopen checks; physical ENOSPC, fsync, torn-write and power-loss coverage remain open. |
| TM-008 | Public sponsorship budget drain. | Public callers may consume intentionally authorized budgets; caps/admission bound exposure, not Sybil abuse. |
| TM-009 | Parser/injection robustness. | Selected mutation checks found no additional injection; fresh sanitizer, fuzz and load evidence still required. |
| TM-010 | Unsigned announcements from a few netgroups filled the shared gossip window before signature verification, so honest announcements were dropped. | Before the signature only sender peer/netgroup windows are charged; shared windows follow verification, with a separate renewal window for listed identities; invalid signatures disconnect. Fresh signed identities can still exhaust the new-identity window; listed providers keep renewing. |

## Residual operational risks

- The operating unlock is wallet-wide and lasts until locking/unload/shutdown;
  it is not a Paymaster-only key permission. RPC access must remain protected.
- Wallet encryption protects signing keys, not every payment-intent record or
  log field. Backups/logs can expose metadata.
- Independent checkpoints do not defeat rollback of the whole data directory
  or coordinated wallet/checkpoint snapshots. Cloned provider stores must not
  operate independently under one identity.
- Releasing capital with `checkpoint_lost` retires only the local wallet's
  copy. A copy elsewhere, with its own current checkpoint, is not fenced.
- Announcements can outlive capacity. Transport failure or quote expiry does
  not establish that no transaction was signed/broadcast.
- Public sponsorship intentionally spends provider DGB. Fee limits and request
  limits are economic controls, not identity or anti-Sybil guarantees.
- Tor hides some routing information; it does not guarantee anonymity against
  traffic analysis or a compromised endpoint.
- Recovery transactions can race the original and need confirmations. A local
  cancellation action cannot revoke an already valid remote signature. If the
  original wins against a signed recovery, the session completes as paid at
  the safety depth and the recovery fee reservation is released.

New restricted sponsorship is disabled. Legacy artifact readers/recovery support
must not be confused with permission for fresh restricted signing.

## Evidence discipline

Record actual verification and limits in the
[release evidence](digidollar-paymaster-release-gate.md), following the
[runbook's result requirements](digidollar-paymaster-testing.md#preparation-and-result-recording).
Preserve failure reproductions in test/build artifacts; selected tests do not
establish full product or independent security acceptance.
