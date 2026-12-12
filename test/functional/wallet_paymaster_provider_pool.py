#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Check sponsor change and slot retirement across fee-policy changes."""

from decimal import Decimal

from test_framework.paymaster import (
    PaymasterFunctionalHarness,
    confirm_pool_preparation,
    default_liquidity_policy,
    default_provider_policy,
    paymaster_node_args,
    provider_safety_policy,
    wait_for_paymaster_idle,
)
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class PaymasterProviderPoolTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [paymaster_node_args(provider_node=0), paymaster_node_args()]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def confirm(self):
        self.generatetoaddress(self.nodes[0], 1, self.harness.provider.getnewaddress())
        self.sync_blocks()
        for node in self.nodes:
            node.syncwithvalidationinterfacequeue()

    def call_provider(self, method, *args):
        return wait_for_paymaster_idle(self, lambda: method(*args))

    def sponsor_payment(self, request_id, change_satoshis):
        harness = self.harness
        provider = harness.provider
        assert_equal(self.call_provider(provider.startpaymaster)["running"], True)
        balance = harness.client.getdigidollarbalance()["total"]
        received = provider.getdigidollarbalance()["total"]
        options, _, send = harness.wait_for_quote(request_id, provider.getdigidollaraddress(), 100)
        signed = harness.authorize_quote(options, send)
        self.wait_until(lambda: send().get("queued", False))
        committed = self.call_provider(provider.submitpaymasterdigidollar, signed["psbt"])
        assert_equal(committed["broadcast"], True)
        txid = committed["txid"]
        harness.deliver_committed_result(request_id, txid)
        self.confirm()
        assert_equal(harness.client.getdigidollarbalance()["total"], balance - 100)
        assert_equal(provider.getdigidollarbalance()["total"], received + 100)
        raw = self.nodes[0].getrawtransaction(txid, True)
        change, = [out for out in raw["vout"] if out["value"] > 0]
        assert_equal(change["value"] * 100_000_000, change_satoshis)
        self.call_provider(provider.getpaymasterinfo)
        self.call_provider(provider.stoppaymaster, {"persistent": True, "pause_setup": True})
        return {"txid": txid, "vout": change["n"]}

    def prepare(self):
        provider = self.harness.provider
        plan = self.call_provider(provider.preparepaymasterpool, self.target)
        assert_equal(plan["missing_operational_dgb_slots"], 1)
        execute = dict(self.target, execute=True, plan_id=plan["plan_id"])
        result = self.call_provider(provider.preparepaymasterpool, execute)
        confirm_pool_preparation(self, self.nodes[0], provider, execute, result)

    def run_test(self):
        self.harness = PaymasterFunctionalHarness(self)
        provider, _ = self.harness.create_wallets()
        self.harness.fund_and_configure(funding_models=["sponsored"])
        safety = provider_safety_policy(["sponsored"])
        safety["public_sponsored"]["maximum_network_fee_per_transaction_satoshis"] = 10_000_000
        self.call_provider(provider.setpaymastersafetypolicy, safety)
        liquidity = dict(default_liquidity_policy(carriers=False),
                         automatic_replenishment=False, paid_maintenance_approved=False)
        self.call_provider(provider.setpaymasterliquiditypolicy, liquidity)
        provider.mintdigidollar(800, 0)
        self.confirm()
        self.harness.fund_client_dd(500)
        lower = dict(default_provider_policy(["sponsored"]), maximum_network_fee_dgb_satoshis=10_000_000)
        self.target = {"admission_dgb_slots": 3, "operational_dgb_slots": 1, "maximum_fee_satoshis": 20_000_000}

        self.log.info("Release at a lower cap must leave ordinary DGB change spendable after restart")
        ordinary = self.sponsor_payment("550e8400-e29b-41d4-a716-446655440401", 10_000_000)
        self.call_provider(provider.setpaymasterpolicy, lower)
        plan = self.call_provider(provider.releasepaymastercapital)
        assert_equal(plan["pool_entries"], 3)
        receipt = self.call_provider(provider.releasepaymastercapital, {"execute": True, "plan_id": plan["plan_id"]})
        assert_equal(receipt, dict(plan, executed=True))
        released = provider.getbalance()
        self.restart_node(0)
        self.restart_node(1)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        for node in self.nodes:
            node.setmockoracleprice(500_000)
            self.wait_until(lambda node=node: node.getindexinfo()["txindex"]["synced"])
            node.syncwithvalidationinterfacequeue()
        provider = self.harness.provider = self.nodes[0].get_wallet_rpc("provider")
        self.harness.client = self.nodes[1].get_wallet_rpc("client")
        assert_equal(provider.getpaymasterinfo()["running"], False)
        assert_equal(self.call_provider(provider.releasepaymastercapital)["pool_entries"], 0)
        assert_equal(provider.getbalance(), released)
        assert all(entry["state"] in ("spent", "released") for entry in provider.getpaymasterpoolinfo()["pool"])
        raw = provider.createrawtransaction([ordinary], {provider.getnewaddress(): Decimal("0.1")})
        funded = provider.fundrawtransaction(raw, {"add_inputs": False, "subtractFeeFromOutputs": [0]})
        signed = provider.signrawtransactionwithwallet(funded["hex"])
        assert_equal(signed["complete"], True)
        self.nodes[0].sendrawtransaction(signed["hex"])
        self.confirm()

        self.log.info("Retire the larger unusable successor and retain the exact-fee slot")
        higher = dict(lower, maximum_network_fee_dgb_satoshis=20_000_001)
        self.call_provider(provider.setpaymasterpolicy, higher)
        self.call_provider(provider.setpaymasterenabled, True)
        self.prepare()
        self.call_provider(provider.setpaymasterpolicy, lower)
        excess = self.sponsor_payment("550e8400-e29b-41d4-a716-446655440402", 10_000_001)
        self.call_provider(provider.setpaymasterenabled, True)
        self.prepare()
        pool = provider.getpaymasterpoolinfo()
        assert_equal(pool["complete_operational_slots"], 1)
        ready, = [entry for entry in pool["pool"] if entry["purpose"] == "operational" and
                  entry["state"] == "available" and entry["dgb_satoshis"] == 10_000_000]
        retained = {"txid": ready["txid"], "vout": ready["vout"]}
        target = dict(self.target, dgb_only=True)
        plan = self.call_provider(provider.rebalancepaymasterpool, target)
        assert_equal(plan["retired_dgb_satoshis"], 10_000_001)
        execute = dict(target, execute=True, plan_id=plan["plan_id"])
        assert provider.lockunspent(False, [retained])
        assert_raises_rpc_error(-8, "PAYMASTER_POOL_PLAN_CHANGED", self.call_provider,
                                provider.rebalancepaymasterpool, execute)
        assert provider.lockunspent(True, [retained])
        assert_equal(self.nodes[0].getrawmempool(), [])
        result = self.call_provider(provider.rebalancepaymasterpool, execute)
        assert_equal(result["executed"], True)
        transaction = self.nodes[0].getrawtransaction(result["dgb_txid"], True)
        assert_equal([{"txid": txin["txid"], "vout": txin["vout"]} for txin in transaction["vin"]], [excess])
        assert_equal(sum(out["value"] for out in transaction["vout"]) * 100_000_000,
                     10_000_001 - result["network_fee_satoshis"])
        self.confirm()
        assert_equal(provider.getpaymasterpoolinfo()["complete_operational_slots"], 1)
        assert_equal(self.call_provider(provider.preparepaymasterpool, self.target)["missing_operational_dgb_slots"], 0)
        assert_equal(self.call_provider(provider.rebalancepaymasterpool, target)["retired_dgb_satoshis"], 0)
        assert_equal(provider.getpaymastersafetystatus()["public_sponsored"]["spent_network_fee_last_day_satoshis"],
                     20_000_000)


if __name__ == "__main__":
    PaymasterProviderPoolTest().main()
