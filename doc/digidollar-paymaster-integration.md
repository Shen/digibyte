# Paymaster client integration contract

Integration version is 1. Use authenticated local wallet RPC and inspect
`getpaymasterclientinfo` from the selected build. Use `senddigidollar` for a single
recipient and `sendmanydigidollar` for a group paid in one transaction. Both
accept Paymaster funding on networks with active DigiDollar, including Mainnet.

Examples target Mainnet. Before preparing an order, verify `network` is `main`
and `genesis_hash` from `getpaymasterclientinfo` matches the intended chain.
Use the selected wallet endpoint and Mainnet DD recipient address. Keep backend
credentials, wallets and persisted orders separated by network; a test request
must not be replayed against a Mainnet wallet. For integration tests, explicitly
select [Testnet or Regtest](digidollar-paymaster-test-networks.md) and validate
that network instead. JSON examples below authorize real Mainnet spending when
completed through the acceptance step; they are not automatic test fixtures.

## Entry point and units

```text
senddigidollar address amount comment fee_rate selected_inputs amount_unit options
```

Unit is argument 5 and options argument 6, zero-based. Prefer integer cents
with `amount_unit="cents"`. Explicit dollars are supported; ambiguous decimal
requests without a unit are rejected. One DD is 100 cents. Recipient bounds
are 100..10,000,000 cents; user total is at most 10,000,000 cents.

For an invoice, leave fee deduction/sweep disabled: `payment_cents` is received
by the recipient, `service_fee_cents` is additional, and `user_total_cents` is
the sum. `subtract_paymaster_fee_from_amount` instead makes the entered amount
the exact total; unrepresentable rounded totals fail.
`network_fee_satoshis` comes from the signed quote and is the miner fee paid
by the provider in DGB. A merchant voucher authorizes that fee up to its
signed ceiling and can also bind a discount on the DD service fee. Retrying
an existing authorization keeps the same absolute DGB fee.
`send_all_spendable_dd` uses spendable inputs, excluding protected reserves.
Sweeps forbid explicit selected inputs. In the Qt compose form, accepting a
changed manual selection ends wallet emptying and invalidates the offer preview;
the entered amount and fee deduction stay visible for review. Canceling the
input dialog preserves the draft. An existing request retains its original order.

For direct own-DGB transfers, both send RPCs return the saved `txid`.
`status=success` with `broadcast_state=submitted` means local relay submission.
With `-walletbroadcast=0`, `status=pending` and `broadcast_state=not_attempted`
mean the wallet saved the signed transaction locally. Track that TXID before
retrying. A later broadcast can still pay the recipient. Neither response
establishes confirmation.

### Batch payments

```text
sendmanydigidollar "" amounts [comment] [selected_inputs] [amount_unit] [options]
```

Omitting `options` pays the miner from the wallet's DGB. To use a Paymaster,
pass the same fee mode, request UUID, fee cap, privacy, selection, signing order
and optional provider/offer pair as for a single payment. Verify the wallet
reports `maximum_batch_recipients` and check `merchant_voucher_models` for
invoice support. Use `fee_mode="paymaster"` to require provider funding.
`auto` checks funding for the whole batch. With suitable DGB inputs,
the wallet requires an explicit direct send. Use
`getpaymasteroffers 501 '{"batch":true}'` to preview public providers for a
total of 501 cents. For an exact selection, include both
`preferred_provider_id` and `preferred_offer_id` from the same offer.

Example JSON-RPC parameters for preparation, with placeholder addresses:

```json
["", {"DD_FIRST":100,"DD_SECOND":401}, "", null, "cents",
 {"fee_mode":"paymaster","request_id":"550e8400-e29b-41d4-a716-446655442520",
  "maximum_paymaster_fee_cents":3,"signing_order":"provider_first"}]
```

The wallet orders distinct output scripts by their bytes. Check every
`address`, `amount_cents` and `vout` in `resume_order.recipients`, the chosen
provider, `network_fee_satoshis`, `service_fee_cents` and `user_total_cents`.
At 50 basis points, 501 cents plus the rounded 3-cent fee costs 504 cents.
A sponsored payment costs 501 cents. The payer always adds the single fee.
Batch requests reject fee subtraction and wallet sweeps. The maximum is
`maximum_batch_recipients` (32), subject to the DD metadata limit with change
and fee outputs. A one-entry map follows the single-payment contract.

