# DigiDollar Paymaster

Paymaster lets a provider supply DGB network fees for a DigiDollar (DD)
transfer. The client and provider each sign their own inputs after verifying
the complete transaction. The provider can sponsor the network fee or receive
an explicitly approved DD service fee in the same transaction. DigiByte
consensus, DigiDollar activation, and wallet and chain validation remain
authoritative.

The integration branch is `integration/paymaster-v9.26.7`. Check the actual
commit and working tree before tracing behavior. The [upstream integration
checkpoint](doc/digidollar-paymaster-v9.26.7-integration.md) identifies the
official base. The [release evidence](doc/digidollar-paymaster-release-gate.md)
identifies which source and binaries have actually been tested.

## Start here

| Task | Guide |
| --- | --- |
| Send DD from the wallet | [User guide](doc/digidollar-paymaster-user.md) |
| Configure or run a provider | [Operator guide](doc/digidollar-paymaster-operator.md), [node configuration and RPC groups](doc/digidollar-paymaster.md), [pool funding and refill](doc/digidollar-paymaster-pool-setup.md) |
| Recover or retire provider capital | [Capital release](doc/paymaster-capital-release.md) |
| Integrate a payment application | [Client RPC contract](doc/digidollar-paymaster-integration.md) and `help <method>` from the same binary |
| Review or change Core | [Implementation and change ownership](doc/digidollar-paymaster-implementation.md#change-ownership-and-verification), [source map](REPO_MAP_DIGIDOLLAR.md#paymaster-network), [integration boundaries](doc/design/paymaster-integration-boundaries.md), [threat model](doc/paymaster-threat-model.md) |
| Build, reproduce or inspect logs | [Build and test runbook](doc/digidollar-paymaster-testing.md), [isolated test networks](doc/digidollar-paymaster-test-networks.md), [release evidence](doc/digidollar-paymaster-release-gate.md) |
| Review transport or user-visible changes | [Connection capacity](doc/digidollar-paymaster-connection-capacity.md), [release notes](doc/release-notes/paymaster-integration.md) |

Operational examples target Mainnet unless otherwise marked. Use a separate
Regtest data directory and disposable wallets for development and reproduction.

## Follow one payment through Core

| Question | Where to start |
| --- | --- |
| Which order is being prepared or resumed? | [`senddigidollar`](src/rpc/digidollar.cpp) parses the RPC and passes Paymaster options through the [send adapter](src/wallet/rpc/paymaster_send.cpp). [Client orchestration](src/wallet/paymasterclient.cpp) and [client order binding](src/wallet/paymasterclientview.cpp) tie the request ID, intent and attempt together. |
| What did the user authorize and what did each side sign? | [Transaction construction](src/paymaster/txbuilder.cpp), [wallet PSBT checks](src/wallet/paymasterpsbt.cpp), and `AuthorizePaymasterPSBT` / `ProcessPaymasterSubmits` in [payment processing](src/wallet/paymasterprocessing.cpp). |
| What survives a lost reply, read error or restart? | [PaymasterStore](src/wallet/paymasterstore.h), [database records](src/wallet/paymasterdb.cpp), and the [provider checkpoint](src/wallet/paymastercheckpoint.cpp). `ClientResultReceiver` is shared by payment and [alternative recovery](src/wallet/paymasterrecoveryservice.cpp). |
| Who decides when payment is complete? | [Exact finalization](src/wallet/paymasterprovider_finalization.cpp) and [wallet reconciliation](src/wallet/paymasterstore_reconciliation.cpp) validate current evidence. [RPC result projection](src/wallet/rpc/paymaster_results.cpp) exposes `outcome`, `observation_available` and `recovery_suggested_at`. [Qt](src/qt/paymastersendcontroller.cpp) uses those fields and checks the exact transaction identity. |

The [authorization lifecycle](doc/digidollar-paymaster-implementation.md#lifecycle-at-the-authorization-boundaries)
explains where approval, signatures, durable state and current observation
matter. When reviewing a retry or recovery, follow the original request ID
from the caller through persistence, then check the current evidence and the
actions Core returns.

After starting an isolated Regtest daemon and preparing a fixture order, use
the same binary, wallet and request ID to collect a read-only observation.
Replace the example data directory, wallet name and request ID.

```sh
./src/digibyte-cli -chain=regtest -datadir=/path/to/regtest-data -rpcwallet=client getpaymasterclientinfo
./src/digibyte-cli -chain=regtest -datadir=/path/to/regtest-data -rpcwallet=client \
  getdigidollarsendsession '{"request_id":"550e8400-e29b-41d4-a716-446655440001"}'
```

Read `getpaymasterclientinfo` for the network, feature and readiness context.
Read the session's current observation before drawing conclusions from a
retained result or a transaction ID.

## Evidence and AI-assisted work

Start with the repository and path instructions in your checkout, then use
the relevant row above. Ground the review in the selected commit, exact
symbols, current callers and registered tests. If the code and a written
invariant disagree, record the discrepancy and inspect the call sites and
regressions before proposing a change.

A prompt for a new developer or AI assistant can use this structure.

```text
Checkout and task base: <Git commit IDs and relevant working-tree changes>
Question: <RPC, wallet behavior, provider workflow or observed failure>
Environment: <network, binary/build, wallet role and relevant flags>
Observed and expected: <sanitized result fields, error code and log excerpt>
Trace: <map the entry point, authority, persistence, presentation and test>
Scope: <affected callers and invariants to preserve>
Deliverable: <findings or patch, exact checks run, unresolved evidence>
```

For a review, cite the source path and symbol or line at the selected commit.
Use same-build RPC help for parameters and schema, current code and tests for
behavior, and the integration boundaries for requirements. Examples and logs
give context. A request to explain or reproduce behavior does not authorize
signing, funding, changing provider policy or running commands against a live
wallet. Use synthetic values in prompts and share only relevant, sanitized log
excerpts. The [runbook](doc/digidollar-paymaster-testing.md#logs-and-reproduction)
has the diagnostic fields and artifact format.

Record what ran against the candidate, including exit status and unexecuted
gates. For shared DigiByte code, record the integration need, reused API,
ordinary callers and regression selection in the [change
record](doc/design/paymaster-change-record.json). Put actual verification
results in the release evidence. Follow the [lean documentation
rule](doc/design/paymaster-integration-boundaries.md#lean-documentation).

## Documentation history

The complete older runbook and verification chronology remain available at
the last pre-consolidation commit.

```sh
git show d037ed9cb0:doc/digidollar-paymaster-testing.md
git show d037ed9cb0:doc/digidollar-paymaster-release-gate.md
```
