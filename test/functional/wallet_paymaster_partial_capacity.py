#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Exercise confirmed capacity below refill targets and at the payment budget limit."""

import time
from decimal import Decimal

from test_framework.paymaster import (
    PaymasterFunctionalHarness,
    confirm_pool_preparation,
    default_liquidity_policy,
    paymaster_node_args,
    provider_safety_policy,
)
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import assert_equal


class PaymasterPartialCapacityTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [paymaster_node_args(provider_node=0), paymaster_node_args()]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def run_test(self):
        harness = PaymasterFunctionalHarness(self)
        harness.fund_and_configure(carrier_cents=1000, operation_mode="automatic")
        provider, client = harness.provider, harness.client
        node, client_node = self.nodes
        targets = {
            "admission_dgb_slots": 3, "operational_dgb_slots": 2,
            "admission_carrier_slots": 3, "operational_carrier_slots": 2,
        }
        preview = provider.preparepaymasterpool(targets)
        targets.update(execute=True, plan_id=preview["plan_id"])
        prepared = provider.preparepaymasterpool(targets)
        confirm_pool_preparation(self, node, provider, targets, prepared)
        harness.fund_client_dd(300)

        # A confirmed input covers the slot principal, but cannot also pay
        # the ordinary transaction fee. Keep it locked for the zero-funds case.
        fee_short = harness.policy["maximum_network_fee_dgb_satoshis"] + 1
        address = provider.getnewaddress(address_type="bech32m")
        provider.sendtoaddress(address, Decimal(fee_short) / 100_000_000)
        self.generatetoaddress(node, 1, provider.getnewaddress())
        coin, = provider.listunspent(1, 9999999, [address])

        # Make ordinary funding unavailable without touching any protected
        # reserve. The two confirmed operational slots must remain usable.
        protected = {(entry["txid"], entry["vout"])
                     for entry in provider.getpaymasterpoolinfo()["pool"]}
        ordinary = [{"txid": coin["txid"], "vout": coin["vout"]}
                    for coin in provider.listunspent()
                    if coin["spendable"] and coin["amount"] > 0
                    and (coin["txid"], coin["vout"]) not in protected]
        assert ordinary
        assert_equal(provider.lockunspent(False, ordinary), True)
        policy = default_liquidity_policy()
        policy.update(target_operational_dgb=3, target_operational_carriers=2)
        provider.setpaymasterliquiditypolicy(policy)
        saved = provider.getpaymasterliquiditystatus()["policy"]
        assert_equal(provider.startpaymaster()["running"], True)

        def accepting_with_shortfall():
            info = provider.getpaymasterinfo()
            return (info["ready"] and info["service_state"] == "active"
                    and info.get("last_service_error") == "PAYMASTER_POOL_WAITING_DGB")

        self.wait_until(accepting_with_shortfall, timeout=20)
        info = provider.getpaymasterinfo()
        assert_equal(info["pool"]["complete_operational_slots"], 2)
        assert_equal(info["liquidity"]["operational_dgb"]["missing"], 1)
        assert_equal(info["liquidity"]["operational_dgb"]["pending"], 0)
        assert_equal(info["liquidity"]["refill_funding"]["available_dgb_satoshis"], 0)
        self.wait_until(lambda: bool(client.getpaymasteroffers(100)))

        def exercise_capacity(request_id, *, run_maintenance=False):
            # Expire the initial advertisement: success must come from the worker's
            # renewal, not from the announcement published by startpaymaster.
            announcements = client_node.listpaymasters()
            sequence = provider.getpaymasterinfo()["announcement_sequence"]
            expiry = max(entry["expires_at"] for entry in announcements) + 1
            for test_node in self.nodes:
                test_node.setmocktime(expiry)
            self.wait_until(lambda: provider.getpaymasterinfo()["announcement_sequence"] > sequence, timeout=20)
            self.wait_until(lambda: bool(client.getpaymasteroffers(100)), timeout=20)
            self.wait_until(accepting_with_shortfall, timeout=20)
            assert_equal(provider.getpaymasterliquiditystatus()["policy"], saved)

            # Exercise fresh capacity and the exact unsigned offer over Direct P2P.
            # No payment signature or broadcast is needed for this regression.
            options = {"fee_mode": "paymaster", "request_id": request_id,
                       "maximum_paymaster_fee_cents": 1, "privacy": "standard",
                       "selection": "lowest_total_cost", "maximum_provider_attempts": 1}
            recipient = provider.getdigidollaraddress()
            poll_at = 0
            authorization = {}
            mempool = set(node.getrawmempool())

            def send():
                return client.senddigidollar(recipient, 100, "", 0, None, "cents", options)

            if run_maintenance:
                # Pause the client after the capacity request, before accepting
                # its proof. Maintenance may persist the evidence and remove
                # the inbox copy. It must neither sign nor strand the order.
                self.log.info("Run client maintenance between capacity delivery and acceptance")
                self.wait_until(lambda: send().get("queued", False), timeout=30)
                self.wait_until(lambda: provider.getpaymasterinfo()["pool"]["activity"]["capacity_requests"] == 1)
                client_node.mockscheduler(31)
                client_node.syncwithvalidationinterfacequeue()
                pending = client.getdigidollarsendsession({"request_id": request_id})
                assert_equal(pending["session_state"], "INPUTS_RESERVED")
                assert_equal(pending["authorization_required"], False)
                assert "authorization_commitment" not in pending and "psbt" not in pending
                assert_equal(pending["provider_attempts"], 1)

            def prepare():
                nonlocal poll_at, authorization
                if time.monotonic() - poll_at < 0.5:
                    return False
                poll_at = time.monotonic()
                authorization = send()
                return authorization.get("authorization_required", False)

            self.wait_until(prepare, timeout=30)
            assert_equal(authorization["authorization_accepted"], False)
            assert_equal(authorization["provider_attempts"], 1)
            assert authorization["capacity_snapshot_id"]
            client.resolvepaymastersession({"request_id": request_id}, "abandon_unsigned")
            assert_equal(set(node.getrawmempool()), mempool)
            assert_equal(provider.getpaymasterliquiditystatus()["policy"], saved)

        exercise_capacity("550e8400-e29b-41d4-a716-446655447001", run_maintenance=True)

        assert_equal(provider.lockunspent(True, [{"txid": coin["txid"], "vout": coin["vout"]}]), True)
        funding = provider.getpaymasterliquiditystatus()["refill_funding"]
        assert_equal(funding["available_dgb_satoshis"], fee_short)
        assert_equal(funding["required_dgb_satoshis"], fee_short - 1)
        exercise_capacity("550e8400-e29b-41d4-a716-446655447002")

        # Explicit stop still prevents renewal, despite the remaining capacity.
        provider.stoppaymaster()
        expiry = max(entry["expires_at"] for entry in client_node.listpaymasters()) + 1
        for test_node in self.nodes:
            test_node.setmocktime(expiry)
        self.wait_until(lambda: not client.getpaymasteroffers(100), timeout=20)
        assert_equal(provider.getpaymasterinfo()["running"], False)

        self.check_payment_at_refresh(harness)

    def check_payment_at_refresh(self, harness):
        self.log.info("Finish an admitted payment when the next advertisement cannot be renewed")
        node, client_node = self.nodes
        provider, client = harness.provider, harness.client
        client_node.createwallet("recipient", descriptors=True)
        recipient = client_node.get_wallet_rpc("recipient")
        address = recipient.getdigidollaraddress()

        # Both operational slots remain funded. One free slot meets the saved
        # refill target, but the first quote reserves the entire fee budget.
        provider.setpaymasterliquiditypolicy(default_liquidity_policy())
        safety = provider_safety_policy(harness.policy["funding_models"])
        fee = 10_000_000
        safety["user_paid"].update(maximum_network_fee_per_transaction_satoshis=fee,
                                   maximum_reserved_network_fee_satoshis=fee)
        provider.setpaymastersafetypolicy(safety)
        assert_equal(provider.startpaymaster()["running"], True)
        self.wait_until(lambda: bool(client.getpaymasteroffers(100)))
        expiry = client.getpaymasteroffers(100)[0]["expires_at"]
        sequence = provider.getpaymasterinfo()["announcement_sequence"]
        for test_node in self.nodes:
            test_node.setmocktime(expiry - 135)

        options = {"fee_mode": "paymaster", "signing_order": "user_first",
                   "request_id": "550e8400-e29b-41d4-a716-446655447003",
                   "maximum_paymaster_fee_cents": 1}

        def send():
            return client.senddigidollar(address, 100, options=options)

        self.wait_until(lambda: send().get("authorization_required", False), timeout=30)
        quote = send()
        assert_equal(quote["authorization_accepted"], False)
        assert_equal(provider.getpaymasterinfo()["pool"]["complete_operational_slots"], 1)
        assert_equal(provider.getpaymastersafetystatus()["user_paid"]["reserved_network_fee_satoshis"], fee)

        # Cross the refresh threshold while the exact quote is still valid.
        for test_node in self.nodes:
            test_node.setmocktime(expiry - 119)
        self.wait_until(lambda: provider.getpaymasterinfo().get("last_service_error")
                        == "PAYMASTER_SAFETY_LIMIT_EXHAUSTED", timeout=20)
        info = provider.getpaymasterinfo()
        assert_equal(info["service_state"], "drain_only")
        assert_equal(info["ready"], False)
        assert_equal(info["announcement_sequence"], sequence)
        assert_equal(node.getrawmempool(), [])

        options["authorization_commitment"] = quote["authorization_commitment"]
        self.wait_until(lambda: send().get("session_state") == "MEMPOOL", timeout=30)
        txid = send()["txid"]
        assert_equal(node.getrawmempool(), [txid])
        self.generatetoaddress(node, 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: client.getdigidollarsendsession({
            "request_id": options["request_id"]})["payment_confirmed"])
        assert_equal(send()["txid"], txid)
        assert_equal(recipient.getdigidollarbalance()["total"], 100)
        assert_equal(client.getdigidollarbalance()["total"], 199)
        assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], 1)
        settled = provider.getpaymastersafetystatus()["user_paid"]
        assert_equal(settled["reserved_network_fee_satoshis"], 0)
        assert_equal(settled["spent_network_fee_last_day_satoshis"], fee)
        assert_equal(settled["completed_last_day"], 1)
        self.wait_until(lambda: provider.getpaymasterinfo()["announcement_sequence"] > sequence)
        self.wait_until(lambda: provider.getpaymasterinfo()["service_state"] == "active")


if __name__ == "__main__":
    PaymasterPartialCapacityTest().main()