Poll with the same arguments. After review, repeat with the returned
`authorization_commitment`. Use the existing publication and recovery actions
for the selected signing order. Reordering the JSON keys resumes the order.
Changing an amount or destination needs a new request and approval. Reconcile
every output against the same confirmed `txid`. Each contacted quote provider
learns the complete recipient group.
When the saved order is readable, `listdigidollarsendsessions` includes
`is_batch`. Qt lists batch work as RPC-managed and leaves its single-payment
form available. A missing flag gives no proof of the original order type.

### Provider-first signing

High privacy requires `user_first` and a Tor endpoint. A provider-first order,
including one required by a merchant invoice, uses local publication. Core
rejects this combination with `PAYMASTER_HIGH_PRIVACY_RELAY_UNAVAILABLE`
before a new reservation or provider exchange. It never silently lowers
privacy. For an existing order, refresh and check the available actions.

Select `signing_order="provider_first"` in the intent passed to
`requestpaymasterquote`. Supply the exact selected DD inputs.
Once the wallet returns a validated quote, pass its original unsigned
`psbt` and `authorization_commitment` to `walletprocesspaymasterpsbt`.
Repeat with the same arguments while waiting for the authenticated response.
When the call returns `processed=true`, its `psbt` contains the retained
provider witnesses only. Receipt of those witnesses leaves the transaction
unpublished. Public offers also support the default `user_first` workflow.

A merchant voucher issuer uses `sponsorship_scope="merchant_voucher"`
with sponsored funding and finite `restricted_sponsored` safety limits. The
provider signs vouchers with `issuemerchantpaymastervoucher` for an exact DD
address, amount and invoice commitment. Its signed directory entry advertises
the required capability and range. The voucher bytes are returned to the
issuer and passed privately to the customer.
The customer uses that provider's ID and supplies `merchant_voucher` and
`invoice_commitment` to `requestpaymasterquote`. The wallet verifies the
invoice and shows the exact recipient amount before approval. A free voucher
covers the provider's quoted miner fee up to the signed ceiling. If the
provider has signed, the customer can publish through the same provider-first
action even after the provider disconnects.

For a discounted customer tariff, configure
`sponsorship_scope="merchant_discount"` with `user_paid` funding. The policy
rate is the reference rate. The tariff halves it and rounds down to the next
multiple of ten basis points. The existing DD fee calculation rounds up to
whole cents. For example, 200 basis points on 500 cents costs 10 cents at the
reference rate and 5 cents with the voucher. The customer sends 505 cents in
total. Pass an explicit `maximum_service_fee_cents` when issuing a discounted
voucher. The signed tariff binds the offer and policy so a changed rate or
fee cap requires a new voucher. A rounded price must give a positive discount.

[Native payment links](payment-links.md) define the ordinary DGB and DD fields,
desktop handling and exact amount rules. This integration adds sponsorship
fields to DD invoices. The standard fields use the same query parser and
formatter in the wallet, the RPC adapters and the desktop application.
Unsupported fields, incomplete bindings and unknown required parameters are
rejected before the form is changed. A wallet that only supports the native
format rejects extended DD links. Do not remove fields to work around a refusal.

The version 1 sponsor metadata consists of `pm-version`,
`pm-provider`, and, for a specific invoice, `pm-invoice` with `pm-voucher`.
The voucher parameter carries the signed terms commitment. Send the actual
voucher privately. `req-paymaster=1` requires a matching free voucher for the
exact invoice. A sponsor hint alone grants no payment authority.
`issuemerchantpaymastervoucher` returns the invoice link alongside the private
voucher. To prepare the payment, provide `invoice_uri` and `merchant_voucher`
in the `requestpaymasterquote` intent. The link supplies the recipient, amount
and invoice commitment. The provider-first approval still happens separately.
`senddigidollar` can select wallet inputs automatically for these invoices.
Pass the same address and cent amount as the link and supply `invoice_uri` and
`merchant_voucher` with `fee_mode: paymaster` and
`signing_order: provider_first`. Prepare with `prepare_only: true`, review the
returned terms, then repeat the exact request with its
`authorization_commitment`. A known discounted fee above the customer's
ceiling fails locally before voucher submission. On replay,
`resume_order.merchant_voucher_required=true` means the caller must supply
the original invoice and private voucher again. The wallet never returns
the private voucher in the order.

For a merchant batch, supply `recipients` as an array of
`{"address":"DD_FIRST","amount_cents":100}` entries to
`issuemerchantpaymastervoucher`. The default `batch_format="canonical"`
returns a link with an empty address and a mandatory `req-pm-batch` hash.
Deliver the address-to-amount map and private voucher separately. Use the
invoice options above with `sendmanydigidollar` and the matching map. The
voucher fixes the issuer, invoice, network, list, amount and fee ceilings.
Only the issuing provider can honor it. Submit batch links via RPC.
The single-address Qt form rejects them.

