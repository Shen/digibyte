#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Compare what a chain observer can read from ordinary and Paymaster DD transfers."""

from test_framework.paymaster import (
    PaymasterFunctionalHarness,
    paymaster_node_args,
    wait_for_paymaster_idle,
)
from test_framework.script import CScript, CScriptNum, OP_RETURN
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import assert_equal


class PaymasterPrivacyTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [paymaster_node_args(provider_node=0), paymaster_node_args()]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)
        parser.add_argument("--sponsored", action="store_true")

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def mine_and_observe(self, miner, txid):
        self.sync_mempools()
        block, = self.generatetoaddress(self.nodes[0], 1, miner.getnewaddress())
        tx = self.nodes[1].getrawtransaction(txid, 2, block)
        marker, tag, transfer, *amounts = CScript(bytes.fromhex(tx["vout"][-1]["scriptPubKey"]["hex"]))
        assert_equal((marker, tag, transfer), (OP_RETURN, b"DD", b"\x02"))
        cents = [CScriptNum.decode(bytes([len(amount)]) + amount) for amount in amounts]
        assert all(output["value"] == 0 for output in tx["vout"][:len(cents)])
        assert all(output["value"] > 0 for output in tx["vout"][len(cents):-1])
        assert tx["fee"] > 0
        assert all(input_tx["txinwitness"] for input_tx in tx["vin"])
        return tx, cents

    def run_test(self):
        model = "sponsored" if self.options.sponsored else "user_paid"
        harness = PaymasterFunctionalHarness(self)
        harness.fund_and_configure(funding_models=[model])
        provider, client = harness.provider, harness.client
        provider_node, client_node = self.nodes
        client_node.createwallet("merchant", descriptors=True)
        merchant = client_node.get_wallet_rpc("merchant")

        provider.mintdigidollar(4000, 0)
        provider.sendtoaddress(client.getnewaddress(address_type="bech32m"), 10)
        self.generatetoaddress(provider_node, 1, provider.getnewaddress())
        harness.fund_client_dd(3000)
        ordinary_recipient = merchant.getdigidollaraddress()
        ordinary = client.senddigidollar(ordinary_recipient, 500, "", 0, None, "cents", {"fee_mode": "dgb"})
        ordinary_tx, ordinary_cents = self.mine_and_observe(provider, ordinary["txid"])
        assert_equal(ordinary_cents, [500, 2500])
        assert_equal(merchant.getdigidollarbalance()["total"], 500)

        # Identify the provider's operational outpoints with wallet knowledge.
        # The public transaction provides outpoints but no wallet ownership labels.
        pool = {(slot["txid"], slot["vout"]): slot["dd_cents"]
                for slot in provider.getpaymasterpoolinfo()["pool"] if slot["purpose"] == "operational"}
        assert pool
        assert_equal(provider.startpaymaster()["running"], True)
        self.wait_until(lambda: bool(client.getpaymasteroffers(500)))
        offer, = client.getpaymasteroffers(500)
        assert_equal(offer["funding_model"], model)
        service_fee = offer["service_fee_cents"]
        assert_equal(service_fee == 0, self.options.sponsored)

        request = "550e8400-e29b-41d4-a716-446655440070"
        recipient = merchant.getdigidollaraddress()
        options, _, send = harness.wait_for_quote(request, recipient, 500)
        assert_equal(provider_node.getrawmempool(), [])
        assert_equal(merchant.getdigidollarbalance()["total"], 500)
        options["authorization_commitment"] = send()["authorization_commitment"]

        result = {}

        def finish():
            assert_equal(send()["authorization_accepted"], True)
            response = wait_for_paymaster_idle(self, provider.processpaymastersubmits)
            if not response["processed"]:
                return False
            result.update(response)
            return True

        self.wait_until(finish)
        assert_equal(result["queued"], True)
        self.wait_until(lambda: send().get("txid") == result["txid"])
        paid_tx, paid_cents = self.mine_and_observe(provider, result["txid"])
        self.wait_until(lambda: send()["payment_confirmed"])
        assert_equal(merchant.getdigidollarbalance()["total"], 1000)
        assert_equal(client.getdigidollarbalance()["total"], 2000 - service_fee)
        assert_equal(paid_tx["digidollar"], ordinary_tx["digidollar"])
        ordinary_inputs = {(txin["txid"], txin["vout"]) for txin in ordinary_tx["vin"]}
        paid_inputs = {(txin["txid"], txin["vout"]) for txin in paid_tx["vin"]}
        assert_equal(ordinary_inputs & pool.keys(), set())
        assert_equal(len(paid_inputs & pool.keys()), 1 if self.options.sponsored else 2)
        assert_equal(len(paid_inputs - pool.keys()), 1)
        expected_cents = [500, 2000 - service_fee]
        if not self.options.sponsored:
            carrier, = [pool[outpoint] for outpoint in paid_inputs & pool.keys() if pool[outpoint]]
            expected_cents.append(carrier + service_fee)
        assert_equal(paid_cents, expected_cents)
        assert request.encode("ascii").hex() not in paid_tx["hex"]


if __name__ == "__main__":
    PaymasterPrivacyTest().main()
