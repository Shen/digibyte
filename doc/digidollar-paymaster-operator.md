# Paymaster operator guide

This guide targets Mainnet operators. Read the
[Mainnet node configuration](digidollar-paymaster.md#mainnet-provider-configuration)
first. GUI and interactive CLI use shared setup decisions and persisted Core
policy. Automatic provider work runs in the daemon; neither a GUI nor CLI watch
must remain open.

## First provider setup

For a conditional `setpaymasterpolicy` update, pass the reviewed
`expected_provider_policy_hash` as the second argument. Use 64 zeroes to
require first creation. On `PAYMASTER_PROVIDER_POLICY_CHANGED`, reload and
review the current offer and tariff. Omitting the hash retains the existing
unconditional update. The guided setup and Qt editor check the reviewed offer.

Before setup, confirm Mainnet (`getblockchaininfo.chain` is `main`), the node
data directory and provider wallet. The same wallet name on another node is
not the same provider. Use a fresh identity for each independent provider;
do not clone a running wallet.
The node needs a reachable advertised Direct endpoint and local authenticated
RPC for administration. Verify the listener externally as described in
[Mainnet startup checks](digidollar-paymaster.md#start-and-verify-mainnet-operation).
Rehearsals use the separate [Testnet/Regtest guide](digidollar-paymaster-test-networks.md);
select that test network and its wallet consistently instead of using the
Mainnet commands below.

Have confirmed DGB for reserve principal **and transaction fees**, and DD for
carrier reserves when offering user-paid service that needs them. Funding the
wallet is separate from authorizing the setup to allocate reserves. The preview
reports what is missing; no fixed amount in this guide guarantees every setup.
Do not move collateral or another session's reserved funds to make it pass.

### GUI sequence

1. Start the Mainnet GUI with its intended data directory, load/select the
   provider wallet, open **DigiDollar > Paymaster Network** and
   wait for current wallet/history/index readiness. A loading status does not
   create a second setup requirement.
2. Configure the node connection if needed. Review the bind address and advertised
   endpoint, apply the configuration plan, and restart the node explicitly if
   requested. Check that the correct wallet is selected again after restart.
3. Review identity and offer: display name, user-paid/public-sponsored models,
   amount range, service fee and quote/network-fee limits. Create the persistent
   identity only when needed; do not replace it for routine settings changes.
4. Review finite payment/sponsorship limits and reserve targets. Choose whether
   recurring paid refill is authorized and under which ceilings. Review the
   separate finite initial funding plan before approving transaction creation.
5. Choose autostart and unlock behavior deliberately. Review the final setup
   summary, approve intended changes, and follow funding/confirmation progress.
6. Verify current service readiness and actual free payment capacity, not only
   that setup was accepted. Back up the resulting wallet. An open offer or an
   announcement is not a successfully completed customer payment.

Both assistants offer **Small (1)**, **Standard (3)** and **Large (6)** payment
reserve targets, with individual counts available for advanced use. Existing
usable reserves count toward the target; choosing a smaller target does not
release excess reserves. Presets propose refill-fee ceilings but do not grant
approval until the final review. Reserve capital, customer-payment budgets,
recurring refill fees and the finite initial setup fee remain separate.

Autostart is editable in both assistants. Existing settings are imported;
a new provider proposes autostart on. Review the choice before applying:
autostart can start service in the current session and after a wallet reload,
subject to readiness and unlock. It is independent of the optional one-time
start request. Disabling the one-time request does not disable autostart.

The GUI result page refreshes funding/readiness every five seconds and offers
**Check funding and readiness**. CLI monitoring checks every two seconds.
For reserve steps awaiting funding, both show required capital, confirmed usable
funds, missing capital, pending incoming funds and the approved setup-fee
ceiling. Available funds exclude protected reserves and are shared across
pending steps, so do not add the available amounts together. Fee ceilings are
not fee estimates. Receive missing funds in the selected wallet, wait for
confirmations, or cancel uncreated work and review a smaller target under
**Settings > Reserves & refill** (CLI: the reviewed setup/pool RPC workflow).
Missing observations are shown as unavailable, never as zero. A failed GUI
refresh clears the earlier status. Closing either monitor leaves approved
Core work active; **Configuration saved** does not certify completed funding
or a running provider.

The main navigation separates **Overview**, **Activity**, **Income & costs**
and **Settings**. Reserve management is under **Settings > Reserves & refill**;
Overview and finance actions link directly to it. Node configuration requires restart; running-provider
offer changes use the reviewed save/restart path. Do not use tab changes as part
of a save procedure. If a save fails, inspect its error/status and saved values
before assuming the running offer changed.

**Settings > Node connection** separates running values, saved edits and
externally controlled read-only settings. Its **Connection test** view supplies
commands for a second node from the running advertised endpoint; it does not
discover an external address or run a probe. Follow the
[node startup and diagnostic instructions](digidollar-paymaster.md#start-and-verify-mainnet-operation)
for IP/Tor prerequisites, CLI paths and result interpretation.

**Settings > Start, pause & retire** is the first settings destination. It groups
the operation controls and retirement review, with a checklist of each action's
effects. These checkmarks describe the action, not its completion. **Reserves &
refill** links directly to this page; Overview retains its quick Start/Pause
controls. Both entry points use the same confirmations and readiness checks.

A confirmed stopped provider with saved settings can request **Resume** while
known budget, liquidity or node prerequisites remain unmet. Overview keeps the
prerequisite review beside Resume. This records a one-shot start request for the
current wallet session; it does not mean the provider is serving payments or
approve refill, increase limits or enable autostart. The waiting state is shown
explicitly. Pause or Stop cancels the request. Locked wallets and unknown,
restore/checkpoint errors still require review before the GUI offers Resume.
When already persistently stopped, Stop is disabled; **Retire** remains the
entry point for reserve release and the final balance/backup review.

For a spending-limit warning, compare the executable fee (currently 0.10 DGB)
with both the offer ceiling and per-payment safety limit, then check rolling
budget usage. A 0.50 DGB offer ceiling and 0.20 DGB per-payment limit can serve
the current fee; a ceiling or active limit below 0.10 DGB cannot. Limits never
increase automatically. RPC `can_accept_minimum_quote` only checks a hypothetical
one-satoshi quote and does not establish payment readiness.

Lowering a spending limit affects new offers. An existing quote keeps its
exact fee reservation. Both signing orders can proceed until the original
offer deadline (at most 60 seconds). For user-first payments the provider
can still complete an accepted customer signature until the retry deadline
(at most 24 hours). **Stop** blocks new signatures. Saved transactions remain
available for exact replay.

If reserved funds exhaust the available budget or slots when the announcement
is due for renewal, the automatic service can show `drain_only`. It continues
admitted work without opening new capacity. Renewal resumes when the wallet
is synchronized and ready again.

Overview, **Offer & pricing** and **Customer-payment budgets** identify conflicts
by model and DGB amount. Forms compare edits with the other policy's saved values;
unsaved changes do not clear Overview's saved-state warning. The GUI/CLI setup
and status use the same comparison. Inactive models do not block an offered
model, but Core still rejects a per-payment cap above its offer ceiling.

A positive cap below the executable fee can be saved while retaining a readiness warning.
Rejected saves preserve edits; successful saves reload combined provider status.
Loading or failed readback is shown as unavailable. Separately saved policies
can temporarily disagree: review both explicitly. Warnings never raise limits,
grant signing authority or expire like rolling budget usage.

| Action | Effect after confirmation |
|---|---|
| Start / resume | Enable the saved configuration and request operation subject to readiness and wallet checks. Existing budgets and automation preferences remain; autostart is unchanged. |
| Pause | Persistently disable service and autostart, including new reserve-setup signatures. Retain reserves, unfinished work and refill preferences; refill execution is blocked while paused. |
| Stop | Apply the **same persistent pause**. Optionally review full reserve release in a separate confirmation. Without release approval, its effect is the same as Pause. |
| Retire | Stop, check unfinished work, separately review full reserve release and eligible uncreated funding cancellation, then review wallet balances and a full-wallet backup. A confirmed release turns off automatic refill and revokes its fee approval. |

Approved full release through Stop also turns off refill and revokes its fee
approval. No action transfers funds or closes the wallet. Signed work remains
protected and can still confirm. Cancelling or failing a later retirement step
does not undo a confirmed stop; the remaining review stays incomplete. Ordinary
retirement retains the identity for a deliberate future setup. Restored-wallet
recovery can instead permanently retire it after a separate explicit review;
see [capital release](paymaster-capital-release.md).

A conflicted payment, recovery or maintenance transaction stays protected until
Core proves that an exact input (or bound ancestor) lost to an active-chain spend
with 240 confirmations. Status then reports `conflict_settled` for maintenance;
this closes that work without authorizing replacement signatures or refunding
spent sponsorship budget. Unspent provider sources return to reserves, while
manual locks remain. Normal release still needs its explicit preview/confirmation.
Keep txindex and unpruned history available: missing evidence or an unreadable
record preserves the protection and may require operator investigation.

### Finding and understanding configuration

Settings groups operation controls separately from service costs and technical
configuration. **Start, pause & retire** remains first. **Startup & processing**
contains autostart and the automatic/manual request-processing mode; automatic
reserve refill belongs to **Reserves & refill**. **Node connection** and
**Wallet & backup** retain connection, unlock and recovery tools.
**Node connection > Connection test** contains the commands and prerequisites
for an independent check; it does not alter the provider's readiness.

Review the three service settings in this order:

| Page | Operator decision | How it relates to the other settings |
|---|---|---|
| **1. Offer & pricing** | Payment models, amount range, DD service fee and DGB network-fee ceiling. | A user-paid customer pays the service fee in DD; the provider still pays the network fee in DGB. For readiness, match each active model's per-payment budget to the offer ceiling. |
| **2. Customer-payment budgets** | Maximum customer-payment DGB fees per transfer, rolling hour and day, separately for each model. | These do not fund reserves or authorize refill fees. Reservation, transaction-count and request-rate protections remain under the additional/advanced controls. |
| **3. Reserves & refill** | Complete payment-slot target, reserve capital, automatic refill and its separate transaction/hour/day fee limits. | DGB and DD capital remains wallet-owned and protected from ordinary spending. Only the actual network fees are costs. Existing usable reserves count toward the target; a refill may create fewer complete slots when funds are limited. |

On Regtest, `setpaymasterpolicy` accepts `estimate_network_fee: true` for
initial payment quotes. The provider uses the wallet's local fee rate and a
conservative estimate of the exact collaborative layout. It rounds the
result up to a satoshi and applies the 0.1 DGB minimum. The provider rejects a
fresh quote that has no usable rate or exceeds the offer ceiling. Each
operational DGB slot must cover the ceiling and standard Taproot change.
Omitting the setting selects the fixed 0.1 DGB initial-payment fee.
The CLI and Qt setup assistants retain a saved estimation setting when
editing an existing offer. Saving identical spending limits preserves the
policy revision bound to outstanding quotes.

A confirmed slot reserved for a payment remains protected and counts toward
the reserve target. A separate missing slot can still be refilled. If the
available DGB covers an output but cannot fund its transaction fee,
`PAYMASTER_POOL_WAITING_DGB` leaves confirmed complete slots available for
payments and announcements. Specific planning and signing errors still stop
the affected work. After
draining open payments, the automatic service can replace a consumed last
slot under the same readiness, approval and budget checks as a fresh start.

The pages link to related settings without saving edits. The reserve page keeps
current capacity and management progress refreshed, while preserving unsaved
target and fee edits. Advanced manual preparation, release and individual
reserve adjustments remain available on that page.

**There is no shared daily wallet cap across these budgets.** Each payment
model and reserve maintenance has its own allowance. For example, a 10 DGB
user-paid daily limit plus a 15 DGB refill daily limit permits up to 25 DGB
across those two categories, subject to their other checks. An enabled sponsored
model can have an additional budget. This example excludes separately approved
manual operations and ordinary wallet spending. Limits are ceilings, not
spending targets; unused allowances are not spent, and DD income does not
replenish a DGB fee budget.

Reserve configuration distinguishes **saved automation** from **form edits**.
The automatic-refill switch uses the saved targets and fee approval immediately;
missing fee approval requires a separate review. Editing targets or refill
limits requires Save. The form's approval checkbox authorizes refill fees;
the saved automation switch determines whether recurring refill is enabled.
Starting a stopped provider remains a separate action. Autostart also saves
through its own switch; it neither unlocks an encrypted wallet nor approves
additional spending.

### CLI sequence

The following assumes `digibyte-cli` is on PATH and the intended Mainnet node
uses the default data directory. If using a custom directory or port, add the
same `-datadir` and custom `-rpcport` to **every** command. A GUI node must run
with `server=1` for external CLI access. On Windows, use `&` and the explicit
`.exe` path when it is not on PATH; see the
[Mainnet PowerShell examples](digidollar-paymaster.md#start-and-verify-mainnet-operation).

First inspect connectivity and wallet selection (read-only):

```sh
digibyte-cli -chain=main getblockchaininfo
digibyte-cli -chain=main listwallets
digibyte-cli -chain=main -rpcwallet=provider getwalletinfo
```

`provider` is a wallet-name placeholder. If this is a new setup with no wallet,
the terminal assistant can select or create an encrypted descriptor wallet:

```sh
digibyte-cli -chain=main -paymastersetup
```

For an existing known wallet, select it explicitly:

```sh
digibyte-cli -chain=main -rpcwallet=provider -paymastersetup
digibyte-cli -chain=main -rpcwallet=provider -paymasterstatus
digibyte-cli -chain=main -rpcwallet=provider -paymasterstatus -watch
```

These are alternative entry points, not a sequence that must stay running.
The assistant covers wallet, connection, offer, costs/reserves, startup,
review/apply and funding completion. Existing-provider entry defaults to status
with explicit pause/resume, unlock, backup and settings actions. An explicitly
selected unloaded wallet is identified through `listwalletdir` and loaded only
after explicit confirmation. Loading may activate its previously saved provider
autostart. A lost load reply is checked through `listwallets`, never retried as
creation. Status mode requires an already loaded wallet and remains read-only.
Enter declines the final mutation/
funding review; type the requested confirmation to approve it.
In the capacity menu, Enter keeps the current targets and refill limits;
select a preset explicitly to replace that proposal. The funding monitor and
`-paymasterstatus` show preparation-specific amounts from the operator RPC,
not general wallet ownership balances as though they were all usable capital.

Setup requires a terminal and rejects noninteractive setup before mutation.
Do not automate it by piping answers/passwords. Automation uses the documented
individual RPCs and their explicit policy/plan/authorization contracts. `-watch`
is only observation: ending it neither stops service nor disables refill.
Saved settings are preserved until reviewed changes are accepted. Proposed
wizard values are suggestions, not network constants or future fee estimates.

## Routine operation and restart

Use these status views with the same node/wallet arguments as setup:

```sh
digibyte-cli -chain=main -rpcwallet=provider getpaymasteroperatorinfo
digibyte-cli -chain=main -rpcwallet=provider getpaymasterliquiditystatus
digibyte-cli -chain=main -rpcwallet=provider getpaymastersafetystatus
digibyte-cli -chain=main -rpcwallet=provider getpaymasterfinancestatus
```

`getpaymasteroperatorinfo` is a strictly read-only operations snapshot.
`getpaymasterfinancestatus` can reconcile persisted finance records with chain
observations before returning them; it is not a mutation-free database read.
Neither is approval for a new payment, reserve-funding transaction or service
restart. Distinguish this bookkeeping from signing/spending authority in scripts.

| Situation | Action | Check afterwards |
|---|---|---|
| Restart after an upgrade | Stop normally, replace the intended binary, restart with the same data directory/network and load the wallet. | Executable version, wallet selection, synchronization and restore/readiness state. Source changes alone do not update the process. |
| Encrypted wallet after restart | Explicitly unlock through the GUI/terminal workflow. | Intended unlock duration and provider status; autostart cannot supply a saved passphrase. |
| Change offered model or fee | Review saved policy, edit the offer and approve save/restart if running. | Read back the effective policy and current service state; existing client listings may be cached. |
| Temporarily exhausted targets | Inspect free confirmed slots separately from missing refill capacity. | Existing free slots can serve; missing targets do not imply all service must stop. |
| Pause future service and setup | Use the persistent pause action. | Service stopped, autostart/provider enablement paused; signed work still protected. |
| Resume after persistent pause | Use the assistant's reviewed resume path or deliberately re-enable the configured provider and start it. | `startpaymaster` alone does not undo disabled provider policy; restore/unlock/readiness checks still apply. |

For RPC automation, the normal persistent pause is this JSON-RPC method and
parameter array; it is a **state-changing** operation, not a status check:

```json
{"method":"stoppaymaster","params":[{"persistent":true,"pause_setup":true}]}
```

Execute it on the selected wallet endpoint using your authenticated RPC client.
It disables saved autostart/provider configuration and new setup signatures,
then stops service. It does not revoke existing signatures or release protected
funds. A bare `stoppaymaster` holds until an explicit start, a wallet reload or
a node restart; only then can saved autostart start the provider again. Complete
node shutdown is a separate operation; stopping a provider does not stop the node.

The stop barrier also covers a concurrent direct `submitpaymasterdigidollar`
call. Previously saved exact final transactions can still be replayed after a
stop; replay does not create another provider signature.

A confirmed stopped snapshot takes precedence over missing reserves or budgets
for a future restart. Open payments, restore/checkpoint errors and uncertain
release results remain visible; stopped status does not certify capital release.
`startpaymaster` with `wait_for_readiness=true` can retain a one-shot request for
the current wallet load. Inspect its returned state: acceptance is not readiness,
persistent autostart, wallet unlock or additional spending approval.

## Encrypted wallets and headless service

Continuous operating unlock uses `walletpassphrase` with timeout 0 and the
`paymaster_until_shutdown` option; `unlocked_until=-1` identifies that state.
Consult same-build help for argument names. Prefer the assistant's secret
input instead of exposing passphrases in process arguments or shell history.
It requires numeric loopback RPC or a configured local tunnel.

This unlock applies to the **whole wallet**, not only Paymaster signatures.
While `unlocked_until=-1`, every wallet RPC caller can sign and spend from the
wallet; Paymaster budgets and safety limits restrict only Paymaster work. Run
the provider in a dedicated wallet that holds only its reserve capital.
It ends on manual locking, wallet unload or shutdown. The passphrase is not
persisted for restart: encrypted wallets need fresh unlocking afterwards.
A timed unlock expires even when the Qt worker that requested it has finished.
If the wallet cannot schedule the timeout, it locks again. Check
`getwalletinfo.unlocked_until` before restarting service.

If a backup fails during checkpoint recovery, reload the wallet with its
original checkpoint and retry the backup after reconciliation. Keep the
previous backup until the new copy succeeds.

| Control | Meaning |
|---|---|
| Provider enabled | Wallet policy permits provider work. |
| Running service | Requests can be accepted when their prerequisites hold. |
| Autostart | Resume service after wallet load when ready. |
| Automatic refill | Maintain saved targets under separately approved limits. |
| Wallet unlock | Keys may sign; this alone neither enables service nor approves spending. |

For durable pause use the GUI pause action or persistent `stoppaymaster`
options, including `pause_setup` if finite setup must stop. Disabling autostart
does not itself stop an already running service.

## Reserves and availability

Protected DGB/DD reserves are excluded from available balance and shown
separately; wallet total includes them. Funds outside the pool may still be
insufficient for refill plus transaction fees. Manual locks, unconfirmed funds
and locked DD collateral are separate constraints.

After upgrading a wallet with older, ambiguous reservation-lock records, a coin
may remain manually locked after its Paymaster session closes. This preserves
any prior manual lock. Review the session, then explicitly unlock the ordinary
coin lock if intended; this does not remove an active Paymaster reservation.

The target is desired capacity, not an all-or-nothing service requirement.
Confirmed free complete slots can serve while further refill waits for funds.
Refill creates fewer **whole slots** when necessary, waits for confirmation,
and continues toward the unchanged target. This applies to DGB and required
DD carrier slots. See [pool setup](digidollar-paymaster-pool-setup.md).

No usable free slot means no new capacity. Cached announcements may remain
visible until expiry and become unavailable sooner. Exact offers reserve
capacity; listings do not. An open offer is not a completed payment. Activity
counters overlap stages and must not be summed into a payment count.

### Manual Activity results

Manual mode pauses recurring refill and automatic payment processing, including
on autostart. A separately approved finite setup can still progress. Use
**Pause** to prevent new setup signatures too.

In manual mode, **Activity** reports the outcome of the selected processing call.
Inspect its technical result when the outcome is unclear; the status refresh is
a separate observation and does not repeat that processing operation.

| Result | Meaning and next check |
|---|---|
| Deferred (`deferred=true`) | The work remains waiting within its original expiry. Inspect `deferral_reason` and the current prerequisite or limit. |
| Locally rejected (`rejected=true`) | The incoming message was discarded locally. `rejection_reason` explains the decision; it does not describe a signed provider response. |
| Signed rejection detail (`rejection_code`) | Keep this provider outcome separate from the local discard reason and inspect the accompanying result status. |
| Nothing processed (`processed=false`) | This call processed no matching work; it does not prove that every queue is empty. |
| Response delivery (`queued`) | `true` means queued for delivery, not delivered or confirmed. `false` means not queued; an absent value means delivery status was not reported. |
| Unexpected result | Missing/malformed required fields or contradictory state flags cannot establish success or an empty queue. Inspect the unchanged technical JSON. |

The summary distinguishes capacity checks, quote requests, recovery requests and
submitted payments. Diagnostic text is displayed literally. A transaction ID or
queued response still requires the existing chain-confirmation checks.

## Diagnosis

| Observation | Interpretation and next check |
|---|---|
| Reading provider status | Local snapshot loading; autostart may already be serving. Check Core status. |
| Waiting for history/index | Canonical checks remain necessary; do not disable scans. |
| Refill needs wallet funds | Inspect confirmed funds outside reserves, complete missing slots and fee allowance. Existing capacity may still work. |
| Waiting for confirmation | Inspect retained txid, mempool, peer connectivity and validated block progress. Mainnet miners confirm transactions; offer expiry is not a confirmation deadline. |
| Saved task without transaction | No confirmation is pending for that step; inspect prerequisites/funding. |
| Offer exchange failed | Inspect the same client request and provider Activity/logs before retrying. |
| Network statistics unavailable | Unknown snapshot, not zero supply or proof of lost funds; check synchronization/index diagnostics. |
| Restore guard | Use supported reviewed adoption/recovery; do not clear records to bypass it. |

For an approved plan with no transaction, inspect each asset's capital shortfall
and fee allowance as described in [setup](#gui-sequence). Fund the selected
wallet or cancel uncreated work and review a smaller target; waiting for blocks
alone cannot fix a capital shortfall. The existing finite approval can resume
when prerequisites are met, independently of recurring refill and autostart.
See [pool setup](digidollar-paymaster-pool-setup.md#finite-approved-setup).

Use operator/provider, liquidity, safety and finance status plus client session
inspection and node logs. Correlate time/wallet/request without publishing
secrets or unnecessary payment metadata. Temporary debug categories should be
restored to their prior settings after diagnosis.

## Backup and retirement

Back up the full wallet after identity and material policy/reserve changes.
Acknowledging a reminder does not create a backup. Restoration is guarded before
autostart; independent checkpoints detect stale wallet copies. Only supported
matching/quiescent states can be adopted after review. Do not operate cloned
stores as independent instances of one identity.
The checkpoint detects only an older copy. A copy of the whole data directory
carries its own checkpoint, and a node cannot see a copy that runs elsewhere, so
neither instance detects the other. Both can then sign conflicting quotes or
capacity claims for one identity; a client wallet that sees both keeps them as
durable evidence against that identity in its local reputation. Run each
provider wallet in one place only. To move it, stop it persistently, move the
whole data directory and start it only at the new location.
An interrupted native reserve transaction can resume automatically from its exact
saved signed journal during startup or maintenance reconciliation. This creates
no replacement signature. An interrupted ordinary provider-state commit also
retains an exact wallet-side mutation journal. Reloading this wallet with a
compatible build can finish only the mutation bound by the independent
checkpoint; do not reset that checkpoint to recover from a commit error.
If the failure happened before the checkpoint advanced, maintenance discards the
journal within about 30 seconds and ordinary sending works again without a
reload. Otherwise Core refuses manual coin-lock and wallet-flag changes with
"Paymaster checkpoint recovery is pending" until the wallet is reloaded; reload
before changing other captured records as well. DigiDollar's own coin
protection is not refused in this state: protecting new DD or collateral outputs
and releasing spent ones still write lock records, and replay keeps such a
change. For such an advanced checkpoint, other conflicting prior rows or a newly
added restore guard prevent replay and wallet loading. The wallet log then
shows "Paymaster checkpoint recovery refused:" with the reason, for example
`PAYMASTER_CHECKPOINT_JOURNAL_RECOVERY_FAILED`. These cases require review with
the exact original wallet and checkpoint preserved.
Missing/corrupt journals, stale checkpoints and legacy
pending markers remain blocked for review; do not clear the marker or delete the
independent checkpoint to restart service. See the
[recovery contract](digidollar-paymaster-implementation.md#wallet-lifecycle)
for the implementation constraints.
The independent checkpoint is a file in the data directory's
`paymaster-checkpoints` folder. Migrate the whole data directory with the
wallet. If that file is truly lost, unreadable or older than the wallet, capital
can still be released once with `releasepaymastercapital` and
`checkpoint_lost`. That permanently retires the identity in this wallet and
never recreates the file; other copies are not fenced. A file equal to or newer
than the wallet is not lost: it belongs to the current or a newer copy of the
wallet. See [releasing capital](paymaster-capital-release.md#restoration).
`walletbroadcast=0` suppresses local Paymaster submission as well as ordinary
wallet submission. Observations and protected commitments remain readable.
Startup can reaccept exact pending finals locally when broadcasting is enabled;
network relay follows wallet readiness and the ordinary resend schedule. Other
holders of an already signed transaction can still publish it independently.
Wallet backup and completion bookkeeping serialize with material configuration
changes. A later change restores the reminder, including changes in the same
timestamp second. If safety data cannot be read, the DD overview retains known
wallet totals and shows availability/reservations as unavailable; sending waits
for a readable balance.

For retirement, follow the [capital-release procedure](paymaster-capital-release.md).
It owns the stop/work-exclusion rules, exact plan approval, optional cancellation
of uncreated tasks and lost-reply handling. Ordinary release returns eligible
reserves to wallet selection without transferring funds or erasing history;
restored-wallet recovery has additional guards.

To cancel only uncreated reserve funding without retiring the provider, use
**Cancel uncreated reserve work** in the management-task card. It previews the
selected DGB/DD operations and turns automatic refill off on confirmation.
Existing reserves and signed transactions remain protected. GUI and headless
RPC steps are documented under [cancellation](digidollar-paymaster-pool-setup.md#cancellation-and-verification).

## Finance storage and page consistency

The pre-release finance store uses individual event records and derived time,
transaction, UTC-day and all-time indexes in the existing wallet database.
Existing v1 development history is validated and migrated atomically. A failed
migration leaves the old records intact; unknown versions are rejected. Use a
full wallet backup; CSV remains an accounting export rather than a recovery
artifact. Older binaries cannot read the v2 finance header.

Missing or damaged derived indexes make the observation unavailable and trigger
reconstruction from intact event records. Unknown versions or damaged event
sources remain blocked; reconstruction never releases payment reservations.
Failed reserve transactions with retained signatures remain open maintenance.

Alternative-provider recovery has its own `recovery` event: its service income
and network cost enter operating totals, but it does not count as a successful
recipient transfer or change the average recipient-transfer service fee.
This event uses kind value 5; older readers reject that unknown value. Keep a
compatible binary when reopening a wallet that contains recovery events.

Maintenance accounting uses the observed transaction fee. After an interrupted
commit, the safety budget may conservatively retain the full approved fee while
finance records only the exact fee established from the wallet transaction and
its inputs. Historical derived costs and their indexes/totals are repaired
atomically from that evidence; the safety budget and payment authority remain
unchanged. Missing fee evidence makes the finance observation unavailable rather
than turning the approved limit into a reported expense.

`getpaymasterfinancestatus` reports a `revision`. Its `cursor` is an opaque hex
value bound to provider, network, period/cutoff, revision and last position.
Pass the returned value unchanged. If data changes between pages, the RPC
returns `PAYMASTER_FINANCE_CURSOR_RESTART_REQUIRED`; refresh from the first page.
While committed changes are being reconciled, queries return
`PAYMASTER_FINANCE_RECONCILING`. The GUI shows this pending state and repeats only
the finance read; no funding or payment action is retried.
The GUI also checks revision consistency and abandons an inconsistent CSV
export before writing a file. Do not concatenate pages from different revisions.

`today`, `7d` and `30d` use UTC calendar days: today alone, today plus the previous
six days, and today plus the previous 29 days. Reorganizations remove an event's
old confirmed contribution before applying its current contribution. Replayed
transactions do not create a second booking.