For a single invoice in DigiByte-Qt, open the DigiDollar receive request
and choose **Show merchant invoice QR…**. Paste the `invoice_uri` returned by the issuance RPC. Share the
QR or copied link and deliver the voucher privately. In the DigiDollar send
form, paste the link with the address paste button. The operating system can
also deliver the link to DigiByte-Qt. Configure that scheme association on the
client or pass the quoted link as an argument to `digibyte-qt`.

A bound link fixes the recipient and amount. **Send payment** asks for the
voucher and prepares the offer. Review the provider, recipient amount, service
fee and total before approving. **Clear** discards the payment draft so a
separate payment can be composed.

On Regtest, a sponsored `requestpaymasterquote` can carry an ordered
`recipients` array of `{address, amount_cents}` entries. Supply
`signing_order: provider_first` and the selected DD inputs. Public batches use
an exact `offer_id`. Merchant batches use an `invoice_commitment` and the
private voucher from `issuemerchantpaymastervoucher`, issued with
`batch_format="ordered"` for the same ordered recipients. Both
use zero DD service fee and a maximum total of 100,000 DD. The session returns the bound amounts under
`resume_order.recipients` with each expected output index. Use
`payment_confirmed` and the session `txid` to reconcile the whole payment.

On Regtest, a provider-first `requestpaymasterquote` can set
`maximum_replacement_fee_satoshis`. This commits to an opt-in RBF sequence
and an upper limit on the provider's future DGB miner fee. The original
payment still uses the quoted `network_fee_satoshis`. The wallet includes the
signed cap in `resume_order` and requires a fresh order for a different cap.

Use the same session lookup with `resolvepaymastersession` for every
replacement step. The predecessor must be in the local mempool for both
wallets when they sign.

| Action | Wallet | Required options |
| --- | --- | --- |
| `replacement_status` | Client | None. Read the current fee, ceiling and any saved approval or replacement ready to publish. |
| `replacement_preview` | Client | `replacement_network_fee_satoshis`. Review the additional DGB fee and exact commitment. |
| `replacement_approve` | Client | The same fee, `replacement_commitment` from preview and `renewal_of` when present. The wallet checkpoints the approval. |
| `replacement_provider_sign` | Provider | `replacement_approval` from the client. The wallet reserves the highest live fee and checkpoints its witnesses. |
| `replacement_finalize` | Client | `replacement_provider_response` from the provider. The wallet checkpoints the complete replacement. |
| `replacement_publish` | Client | `replacement_txid` returned by finalize. Reuse this exact transaction ID after a relay failure. |

When `replacement_status` returns `renewal_required=true`, the pending
approval has reached `expires_at`. Preview the **same** fee again. Review
and echo the fresh commitment and expired approval ID (`renewal_of`).
Repeating the exact approval request after a lost reply returns the saved
approval without extending the deadline. The provider can bind previously
signed witnesses to the new approval without reserving the fee twice.
Use only the response for that approval. A pending approval leaves the
last fully signed replacement available for publication. While replacement
history exists, `cancel_to_self` is unavailable.

If a confirmation is disconnected before the first increase, both wallets
must observe the original in their mempools again. The provider verifies its
saved transaction including witnesses and checks current spending limits.
An older wallet can restore the source bindings for this increase only if
the complete original input set remains in its pool. Missing or reassigned
entries block the increase. The original can still confirm.
While signed alternatives remain live, admission budgets cover the highest
possible fee even when a cheaper transaction confirms. The spending totals
charge only the observed winner.

Send the approval and reply over a private channel. All variants keep the
same recipient outputs, DD service fee and original voucher. The current
observed transaction ID and miner fee follow the variant in the pool or the
active chain. Wallet history keeps earlier variants. Count only the active
outgoing transfer for the order. A new approval is separate from resuming the original
transaction or recovering funds to the client's wallet.
In Qt, open the saved payment and select **Increase miner fee** under the
session actions. The provider can sign the private approval using the RPC
above.

Use `abandon_unsigned` with `resolvepaymastersession` to close the order
locally while the client signature is absent, including after receipt of the
provider witnesses. This releases the client's inputs and service-fee hold
offline. The provider keeps its own reservation when its signature may
have left its wallet. A restored session with uncertain signature history
does not offer unsigned closure.

