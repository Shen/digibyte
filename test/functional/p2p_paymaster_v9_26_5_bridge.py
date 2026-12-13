#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Reference defaults to v9.26.5; --reference-release=v9.26.6rc2 adds RC2.

Test an official non-Paymaster bridge between current Paymaster peers.

The initial topology is current provider <-> official reference <-> current
client, with no direct current-current connection. Ordinary DGB and DigiDollar
transactions must relay through and be mined by the old node, while Paymaster
gossip must stop there and the client must fail closed. Adding a direct link
between current nodes must restore discovery and deterministic provider
selection without changing the old node.
"""

from io import BytesIO
from pathlib import Path

from test_framework.paymaster import (
    PaymasterFunctionalHarness,
    confirm_pool_preparation,
    default_liquidity_policy,
    default_provider_policy,
    paymaster_node_args,
    provider_safety_policy,
)
from test_framework.paymaster_reference import (
    add_reference_options,
    assert_reference,
    assert_reference_rules,
    configure_reference,
    locate_reference,
)
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import (
    assert_equal,
    assert_raises_rpc_error,
)


ORACLE_PRICE_MICRO_USD = 500_000
OLD_NODE_ARGS = [
    "-capturemessages=1",
    "-digidollar=1",
    "-txindex=1",
    "-dandelion=0",
    "-fallbackfee=0.1",
    "-v2transport=1",
]


def captured_message_types(chain_path, direction):
    """Return message command names captured across every peer connection."""
    commands = []
    for capture_file in Path(chain_path, "message_capture").glob(
            f"*/msgs_{direction}.dat"):
        with capture_file.open("rb") as stream:
            while header := stream.read(24):
                assert len(header) == 24
                encoded = BytesIO(header)
                encoded.read(8)  # timestamp
                commands.append(
                    encoded.read(12).rstrip(b"\x00").decode("ascii"))
                payload_size = int.from_bytes(encoded.read(4), "little")
                assert len(stream.read(payload_size)) == payload_size
    return commands


class PaymasterV9BridgeTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.setup_clean_chain = True
        self.extra_args = [
            paymaster_node_args(provider_node=0),
            OLD_NODE_ARGS.copy(),
            paymaster_node_args(),
        ]
        self.wallet_names = []

        configure_reference(self)
        self.v9_binary = None

    def add_options(self, parser):
        add_reference_options(parser)
        self.add_wallet_options(parser, legacy=False)

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()
        self.v9_binary = locate_reference(self)

    def setup_nodes(self):
        assert self.v9_binary is not None
        self.add_nodes(
            self.num_nodes,
            extra_args=self.extra_args,
            binary=[
                self.options.digibyted,
                self.v9_binary,
                self.options.digibyted,
            ],
            binary_cli=[self.options.digibytecli] * self.num_nodes,
            versions=[None, 260000, None],
        )
        self.start_nodes()

    def run_test(self):
        provider_node, old_node, client_node = self.nodes
        assert_reference(self, old_node)

        self.log.info("Create wallets on the current endpoints and old bridge")
        provider_node.createwallet(
            wallet_name="bridge-provider", descriptors=True,
            load_on_startup=True)
        old_node.createwallet(
            wallet_name="bridge-v9-miner", descriptors=True,
            load_on_startup=True)
        client_node.createwallet(
            wallet_name="bridge-relay-wallet", descriptors=True,
            load_on_startup=True)
        client_node.createwallet(
            wallet_name="bridge-paymaster-client", descriptors=True,
            load_on_startup=True)
        client_node.createwallet(
            wallet_name="bridge-recipient", descriptors=True,
            load_on_startup=True)

        provider = provider_node.get_wallet_rpc("bridge-provider")
        old_miner = old_node.get_wallet_rpc("bridge-v9-miner")
        relay_wallet = client_node.get_wallet_rpc("bridge-relay-wallet")
        client = client_node.get_wallet_rpc("bridge-paymaster-client")
        recipient = client_node.get_wallet_rpc("bridge-recipient")
        provider_cli = provider_node.cli("-rpcwallet=bridge-provider")

        self.log.info(f"Relay and confirm ordinary DGB through {self.options.reference_release}")
        self.generatetoaddress(
            provider_node, 110,
            provider.getnewaddress(address_type="bech32m"))
        dgb_txid = provider.sendtoaddress(relay_wallet.getnewaddress(), 5)
        self.sync_mempools()
        assert dgb_txid in old_node.getrawmempool()
        assert_equal(
            old_node.getrawtransaction(dgb_txid),
            provider_node.getrawtransaction(dgb_txid))
        dgb_block = self.generatetoaddress(
            old_node, 1, old_miner.getnewaddress())[0]
        assert dgb_txid in old_node.getblock(dgb_block)["tx"]
        assert_equal(relay_wallet.getbalance(), 5)

        self.log.info(f"Relay minting and an ordinary DD transfer through {self.options.reference_release}")
        for node in self.nodes:
            node.setmockoracleprice(ORACLE_PRICE_MICRO_USD)
        mint = provider.mintdigidollar(5_000, 0)
        self.sync_mempools()
        assert mint["txid"] in old_node.getrawmempool()
        mint_block = self.generatetoaddress(
            old_node, 1, old_miner.getnewaddress())[0]
        assert mint["txid"] in old_node.getblock(mint_block)["tx"]

        dd_transfer = provider.senddigidollar(
            client.getdigidollaraddress(), 1_500)
        dd_txid = dd_transfer["txid"]
        self.sync_mempools()
        assert dd_txid in old_node.getrawmempool()
        assert_equal(
            old_node.getrawtransaction(dd_txid),
            client_node.getrawtransaction(dd_txid))
        dd_block = self.generatetoaddress(
            old_node, 1, old_miner.getnewaddress())[0]
        assert dd_txid in old_node.getblock(dd_block)["tx"]
        assert_equal(client.getdigidollarbalance()["total"], 1_500)
        assert_equal(client.getbalance(), 0)

        self.log.info("Configure and announce the current provider")
        identity = provider.createpaymasteridentity("Provider behind v9 bridge")
        provider_cli.setpaymasterpolicy(default_provider_policy())
        provider_cli.setpaymastersafetypolicy(
            provider_safety_policy(["user_paid"]))
        provider_cli.setpaymasterenabled(True)
        provider.setpaymasterruntimesettings({
            "operation_mode": "manual",
            "autostart": False,
        })
        pool_targets = {
            "admission_dgb_slots": 3,
            "operational_dgb_slots": 1,
            "admission_carrier_slots": 3,
            "operational_carrier_slots": 1,
        }
        pool_preview = provider_cli.preparepaymasterpool(pool_targets)
        pool_targets["execute"] = True
        pool_targets["plan_id"] = pool_preview["plan_id"]
        prepared = provider_cli.preparepaymasterpool(pool_targets)
        assert_equal(prepared["executed"], True)
        confirm_pool_preparation(self, provider_node, provider_cli, pool_targets, prepared)
        provider.setpaymasterliquiditypolicy(
            default_liquidity_policy(carriers=True))
        client.setpaymasterclientsafetypolicy({
            "maximum_service_fee_per_transaction_cents": 100,
            "maximum_service_fee_per_day_cents": 10_000,
        })
        started = provider.startpaymaster()
        assert_equal(started["ready"], True)
        provider_id = identity["provider_id"]
        assert provider_id in {
            entry["provider_id"] for entry in provider_node.listpaymasters()
        }

        self.log.info("The old bridge neither receives nor relays Paymaster gossip")
        # Announcements go only to peers that negotiated SENDPMASTERS, so the
        # provider spends no gossip bandwidth on the old bridge. v9.26.5 does
        # not expose unknown commands through getpeerinfo.bytesrecv_per_msg;
        # its raw message capture covers both directions. The provider relays
        # queued announcements before it sends this ping, so a completed round
        # trip orders the check after any announcement it could have sent.
        provider_node.ping()
        self.wait_until(lambda: all(
            "pingwait" not in peer for peer in provider_node.getpeerinfo()))
        for direction in ("recv", "sent"):
            assert "pmannounce" not in captured_message_types(
                old_node.chain_path, direction)
        assert provider_id not in {
            entry["provider_id"] for entry in client_node.listpaymasters()
        }
        assert_equal(client.getpaymasteroffers(1_000), [])

        isolated_options = {
            "fee_mode": "paymaster",
            "request_id": "550e8400-e29b-41d4-a716-446655442301",
            "maximum_paymaster_fee_cents": 100,
            "privacy": "standard",
            "selection": "lowest_total_cost",
            "maximum_provider_attempts": 1,
        }
        assert_raises_rpc_error(
            -4, "PAYMASTER_NO_ELIGIBLE_OFFER",
            client.senddigidollar,
            recipient.getdigidollaraddress(), 1_000, "", 0, None,
            "cents", isolated_options)

        self.log.info("A direct current-current link restores discovery")
        self.connect_nodes(2, 0)
        self.wait_until(lambda: provider_id in {
            entry["provider_id"] for entry in client_node.listpaymasters()
        })
        offers = [
            offer for offer in client.getpaymasteroffers(1_000)
            if offer["provider_id"] == provider_id
        ]
        assert_equal(len(offers), 1)
        assert_equal(offers[0]["fee_rate_bps"], 50)

        direct_request_id = "550e8400-e29b-41d4-a716-446655442302"
        direct_options = dict(isolated_options)
        direct_options["request_id"] = direct_request_id
        direct_recipient = recipient.getdigidollaraddress()

        def prepare_direct():
            return client.senddigidollar(
                direct_recipient, 1_000, "", 0, None, "cents", direct_options)

        pending = prepare_direct()
        assert_equal(pending["reserved_user_inputs"], [])
        self.wait_until(lambda: bool(prepare_direct()["reserved_user_inputs"]))
        pending = prepare_direct()
        assert_equal(pending["status"], "pending")
        direct_inputs = pending["reserved_user_inputs"]
        assert direct_inputs

        # A reservation alone does not bind provider terms. Obtain the
        # signed quote through the direct link, stopping before approval.
        harness = PaymasterFunctionalHarness(self, "bridge-provider", "bridge-paymaster-client")
        harness.client_node = client_node
        harness.client = client
        harness.provider = provider
        options, quote, resume = harness.wait_for_quote(direct_request_id, direct_recipient, 1_000)
        assert_equal(options, direct_options)
        assert_equal(quote["provider_id"], provider_id)
        pending = resume()
        assert_equal(pending["provider_id"], provider_id)
        assert_equal(pending["authorization_required"], True)
        assert_equal(pending["reserved_user_inputs"], direct_inputs)
        abandoned = client.resolvepaymastersession(
            {"request_id": direct_request_id}, "abandon_unsigned")
        assert_equal(abandoned["session"]["session_state"], "FAILED")
        assert_equal(
            abandoned["session"]["reserved_user_inputs"], direct_inputs)
        assert_equal(
            client.getpaymasterclientsafetystatus()["active_reservations"],
            0)

        assert_reference_rules(self)


if __name__ == "__main__":
    PaymasterV9BridgeTest().main()
