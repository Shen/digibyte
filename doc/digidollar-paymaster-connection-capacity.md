# Paymaster Direct connection capacity

Source: `src/paymaster/transport.h`, `manager.*`, `src/net.*`, `src/netbase.*`.
See [node configuration](digidollar-paymaster.md) and [threat model](paymaster-threat-model.md).

## Connection ownership and limits

Direct connections use a dedicated provider listener, separate from ordinary
P2P. Direct markers on an ordinary listener are rejected. Limits are shared
across wallets in one node, not multiplied by wallet count.

| Limit | Current value |
|---|---|
| Default / maximum outbound Direct | 1 / 4 |
| Maximum provider inbound Direct | 16 |
| Inbound handshake reserve | 8 |
| Handshake / idle timeout | 30 seconds |
| Connection lifetime | 120 seconds |
| First-request deadline | 10 seconds |
| Pending admission grace | 5 seconds |
| Per-network-group inbound allowance | 4 |

Provider operation reserves the requested inbound/handshake capacity plus at
least one ordinary inbound connection and outbound allowances. With 16 inbound
Direct slots, eight handshake slots and ordinary outbound target 19, the minimum
effective connection limit is 45 for one Direct outbound, or 48 for four. File-descriptor-adjusted effective limits matter, not
only the configured number. Default `maxconnections=125` leaves ordinary P2P
capacity; do not obtain it by silently shrinking provider safety allowances.

Connection-start buckets are bounded per arrival class and per network group.
Clearnet and Onion arrivals each have a separate admission ceiling of 16
connection starts per 16 seconds. Onion forwarding has no source group, so an
Onion flood exhausts only the Onion ceiling and never the Clearnet one. The two
ceilings together can admit twice the former single global rate. Concurrent
handshake work stays bounded by the unchanged eight handshake slots. The higher
combined rate is deliberate: a connection start is cheap compared with the
handshake work that the slots bound. Halving each ceiling would keep the former
combined rate but would leave honest arrivals in a flooded class with half
their former capacity.

Each class keeps half of the handshake slots, rounded up, and may borrow free
slots from the other. Under pressure, a pending admission can be replaced after
its grace period. An arrival whose class holds fewer than its half reclaims the
oldest slot the other class borrowed. Otherwise it can replace only the oldest
pending admission of its own class. A flood through one class therefore cannot
push the other below its half. Accepted work remains protected.

Wallet queues are fair and bounded; expected replies/recovery have protected
routing quotas. Pings do not prolong useful-work idle deadlines. These controls
are not a Sybil or bandwidth-flood guarantee.

## Channel authentication

BIP324 encryption alone does not authenticate the advertised provider. With
`CAP_CHANNEL_AUTH`, the provider signature binds its identity to the local
BIP324 session, genesis and fresh nonce. Verify before disclosing capacity,
payment or recovery metadata. A relay cannot substitute another encrypted leg
while reusing the authenticated binding.

Proof requests use a separate bounded queue (eight fixed challenges), one
challenge per socket, with expiry/disconnect cleanup. Networking does not cache
wallet signing keys. Capacity proof precedes full payment-intent processing.

## Deployment and retry

Use the [Mainnet provider template](digidollar-paymaster.md#mainnet-provider-configuration)
for public deployment. The Direct port is chosen by the operator, independently
of the network's default P2P/RPC ports. The
[test-network supplement](digidollar-paymaster-test-networks.md) describes
separate Testnet26 and Regtest endpoints; only Regtest permits loopback
advertisements.

Advertise an endpoint reachable by the intended clients. Local readiness and
external reachability are different measurements. Use a separate onion service
for Direct where required; high privacy must not silently become clearnet.
A configuration preview/apply changes files, not the running listener.

Explicit `retry_transport` retries a retained request without changing financial
authority, input set or deadlines. Recovery releases the original payment lease
and uses its supported channel; expected capacity proofs are accepted on the
applicable payment/recovery paths. A transport failure does not cancel a signed
payment or imply permission to choose a new request ID.

The Direct lease attached to a published `CNode` is unchanged until that node's
destruction. Socket close finishes the queue outcome, but outstanding message
readers retain the lease and its permit until their node references are released.
This avoids unsynchronized shared-pointer replacement during message processing
and prevents early reuse of connection capacity.

## Verification

The [coverage map](digidollar-paymaster-testing.md#coverage-map) identifies
transport/admission, P2P and wallet failover/recovery tests. Public Tor, hostile
relay, prolonged load and sanitizer evidence remain separate
[release gates](digidollar-paymaster-release-gate.md#required-candidate-gates).