When `resolvepaymastersession` reports `publish` in `allowed_actions`,
call it with action `publish` and the same `authorization_commitment` in
its options. The client signs and stores the complete transaction before
asking the local node to broadcast it. The provider service can be stopped.
The response carries the exact transaction for retransmission or export.
A lost response can be retried with the same commitment. Publication needs
wallet broadcasting and a ready node. High privacy remains unavailable for
publication because the current Dandelion relay can fall back to ordinary
relay. Use the session status to check for confirmation.

For provider-first orders, check `resolvepaymastersession` with `refresh`.
Two entries in `allowed_actions` describe the next step without granting a
new signature or adding a resolve method.

* `resume_provider_signature` means the wallet has validated the saved
  approval and still needs the provider response. Repeat the original send
  with that exact commitment. A prepare-only call cannot collect the response.
* `unlock_to_publish` means the response passed preflight while the wallet
  was locked. Review the payment and unlock for publication. Core repeats
  preflight before signing. An already finalized retry needs no new signature.

On Regtest, enable **Paymaster signs first** in the advanced Qt options,
then select a compatible offer. After the provider's signature arrives, use
**Publish payment** when Core offers the action. The confirmation shows the
recipient and DD costs. **Cancel payment** is available while Core can prove
the client has not released a payment signature.

To switch providers through RPC, close the original session first. Then
request a provider-first quote with a fresh `request_id`, an exact
`offer_id` from the second provider and the original `previous_session_id`.
Keep the recipient, recipient amount and privacy profile. Reuse an original
DD input in `selected_inputs` when it is still spendable. Core retains one
successor per closed session and requires a separate approval of its offer.
The link establishes local order history. The first provider still needs
chain evidence before releasing inputs under an outstanding signature.
For a fixed-recipient-amount draft, Qt carries the link into the next
provider-first payment to the same recipient for the same amount and privacy
profile. The wallet prefers an original spendable input in automatic coin
selection and honors explicit selected inputs.

## Preparation, explicit authorization, execution and resumption

`paymaster` and `auto` never fall through to an ordinary direct payment. For a
new `auto` request with suitable own DGB, Core returns
`PAYMASTER_AUTO_DIRECT_REQUIRES_EXPLICIT_DGB` before payment signing. Use a separate
ordinary send with only `{"fee_mode":"dgb"}` as options, removing Paymaster
authorization and selection fields, including `request_id`. That ordinary
API does not provide Paymaster request-ID idempotency; reconcile a lost reply
before retrying it. Without suitable DGB, `auto` can prepare the collaborative
flow below. If the direct plan also leaves change below the minimum DD
output, only an offer that absorbs that exact remainder within the fee cap
can qualify. An existing collaborative `auto` session always resumes its saved
order, including after the wallet receives DGB.

1. Persist a canonical lowercase UUID `request_id` and complete order before
   calling. Retain returned `session_id` and ordered `reserved_user_inputs`.
2. Prepare with `prepare_only=true`. This may reserve inputs, contact providers
   and sign input-control proofs when unlocked. It is not a read-only preview
   and does not authorize the payment signature.
3. Continue the same order until `authorization_required=true` and the exact
   commitment is available. Review recipient, provider, model, amount, fee,
   total and expiry.
4. Repeat without `prepare_only`, supplying the explicitly accepted
   `authorization_commitment`. The two options are mutually exclusive. This
   may sign and automatically submit; there is no deferred-execution promise.
   Changed terms require another explicit acceptance.
5. On response loss, inspect the existing session. Never automatically allocate
   a new UUID or assume an RPC error means nothing was signed.

Example JSON-RPC preparation parameters (replace recipient and UUID):

```json
["<DD recipient>", 500, "", 0, null, "cents", {
  "fee_mode": "paymaster",
  "request_id": "550e8400-e29b-41d4-a716-446655440001",
  "maximum_paymaster_fee_cents": 100,
  "privacy": "standard",
  "selection": "lowest_total_cost",
  "maximum_provider_attempts": 1,
  "prepare_only": true
}]
```

Identical concurrent retries join the durable order; material changes using
its ID fail before selection, fallback, cancellation or other preparation effects.
An existing order retains its original ordered inputs even while `CREATED`,
before hard reservations exist. New incoming funds do not replace that selection;
Core rechecks the original inputs against current ownership, locks and availability.
After detailed session pruning, replay needs the original ordered
inputs or fails with `PAYMASTER_SESSION_DETAILS_UNAVAILABLE`. Identity status
reads remain possible. Sweeps forbid explicit selected inputs; inspect pruned
sweeps through status rather than reconstructing a send.

## Worked request and authorization sequence

