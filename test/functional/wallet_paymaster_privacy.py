#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Compare what a chain observer can read from ordinary and Paymaster DD transfers."""

import time

from test_framework.paymaster import (
    PaymasterFunctionalHarness,
    paymaster_node_args,
    wait_for_paymaster_idle,
)
from test_framework.psbt import PSBT, PSBT_IN_FINAL_SCRIPTWITNESS, PSBT_IN_TAP_KEY_SIG
from test_framework.script import CScript, CScriptNum, OP_RETURN
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class PaymasterPrivacyTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [paymaster_node_args(provider_node=0), paymaster_node_args()]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)
        parser.add_argument("--sponsored", action="store_true")
        parser.add_argument("--uncollected-result", action="store_true",
                            help="Observe a user-first payment solely through the active chain")
        parser.add_argument("--provider-first", action="store_true")
        parser.add_argument("--publish-provider-first", action="store_true")
        parser.add_argument("--dandelion-publish", action="store_true")

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def mine_and_observe(self, miner, txid, mining_node=None):
        if mining_node is None:
            self.sync_mempools()
            mining_node = self.nodes[0]
        block, = self.generatetoaddress(mining_node, 1, miner.getnewaddress())
        tx = self.nodes[1].getrawtransaction(txid, 2, block)
        marker, tag, transfer, *amounts = CScript(bytes.fromhex(tx["vout"][-1]["scriptPubKey"]["hex"]))
        assert_equal((marker, tag, transfer), (OP_RETURN, b"DD", b"\x02"))
        cents = [CScriptNum.decode(bytes([len(amount)]) + amount) for amount in amounts]
        assert all(output["value"] == 0 for output in tx["vout"][:len(cents)])
        assert all(output["value"] > 0 for output in tx["vout"][len(cents):-1])
        assert tx["fee"] > 0
        assert all(input_tx["txinwitness"] for input_tx in tx["vin"])
        return tx, cents

    def exchange_provider_first(self, provider, client, merchant, offer, request, provider_pool):
        selected = [{"txid": entry["txid"], "vout": entry["vout"]} for entry in client.listdigidollarunspent()]
        assert selected
        intent = {
            "request_id": request,
            "address": merchant.getdigidollaraddress(),
            "amount_cents": offer["payment_cents"],
            "maximum_paymaster_fee_cents": offer["service_fee_cents"],
            "signing_order": "provider_first",
            "offer_id": offer["offer_id"],
            "selected_inputs": selected,
        }
        quotation = {}

        def have_quote():
            response = client.requestpaymasterquote(offer["provider_id"], intent)
            if not response.get("authorization_commitment"):
                wait_for_paymaster_idle(self, provider.processpaymasterrequests)
                return False
            quotation.update(response)
            return True

        self.wait_until(have_quote)
        unsigned = quotation["psbt"]
        approval = quotation["authorization_commitment"]
        assert_raises_rpc_error(-4, "PAYMASTER_AUTHORIZATION_COMMITMENT_REQUIRED",
                                client.walletprocesspaymasterpsbt, unsigned)
        assert_equal(wait_for_paymaster_idle(self, provider.processpaymastersubmits)["processed"], False)
        lookup = {"request_id": request}
        before = client.resolvepaymastersession(lookup, "refresh")
        assert "resume_provider_signature" not in before["allowed_actions"]
        assert "unlock_to_publish" not in before["allowed_actions"]
        assert not client.walletprocesspaymasterpsbt(unsigned, approval).get("processed")
        waiting = client.resolvepaymastersession(lookup, "refresh")
        assert_equal(waiting["attempt"]["authorization_commitment"], approval)
        assert_equal(waiting["attempt"]["authorization_accepted"], True)
        assert "resume_provider_signature" in waiting["allowed_actions"], waiting
        assert "publish" not in waiting["allowed_actions"]
        assert "unlock_to_publish" not in waiting["allowed_actions"]
        signed = {}

        def have_provider_signature():
            response = client.walletprocesspaymasterpsbt(unsigned, approval)
            if not response.get("processed"):
                submitted = wait_for_paymaster_idle(self, provider.processpaymastersubmits)
                assert_equal(submitted.get("rejected", False), False)
                return False
            signed.update(response)
            return True

        self.wait_until(have_provider_signature)
        assert_equal(signed["authorization_accepted"], True)
        assert_equal(client.walletprocesspaymasterpsbt(unsigned, approval)["psbt"], signed["psbt"])
        original = PSBT.from_base64(unsigned)
        reply = PSBT.from_base64(signed["psbt"])
        assert_equal(original.tx.serialize_without_witness(), reply.tx.serialize_without_witness())
        provider_witnesses = 0
        for tx_in, psbt_in in zip(reply.tx.vin, reply.i):
            provider_input = (f"{tx_in.prevout.hash:064x}", tx_in.prevout.n) in provider_pool
            assert_equal(PSBT_IN_FINAL_SCRIPTWITNESS in psbt_in.map, provider_input)
            assert_equal(PSBT_IN_TAP_KEY_SIG in psbt_in.map, False)
            provider_witnesses += provider_input
        assert_equal(provider_witnesses, 1 if self.options.sponsored else 2)
        return selected, approval

    def restart_isolated_payer(self, args, broadcast):
        # RPC warmup ends before wallet postInitProcess. Its DD scan runs
        # after both generic resubmission and durable payment recovery.
        node = self.nodes[1]
        for name in node.listwallets():
            if name != "client":
                node.unloadwallet(name, False)
        with node.wait_for_debug_log([b"Wallet: DigiDollar scan complete"]):
            self.restart_node(1, args + ["-persistmempool=0", f"-walletbroadcast={broadcast}"])
        assert_equal(node.listwallets(), ["client"])
        assert_equal(node.getconnectioncount(), 0)
        return node.get_wallet_rpc("client")

    def publish_provider_first(self, provider, client, merchant, request, approval, offer):
        lookup = {"request_id": request}
        options = {"authorization_commitment": approval}
        assert_equal(provider.stoppaymaster()["running"], False)
        client_node = self.nodes[1]
        client_args = self.extra_args[1]
        if self.options.dandelion_publish:
            client_args = [arg for arg in client_args if not arg.startswith("-dandelion=")] + ["-dandelion=1"]
        if self.options.sponsored:
            self.restart_node(1, self.extra_args[1] + ["-walletbroadcast=0"])
            client = client_node.get_wallet_rpc("client")
            blocked = client.resolvepaymastersession(lookup, "refresh")
            assert "publish" not in blocked["allowed_actions"], blocked
            assert "unlock_to_publish" not in blocked["allowed_actions"]
            assert "resume_provider_signature" not in blocked["allowed_actions"]
            assert "abandon_unsigned" in blocked["allowed_actions"], blocked
            assert_raises_rpc_error(-4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
                                    client.resolvepaymastersession, lookup, "publish", options)
        if self.options.sponsored or self.options.dandelion_publish:
            self.restart_node(1, client_args)
            self.connect_nodes(1, 0)
            client = client_node.get_wallet_rpc("client")
            merchant = client_node.get_wallet_rpc("merchant")
        if self.options.publish_provider_first and not self.options.sponsored:
            # Simulate the temporary signing unlock ending after the provider reply.
            client.walletlock()
            locked = client.resolvepaymastersession(lookup, "refresh")
            assert "unlock_to_publish" in locked["allowed_actions"], locked
            assert "publish" not in locked["allowed_actions"]
            assert "resume_provider_signature" not in locked["allowed_actions"]
            assert_raises_rpc_error(-4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
                                    client.resolvepaymastersession, lookup, "publish", options)
            assert_equal(client.getwalletinfo()["unlocked_until"], 0)
            client.walletpassphrase("provider-first-test", 120)
        status = client.resolvepaymastersession(lookup, "refresh")
        assert "publish" in status["allowed_actions"], status
        assert "unlock_to_publish" not in status["allowed_actions"]
        assert "resume_provider_signature" not in status["allowed_actions"]
        assert "abandon_unsigned" in status["allowed_actions"], status
        assert_equal(self.nodes[1].getrawmempool(), [])
        assert_raises_rpc_error(-4, "PAYMASTER_AUTHORIZATION_COMMITMENT_MISMATCH",
                                client.resolvepaymastersession, lookup, "publish",
                                {"authorization_commitment": "01" * 32})
        if self.options.dandelion_publish:
            with client_node.assert_debug_log(expected_msgs=["Testing stempool acceptance"]):
                published = client.resolvepaymastersession(lookup, "publish", options)
        else:
            published = client.resolvepaymastersession(lookup, "publish", options)
        assert_equal(published["broadcast"], True)
        assert "abandon_unsigned" not in published["allowed_actions"], published
        if self.options.dandelion_publish:
            self.restart_node(1, client_args + ["-persistmempool=0"])
            self.connect_nodes(1, 0)
            client = client_node.get_wallet_rpc("client")
            merchant = client_node.get_wallet_rpc("merchant")
        else:
            # Only the payer can restore this final. A loaded recipient wallet
            # can independently resubmit the same transaction during startup.
            for enabled in (0, 1):
                client = self.restart_isolated_payer(client_args, enabled)
                assert_equal(client_node.getrawmempool(), [published["txid"]] if enabled else [])
            assert_equal(client_node.getrawtransaction(published["txid"]), published["raw_transaction"])
            client_node.loadwallet("merchant")
            merchant = client_node.get_wallet_rpc("merchant")
            self.connect_nodes(1, 0)
        retried = client.resolvepaymastersession(lookup, "publish", options)
        assert_equal(retried["raw_transaction"], published["raw_transaction"])
        assert_equal(retried["txid"], published["txid"])
        assert_raises_rpc_error(-4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
                                client.resolvepaymastersession, lookup, "abandon_unsigned")
        if self.options.dandelion_publish:
            # Clear the bounded stem embargo before mining from the client
            # node. Its mempool must have received the retained transaction.
            after_embargo = int(time.time()) + 900
            for node in self.nodes:
                node.setmocktime(after_embargo)
            self.wait_until(lambda: published["txid"] in client_node.getrawmempool())
            self.mine_and_observe(client, published["txid"], client_node)
        else:
            self.mine_and_observe(provider, published["txid"])
        self.wait_until(lambda: client.getdigidollarsendsession(lookup)["payment_confirmed"])
        assert_equal(merchant.getdigidollarbalance()["total"], 1000)
        assert_equal(client.getdigidollarbalance()["total"], 2000 - offer["service_fee_cents"])
        budget = client.getpaymasterclientsafetystatus()
        assert_equal(budget["spent_service_fee_last_day_cents"], offer["service_fee_cents"])
        assert_equal(budget["active_reservations"], 0)

    @staticmethod
    def balances(provider, client, merchant):
        return (
            provider.getbalance(),
            provider.getdigidollarbalance()["total"],
            client.getbalance(),
            client.getdigidollarbalance()["total"],
            merchant.getdigidollarbalance()["total"],
        )

    def abandon_provider_first_offline(self, provider, client, merchant, request, selected, offer, balances):
        provider_node, client_node = self.nodes
        lookup = {"request_id": request}
        funding = "public_sponsored" if self.options.sponsored else "user_paid"
        provider_hold = provider.getpaymastersafetystatus()[funding]["reserved_network_fee_satoshis"]
        assert provider_hold > 0
        assert_equal(client.getpaymasterclientsafetystatus()["reserved_service_fee_cents"], offer["service_fee_cents"])
        client_node.setnetworkactive(False)
        self.wait_until(lambda: not client_node.getpeerinfo())
        status = client.resolvepaymastersession(lookup, "refresh")
        assert "abandon_unsigned" in status["allowed_actions"], status
        assert "fallback" not in status["allowed_actions"], status
        abandoned = client.resolvepaymastersession(lookup, "abandon_unsigned")
        assert_equal(abandoned["unsigned_closed"], True)
        assert_equal(abandoned["allowed_actions"], ["refresh"])
        assert_equal(client.resolvepaymastersession(lookup, "refresh")["unsigned_closed"], True)
        budget = client.getpaymasterclientsafetystatus()
        assert_equal(budget["active_reservations"], 0)
        assert_equal(budget["reserved_service_fee_cents"], 0)
        assert_equal(budget["spent_service_fee_last_day_cents"], 0)
        assert_equal([{"txid": entry["txid"], "vout": entry["vout"]} for entry in client.listdigidollarunspent()], selected)
        assert_equal(provider.getpaymastersafetystatus()[funding]["reserved_network_fee_satoshis"], provider_hold)
        assert_equal(self.balances(provider, client, merchant), balances)
        assert_equal(balances[-1], 500)
        assert_equal(provider_node.getrawmempool(), [])
        assert_equal(client_node.getrawmempool(), [])

    def run_test(self):
        model = "sponsored" if self.options.sponsored else "user_paid"
        harness = PaymasterFunctionalHarness(self)
        harness.fund_and_configure(funding_models=[model])
        provider, client = harness.provider, harness.client
        provider_node, client_node = self.nodes
        client_node.createwallet("merchant", descriptors=True, load_on_startup=True)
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
        if self.options.provider_first or self.options.publish_provider_first or self.options.dandelion_publish:
            if self.options.publish_provider_first and not self.options.sponsored:
                client.encryptwallet("provider-first-test")
                client.walletpassphrase("provider-first-test", 120)
            balances = self.balances(provider, client, merchant)
            selected, approval = self.exchange_provider_first(provider, client, merchant, offer, request, pool)
            if self.options.publish_provider_first or self.options.dandelion_publish:
                self.publish_provider_first(provider, client, merchant, request, approval, offer)
            else:
                self.abandon_provider_first_offline(provider, client, merchant, request, selected, offer, balances)
            return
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
        if not self.options.uncollected_result:
            self.wait_until(lambda: send().get("txid") == result["txid"])
        isolated = self.options.uncollected_result and not self.options.sponsored
        if isolated:
            # The wallet sees its change via the mempool before collecting
            # any provider result. Generic startup must not relay that copy.
            self.sync_mempools()
            assert_equal(client.gettransaction(result["txid"])["confirmations"], 0)
            client = self.restart_isolated_payer(self.extra_args[1], 1)
            assert_equal(client_node.getrawmempool(), [])
            client_node.loadwallet("merchant")
            merchant = client_node.get_wallet_rpc("merchant")
            self.connect_nodes(1, 0)
        paid_tx, paid_cents = self.mine_and_observe(provider, result["txid"])
        if not self.options.uncollected_result:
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

        def payment_history():
            return [(row["category"], row["amount"]) for row in client.listdigidollartxs()
                    if row["txid"] == result["txid"]]

        # A provisional incoming change output must be replaced with just the
        # send, even when no signed provider result is ever collected.
        expected_history = [("send", -500 - service_fee)]
        self.wait_until(lambda: payment_history() == expected_history)
        if self.options.uncollected_result:
            lookup = {"request_id": request}
            assert_equal(client.getdigidollarsendsession(lookup)["provider_attempts"], 1)
            self.generatetoaddress(provider_node, 244, provider.getnewaddress())
            self.sync_blocks()
            self.wait_until(lambda: client.getdigidollarsendsession(lookup)["provider_attempts"] == 0)
            assert_equal(payment_history(), expected_history)
            client_node.unloadwallet("client")
            client_node.loadwallet("client")
            client = client_node.get_wallet_rpc("client")
            assert_equal(client.getdigidollarsendsession(lookup)["session_state"], "CONFIRMED")
            assert_equal(payment_history(), expected_history)
            assert_equal(client.getdigidollarbalance()["total"], 2000 - service_fee)
            assert_equal(merchant.getdigidollarbalance()["total"], 1000)
            assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], service_fee)


if __name__ == "__main__":
    PaymasterPrivacyTest().main()
