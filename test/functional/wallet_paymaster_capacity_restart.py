#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Resume a fresh request after restore and restart with a live capacity proof."""

import time
from pathlib import Path

from test_framework.paymaster import PaymasterFunctionalHarness, paymaster_node_args, wait_for_paymaster_idle
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class PaymasterCapacityRestartTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [paymaster_node_args(provider_node=0), paymaster_node_args()]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)
        parser.add_argument("--user-first", action="store_true")

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def run_test(self):
        harness = PaymasterFunctionalHarness(self)
        harness.fund_and_configure(carrier_cents=1000)
        harness.fund_client_dd(300)
        provider = harness.provider
        provider.startpaymaster()
        order = "user_first" if self.options.user_first else "provider_first"
        recipient = provider.getdigidollaraddress()
        self.wait_until(lambda: bool(harness.client.getpaymasteroffers(100, {"signing_order": order})))
        backup = str(Path(self.options.tmpdir) / "client.sqlite")
        harness.client.backupwallet(backup)
        harness.client_node.unloadwallet(harness.client_wallet_name)
        restored_at = int(time.time()) + 5
        for node in self.nodes:
            node.setmocktime(restored_at)
        harness.client_node.restorewallet("restored", backup)
        client = harness.client_node.get_wallet_rpc("restored")
        options = {
            "fee_mode": "paymaster",
            "request_id": "550e8400-e29b-41d4-a716-446655447001",
            "maximum_paymaster_fee_cents": 5,
            "signing_order": order,
        }

        def send():
            return client.senddigidollar(recipient, 100, options=options)

        safety = client.getpaymasterclientsafetystatus()
        assert_raises_rpc_error(-4, "PAYMASTER_CLIENT_RESTORE_CLOCK_NOT_ADVANCED", send)
        assert_equal(client.listdigidollarsendsessions({"active_only": False})["count"], 0)
        assert_equal(client.getpaymasterclientsafetystatus(), safety)
        assert_equal(provider.listpaymasterreservations(), [])
        for node in self.nodes:
            node.setmocktime(restored_at + 1)

        def reserve():
            assert_equal(send()["request_id"], options["request_id"])
            return wait_for_paymaster_idle(self, provider.processpaymasterrequests).get("message_type") == "capacity"

        self.wait_until(reserve)
        held = provider.listpaymasterreservations()
        assert held
        wait_for_paymaster_idle(self, provider.stoppaymaster)
        assert_equal(wait_for_paymaster_idle(self, provider.startpaymaster)["service_state"], "manual")
        assert_equal(provider.listpaymasterreservations(), held)
        for node in self.nodes:
            node.setmocktime(restored_at + 180)
        self.generatetoaddress(harness.provider_node, 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: not provider.listpaymasterreservations())
        wait_for_paymaster_idle(self, provider.stoppaymaster)
        assert_equal(wait_for_paymaster_idle(self, provider.startpaymaster)["service_state"], "manual")
        # The provider released its capacity independently. The client still
        # owns an unsigned request and may close it even after wallet reload.
        harness.client_node.unloadwallet("restored")
        harness.client_node.loadwallet("restored")
        client = harness.client_node.get_wallet_rpc("restored")
        lookup = {"request_id": options["request_id"]}
        pending = client.resolvepaymastersession(lookup, "refresh")
        assert "abandon_unsigned" in pending["allowed_actions"], pending
        assert pending["session"]["reserved_user_inputs"]
        assert_equal(client.getdigidollarbalance()["total"], 0)
        closed = client.resolvepaymastersession(lookup, "abandon_unsigned")
        assert_equal(closed["unsigned_closed"], True)
        assert_equal(closed["authorization_may_exist"], False)
        assert_equal(client.getdigidollarbalance()["total"], 300)
        assert_equal(client.getpaymasterclientsafetystatus(), safety)


if __name__ == "__main__":
    PaymasterCapacityRestartTest().main()