The preparation array above is the `params` value for `senddigidollar` at the
selected wallet endpoint, not a shell command. Replace its address and generate
a fresh UUID once for a genuinely new order. All subsequent calls for that
order keep the same UUID and material arguments. The illustrated amount is
500 cents = 5.00 DD; the 100-cent fee ceiling is a limit, not a price quote.

When preparation returns an exact commitment, store the result and compare its
recipient/provider/model/amount/fee/total with the intended order. Ask for
explicit acceptance of those exact terms. Only after acceptance send the same
parameters with `prepare_only` removed and the returned commitment inserted:

```json
["<same DD recipient>", 500, "", 0, null, "cents", {
  "fee_mode": "paymaster",
  "request_id": "550e8400-e29b-41d4-a716-446655440001",
  "maximum_paymaster_fee_cents": 100,
  "privacy": "standard",
  "selection": "lowest_total_cost",
  "maximum_provider_attempts": 1,
  "authorization_commitment": "<exact accepted commitment returned by Core>"
}]
```

Do not manufacture the placeholder commitment or recompute it from displayed
rounded amounts. This call can sign and submit. If the application crashes or
loses its response, read the same order first:

```json
{"method":"getdigidollarsendsession","params":[{"request_id":"550e8400-e29b-41d4-a716-446655440001"}]}
```

These method/params objects omit the transport envelope/authentication for
clarity; use your RPC client's normal JSON-RPC version and request ID. Wallet
selection and authentication belong to the transport, not the payment options.

Persist the order before RPC, and persist accepted terms/commitment before the
authorizing call. Keep request/session IDs, original material options, exact
amounts, ordered reserved inputs and known transaction IDs. Read/modify this
application record atomically so concurrent workers cannot create replacement
orders for the same invoice. This application responsibility does not replace
Core's own durable idempotency and authorization checks.

## Response handling for applications

Use authenticated RPC or the CLI to read full results. The Qt RPC console
hides arguments, result data and error details for commands that can carry payment
artifacts, including `getdigidollarsendsession`, `resolvepaymastersession`,
`submitpaymasterdigidollar`, `processpaymastersubmits` and
`processpaymasterresult`. The summary in `listdigidollarsendsessions`
remains visible. The console distinguishes RPC completion from failure and
may show a numeric error code. Completion alone says nothing about settlement.
These protections apply to nested calls too. Direct ordinary wallet calls
such as `encryptwallet` still show successful replies, including backup warnings.

The table describes the normalized send/session view, not every low-level RPC
response. Do not deserialize a quote or a recovery envelope as a send result.
`getdigidollarsendsession` returns the session object; `resolvepaymastersession`
returns an action envelope containing `session` and current permitted actions.

| Observation | Application behavior |
|---|---|
| Local readiness false / wallet locked | Show the actual prerequisite and retain order identity. Readiness failure is not payment failure or new-request permission. |
| Preparation without an exact commitment | Continue the same supported preparation flow; do not show a signable approval based only on an announcement. |
| `authorization_required=true` with exact terms | Request explicit acceptance; do not treat a previously accepted fee ceiling as acceptance of the commitment. |
| `status=pending`, or a txid/mempool observation | Track the existing order and known transaction. This is not confirmed recipient payment. |
| `status=success`, `payment_confirmed=true` | Verify the returned order/recipient/amount binding and local confirmation evidence. Apply any application-required additional confirmation policy separately. |
| `confirmation_state=recovery_confirmed` | Funds recovered to the wallet, not payment to the recipient; do not mark an invoice paid. |
| `status=unknown`, `observation_available=false` | The local chain read failed, or a pruned terminal record keeps no proof. Neither paid nor unpaid: re-read later and do not start a new payment. |
| `final=true` with canceled/failed/conflicted status | Terminal order, not success. Inspect the financial result before deciding what the user should do next. |
| Read failure, unsupported persisted version or unexpectedly missing known order | Treat outcome as unknown. Preserve IDs/evidence and investigate; do not release application obligations or send a new payment automatically. |

When a Paymaster reservation record cannot be read, `getdigidollarbalance`,
`listdigidollaraddresses`, `listdigidollarunspent`, `senddigidollar` and
`sendmanydigidollar` fail with `DigiDollar spendable balance unavailable`
instead of reporting a smaller balance.

Confirmation can change on reorg. Re-read the current view instead of treating
a previously observed success string as irrevocable settlement. Missing optional
fields are unavailable evidence, not zero-valued amounts or a free service fee.
Provider, fee and recipient terms come from the latest attempt bound to the
session. An unreadable or inconsistent latest attempt fails with a reconciliation
error; earlier attempts never supply replacement terms. A valid attempt still
waiting for a quote has no exact fee terms. Retained completion records without
attempt details likewise do not restore those terms or prove payment.

Core derives `allowed_actions`; a frontend may remove an action but cannot add
financial authority. Use only actions documented for the method being called.
Use `resume`, `resume_provider_signature` and `unlock_to_publish` to guide the
frontend. Do not pass these names as actions to `resolvepaymastersession`.
That RPC accepts `refresh`, `retry_same`, `fallback`, `abandon_unsigned`,
`publish` and `cancel_to_self` under the current guards. Regtest also supports
the fee replacement actions. State may change after inspection, so handle
rejection of an action that was previously allowed.

After detail pruning, a validated client tombstone is returned with
`artifact: "pruned_session"` and `allowed_actions: ["refresh", "dismiss"]`.
Unavailable creation/update times are omitted. `dismiss` is a local frontend
capability to clear the selected closed order and compose a new transfer; it is
not an RPC mutation. It establishes neither a current payment receipt nor an
exact recipient/fee amount. Qt accepts this sparse closure only in an
authoritative wrapped snapshot, without live attempts, recovery, inputs or
payment-confirmation claims. A failed subsequent observation revokes dismissal
until another valid read. Starting a new transfer from a completed session
requires the bound wallet and a fresh closure check. Retained transaction IDs
identify transactions without proving payment success.

New public sessions expose `resume_order`, containing the original canonical
recipient, amount semantics, fee cap, selection, attempt limit and ordered inputs.
Use these validated parameters for high-level resumption, then request exact
quote approval normally. They are replay metadata, not permission to sign.
An unavailable legacy, unknown-version or damaged record is returned as null
with `resume_order_error`; payment observations and signed retry/recovery remain
available. Qt disables preparation resumption when neither these parameters nor
its still-live immutable request are available. Integrations retaining their
original exact arguments can replay already accepted or signed artifacts through
the existing send RPC. New provider selection requires a version-2 order with
known selection constraints; legacy or missing metadata returns
`PAYMASTER_CLIENT_SELECTION_REVIEW_REQUIRED`. Inspect and safely close unsigned
work before creating a new request.

Recovery approval uses its own `recovery_authorization_commitment` and exact
recovery terms. A payment commitment cannot authorize self-recovery, and a
recovery confirmation cannot be substituted for recipient-payment evidence.
An explicit recovery retry may set `retry_transport` for one connection
attempt. Polling keeps the same request and omits that option. After an unsigned
draft expires, a fresh draft uses its own capacity session and approval while
keeping the original payment and inputs bound. Existing recovery records can
still use their original capacity session. Both peers need to support the new
binding to negotiate a fresh draft.
Qt's **Choose another Paymaster** draft binds the new request to the exact
wallet return outpoints of the confirmed recovery and excludes the original
provider. The replacement cannot settle on a branch that omits its return.

## Status and recovery

| RPC | Contract |
|---|---|
| `getpaymasterclientinfo` | Local capability/readiness snapshot; no provider traffic, finance reconciliation, reservation, signature or index wait. |
| `getpaymasteroffers` | Local directory preview; no reservation, authorization or availability guarantee. |
| `getdigidollarsendsession {"request_id":"..."}` | Read the existing order; `session_id` can also identify it. |
| `listdigidollarsendsessions` | Bounded pages; follow the cursor, use `active_only=false` for completed history. A failed session view rejects the whole page; no partial successful list is returned. |
| `resolvepaymastersession` | Follow `allowed_actions`. `refresh` can persist received evidence and retire an expired unsigned recovery preparation using the same guards as tip maintenance. The original signed inputs stay reserved. Other actions can mutate, communicate or sign. |

The list limit bounds scanned database rows, including provider and filtered
terminal records, with an additional byte budget. A page can be empty and still
contain `next_cursor`; continue until that cursor is absent. List summaries expose
only `refresh`. Read the selected order's detailed status for current mutation
capabilities. Reused historical inputs can conservatively keep a failed summary
visible until detailed inspection proves safe closure. Qt follows these pages
before allowing a new transfer and reads the selected session separately.

High-level send/session responses include `status`, `final`,
`payment_confirmed` and, when available, `payment_view` and
`observation_available`. `final=true` alone
is not successful recipient payment: cancellation/recovery can also be final.
`outcome` is Core's single classification for frontends: `paid` (validated,
locally confirmed recipient payment of a settled session), `recovered`,
`canceled`, `attention` (failed or conflicted), `pending` or `unknown`. Qt
shows it instead of deriving its own. `recovery_suggested_at` is the time from
which a return to the wallet may be offered (`0`: at once); the session's
allowed actions still decide what may run. Interactive send, retry and recovery
reach the same Core timeout at 120 seconds of active work. A history refresh
pauses the unsigned preparation clock. Observation can continue after timeout.
Require local confirmation of the intended payment. Low-level quote/PSBT/submit
responses need not use this envelope; consult same-build RPC help.

`retry_transport=true` explicitly retries transport while preserving order,
commitment, inputs and deadlines. It is accepted by Paymaster send/quote and
supported recovery actions, rejected in own-DGB mode. It grants no new signing
authority and does not extend signed deadlines.

Provider fallback requires an unsigned, unpinned `user_first` order with a
remaining attempt inside its 24-hour retry window. Core checks these limits
before closing the current attempt. A pinned offer can still be retried
exactly or abandoned while unsigned. Signed work retains the original inputs.
Retained acceptance markers on rejected or expired unsigned attempts remain
audit history. Core checks independent authorization/recovery evidence and fee
release before excluding that attempt from live payment authority.

Core offers `abandon_unsigned` to cancel preparation or a payment whose
signature is still private to the wallet (`CLIENT_SIGNATURE_LOCAL`). It discards
a private signature and releases the client inputs and fee reservation in one
database transaction. Provider reservations may remain until expiry. Core records
possible exposure before handing the signed PSBT to direct transport or exporting
it through `walletprocesspaymasterpsbt`. Status reads and coordinated retries
withhold the private signature. Once exposure is possible, including a failed
queue insertion after the durable write or a legacy signed session, use the
same-input recovery flow. Independent authorization, result and recovery records
are checked before release. Missing or unreadable evidence of safety keeps the
inputs protected. Qt waits for durable read-back before closing the order.

`resolvepaymastersession` returns `unsigned_closed: true` only when Core has
proven that a `FAILED` session released no payment authority. Every remaining
attempt is unsigned, and no artifact, recovery, provider result, pending phase,
transaction or live reservation remains. The wallet's indexed authorization,
commit, result and recovery records are rechecked as well. Contradicting
evidence sets `requires_attention` instead. Close an order and offer a new
transfer only on this value; never infer it from `FAILED`, an empty
`allowed_actions` list or other display fields. Session list summaries omit
the field. The action envelope also reports `authorization_may_exist`.
Live holds and restore uncertainty can set this flag. A false value alone
does not authorize a retry. If a new session reserves an old input, the bounded list can
still flag the earlier session for review. Refresh that session by ID to
check closure. This read leaves the new owner's reservation intact.

After `restorewallet`, a backup can predate a signature the user gave later.
A new order requires a wallet clock strictly later than the recorded restore
second. On `PAYMASTER_CLIENT_RESTORE_CLOCK_NOT_ADVANCED`, retry the same
request ID once the clock advances. No new session or input hold was made.
An existing client session created at or before restore and still open then, or
closed afterwards, reports `authorization_may_exist: true` and never
`unsigned_closed`; a closed one also sets `requires_attention`. Sessions
already closed in the backup and sessions created after the restore keep the
normal rules. A restored record of a private signature cannot prove that the
original wallet kept it private. Recover using the same inputs to defeat any
later signature. Check transaction history before paying the same recipient
again. Copying wallet files by hand does not record a restore.

## Capability and readiness query

`supported` describes binary support. `ready` and `readiness_errors` describe
local prerequisites: feature enablement, unpruned storage, history/index
readiness, activation, transport, keys/unlock and client policy. They do not
promise funds, provider capacity or additional Tor prerequisites. A changing
tip can produce temporary not-ready snapshots. Locked wallets can perform
only unsigned steps that do not need input-control proofs.

Public offer discovery excludes merchant vouchers. New legacy restricted policies, descriptors,
requests and first authorization fail with
`PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED`. Legacy records remain readable
for already accepted transfers/recovery.

## Offer selection and presentation

`getpaymasteroffers(amount_cents, options)` considers requested and wallet fee
limits, remaining rolling-day budget and privacy. High privacy excludes
non-Tor endpoints and requires the supported onion isolation/one-attempt path,
without silent clearnet or V1 downgrade. `include_fee_rejected=true` returns otherwise matching
fee-rejected entries with `eligible=false`, `fee_limit_reason` (`percentage`
or `absolute_or_daily`), `maximum_service_fee_bps` and
`available_service_fee_cents`. An unconfigured legacy percentage limit is -1.
This diagnostic does not bypass amount, privacy or announcement-validity checks.
Offer listing, automatic selection, safety status and new fee reservations share
one wallet-locked budget observation. Open reservations remain liabilities beyond
one day; spent fees use the ledger's monotonic accounting clock. If a lowered
daily limit is below existing exposure, even a new zero-fee offer is ineligible.
Exactly at the limit, zero-fee admission remains possible. Exact historical
reservation replay has its own idempotency checks and creates no new allowance.

`preferred_provider_id` and `preferred_offer_id` bind a public offer as a pair.
An unavailable selection fails with `PAYMASTER_SELECTED_OFFER_UNAVAILABLE`;
it is not silently replaced by different terms. Preparation/signing recheck
current policy and capacity. Version-2 replay metadata retains the pair, including
an explicit unconstrained selection when both fields are absent. Repeated or
concurrent calls cannot omit or change a saved pair; expiry and restart do not
authorize a different provider or offer. Existing signed retries retain their
original artifact.

`recommendation_deprioritized` reflects wallet-local failure without known
success; eligible alternatives rank ahead, and cooldowns still apply. Local
confirmed success updates reliability idempotently. Announcements/rankings
do not establish current capacity.

The send form pauses offer checks while DD balance is unknown or below the
entered amount. Unknown is not zero. Actual fee affordability is separate:
the entire maximum fee ceiling need not be held for a cheaper offer. Excluded
cards show their reason; counts, warnings and send eligibility must agree.
Own-DGB and automatic fallback retain their respective funding semantics.
For DGB fee funding the form uses Core's cached available balance, excluding
protected Paymaster reserves and manual locks. Unknown DGB availability pauses
new Own-DGB/AUTO preparation without discarding the selected offer; a known zero
keeps the exact Paymaster provider/offer binding. Availability-only changes update
the fee summary and Send eligibility. Existing signed orders retain their terms.
A positive cached DGB balance does not prove fee sufficiency: AUTO also retains
the chosen fallback pair while Core checks the exact fee inputs.

Recommendation identifies the cheapest eligible offer within selection policy,
subject to local reliability handling. The countdown is announcement expiry,
not reserved capacity: displayed offers can become unavailable earlier. Exact
provider and fee are confirmed before authorization. Recipient/amount survive
safe unsigned cancellation.

Recovery `expired` records persisted unsigned cleanup, which can lag the clock.
`expires_at` is the authorization deadline; `deadline_elapsed` observes that
deadline at RPC encoding time. Adapters must also check their current clock.
An elapsed unsigned deadline revokes approval/signing and retains read-only
observation of the same session. It is valid to receive `expired=false` after
the deadline. Saved `user_signed`/`final_committed` artifacts remain resumable;
`expired=true` in a signed phase is inconsistent. Older responses without
`deadline_elapsed` retain the same local-clock check.

## Structured execution failures

Wallet application failures preserve the numeric RPC code and diagnostic
`message`, and add `data.paymaster_code` plus `data.disposition`:

| Disposition | Required caller behavior |
|---|---|
| `retry_before_execution` | The operation failed before execution; retry only the permitted operation with the same intended authorization. |
| `reconcile` | Read durable state before deciding what to do. A missing reply is not evidence that nothing happened. |
| `user_decision` | Obtain an explicit choice and recheck current backend permissions. |
| `permanent` | Do not automatically repeat the operation. |

Unknown/legacy errors default to reconciliation. Never match fragments of the
human-readable message to release a request, authorize signing or retry a
mutation. `data.session_absent=true` is explicit backend evidence of absence;
it does not override an already observed persistent session. A wallet loaded
through `restorewallet` never sets it, because the backup can predate a later
request; a wallet file copied back by hand cannot be detected. A caller must
retain an ambiguous request ID until a current authoritative read resolves it.
Some legacy adapters still return only `code` and `message`; the same conservative
fallback applies.

For `listdigidollarsendsessions` and `resolvepaymastersession`, an unreadable
recovery or provider result produces wallet error `-4` with disposition `reconcile`:
`PAYMASTER_RECOVERY_DATABASE_READ`, `PAYMASTER_RESULT_DATABASE_READ`, or
`PAYMASTER_UNSUPPORTED_PERSISTED_VERSION`. These errors do not assert
`session_absent=true`. A recovery index whose target is missing is a read error,
not evidence that no recovery exists. Only verified absence permits the ordinary
missing-artifact view; errors must not become `recovery: null`, `result_status: null`
or permission to retry the original payment.

After such an error, invalidate cached permitted actions while retaining the order
identity and financial evidence. A failed list refresh does not remove known
orders. Obtain a successful authoritative view before attempting another action;
the session-only `getdigidollarsendsession` response is not an action capability.
