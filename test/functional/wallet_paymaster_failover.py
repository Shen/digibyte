#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test sequential Paymaster fallback and one-slot client contention.

Two independent providers advertise differently priced USER_PAID offers. One
client reserves the cheap provider's only operational slot without signing.
A second client initially selects that provider, explicitly abandons only its
unsigned attempt, and completes through the standby provider with the exact
same DD input set. The test also pins the no-fallback boundary after a user
PSBT exists and proves that only one payment is committed and accounted.
The test covers a disconnect before the signature leaves the wallet and a
provider process exit after submission. Only the latter needs a confirmed
same-input recovery before paying the same recipient again.
"""

from decimal import Decimal
from urllib.parse import quote, urlencode

from test_framework.address import address_to_scriptpubkey, base58_to_byte
from test_framework.authproxy import JSONRPCException
from test_framework.key import TaggedHash
from test_framework.messages import COIN, COutPoint, CTransaction, CTxIn, CTxOut
from test_framework.paymaster import (
    confirm_pool_preparation,
    default_liquidity_policy,
    default_provider_policy,
    paymaster_node_args,
    provider_safety_policy,
    wait_for_paymaster_idle,
)
from test_framework.script import CScript, CScriptNum, OP_1, OP_RETURN
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import (
    assert_equal,
    assert_raises_rpc_error,
    p2p_port,
)


class PaymasterFailoverTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 4
        self.setup_clean_chain = True
        self.extra_args = [
            paymaster_node_args(provider_node=0),
            paymaster_node_args(provider_node=1),
            paymaster_node_args(),
            paymaster_node_args(),
        ]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)
        parser.add_argument("--exact-fee-inputs", action="store_true",
                            help="Fund a paid batch or provider switch with exact amount-plus-fee coins")
        parser.add_argument("--provider-first", action="store_true")
        parser.add_argument("--merchant-voucher-offer", action="store_true")
        parser.add_argument("--merchant-voucher-payment", action="store_true")
        parser.add_argument("--merchant-discount-payment", action="store_true")
        parser.add_argument("--merchant-invoice-form", action="store_true",
                            help="Use the same automatic invoice preparation and approval RPC as the Qt send form")
        parser.add_argument("--sponsored", action="store_true")
        parser.add_argument("--sponsored-batch", action="store_true")
        parser.add_argument("--sendmany-rpc", action="store_true")
        parser.add_argument("--external-conflict", action="store_true",
                            help="Send the competing DD output and DGB change away from the payer")
        parser.add_argument("--partial-conflict", action="store_true",
                            help="Confirm an external spend of just one of two canonical batch inputs")
        parser.add_argument("--paid-batch", action="store_true")
        parser.add_argument("--batch-signing-order", choices=("user_first", "provider_first"))
        parser.add_argument("--merchant-batch", action="store_true")
        parser.add_argument("--estimate-network-fee", action="store_true")
        parser.add_argument("--replaceable", action="store_true")
        parser.add_argument("--fee-replacement", nargs="?", const="original",
                            choices=("original", "latest", "conflict-before", "conflict-after"),
                            help="Raise the miner fee and select which transaction wins after a reorg")
        parser.add_argument("--lose-provider-response", action="store_true")

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def reconnect_block_relay(self, source, target):
        # Direct sessions on the same node are short-lived. Wait for this
        # specific ordinary peer instead of counting unrelated connections.
        self.connect_nodes(source, target, wait_for_connect=False)
        endpoint = f"127.0.0.1:{p2p_port(target)}"
        self.wait_until(lambda: any(
            peer["addr"] == endpoint and peer["version"] != 0 and
            peer["bytesrecv_per_msg"].get("pong", 0) > 0
            for peer in self.nodes[source].getpeerinfo()
        ))

    @staticmethod
    def policy(fee_rate_bps, models=None):
        policy = default_provider_policy(models)
        policy["fee_rate_bps"] = fee_rate_bps
        return policy

    def configure_provider(self, wallet, cli, display_name, fee_rate_bps,
                           operational_slots=1, sponsored=False, merchant_scope=None, estimate_network_fee=False):
        identity = wallet.createpaymasteridentity(display_name)
        sponsored = sponsored or merchant_scope == "merchant_voucher"
        models = ["sponsored"] if sponsored else ["user_paid"]
        if sponsored:
            fee_rate_bps = 0
        policy = self.policy(fee_rate_bps, models)
        if merchant_scope:
            policy["sponsorship_scope"] = merchant_scope
        if estimate_network_fee:
            policy["estimate_network_fee"] = True
        persisted = cli.setpaymasterpolicy(policy)
        assert_equal(persisted["fee_rate_bps"], fee_rate_bps)
        assert_equal(persisted["sponsorship_scope"], policy["sponsorship_scope"])
        assert_equal(persisted.get("estimate_network_fee", False), estimate_network_fee)
        cli.setpaymastersafetypolicy(provider_safety_policy(models, "restricted" if merchant_scope == "merchant_voucher" else "public"))
        assert_equal(cli.setpaymasterenabled(True)["enabled"], True)
        wallet.setpaymasterruntimesettings({
            "operation_mode": "manual",
            "autostart": False,
        })
        pool_targets = {
            # Five carrier outputs in the standby setup cost more than the default cap.
            "maximum_fee_satoshis": 30_000_000,
            "admission_dgb_slots": 3,
            "operational_dgb_slots": operational_slots,
            "admission_carrier_slots": 0 if sponsored else 3,
            "operational_carrier_slots": 0 if sponsored else operational_slots,
        }
        pool_preview = cli.preparepaymasterpool(pool_targets)
        pool_targets["execute"] = True
        pool_targets["plan_id"] = pool_preview["plan_id"]
        prepared = cli.preparepaymasterpool(pool_targets)
        assert_equal(prepared["executed"], True)
        confirm_pool_preparation(self, self.nodes[0], cli, pool_targets, prepared)
        wait_for_paymaster_idle(self, lambda: wallet.setpaymasterliquiditypolicy(
            default_liquidity_policy(carriers=not sponsored)))
        return identity

    @staticmethod
    def reserved_operational_entries(wallet):
        return [
            entry for entry in wallet.getpaymasterpoolinfo()["pool"]
            if entry["purpose"] == "operational" and
            entry["state"] == "reserved"
        ]

    def wait_for_quote(self, client, provider, recipient, request_id,
                       expected_provider_id, maximum_provider_attempts=2):
        options = {
            "fee_mode": "paymaster",
            "request_id": request_id,
            "maximum_paymaster_fee_cents": 100,
            "privacy": "standard",
            "selection": "lowest_total_cost",
            "maximum_provider_attempts": maximum_provider_attempts,
        }

        def send():
            return client.senddigidollar(
                recipient, 1_000, "", 0, None, "cents", options)

        initial = send()
        assert_equal(initial["request_id"], request_id)
        assert_equal(initial["session_state"], "CREATED")
        assert_equal(initial["provider_attempts"], 0)
        assert_equal(initial["reserved_user_inputs"], [])
        assert "provider_id" not in initial, initial
        capacity_seen = False
        quote = {}

        def quote_ready():
            nonlocal capacity_seen, quote
            candidate = send()
            if "provider_id" in candidate:
                assert_equal(candidate["provider_id"], expected_provider_id)
            response = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
            if not response["processed"]:
                return False
            assert response["queued"], response
            assert_equal(response["provider_id"], expected_provider_id)
            if response["message_type"] == "capacity":
                capacity_seen = True
                return False
            assert_equal(response["message_type"], "quote")
            assert_equal(response["request_id"], request_id)
            quote = response
            return True

        self.wait_until(quote_ready)
        assert_equal(capacity_seen, True)
        # Consume the signed quote locally before another wallet needs the
        # node's single channel. Merely producing it at the provider is not enough.
        self.wait_until(lambda: send().get("authorization_required", False))
        return options, quote, send

    def authorize(self, provider, options, send):
        prepared = {}

        def authorization_ready():
            nonlocal prepared
            prepared = send()
            if prepared.get("authorization_required", False):
                return True
            replay = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
            if replay["processed"]:
                assert_equal(replay["queued"], True)
            return False

        self.wait_until(authorization_ready)
        options["authorization_commitment"] = prepared[
            "authorization_commitment"]
        authorized = {}

        def submit_queued():
            nonlocal authorized
            authorized = send()
            assert_equal(authorized["authorization_accepted"], True)
            return authorized.get("queued", False) and "psbt" in authorized

        self.wait_until(submit_queued)
        return authorized

    def check_signed_provider_outage(self, original, alternate, client, recipient,
                                     original_id, alternate_id, mocktime):
        original_node, alternate_node, observer, client_node = self.nodes
        recipient_address = recipient.getdigidollaraddress()
        request_id = "550e8400-e29b-41d4-a716-446655442103"
        lookup = {"request_id": request_id}
        client_total = client.getdigidollarbalance()["total"]
        recipient_total = recipient.getdigidollarbalance()["total"]
        original_finance = original.getpaymasterfinancestatus({"period": "all"})
        alternate_finance = alternate.getpaymasterfinancestatus({"period": "all"})

        self.log.info("Stop the selected provider after the client durably signs")
        options, _, send = self.wait_for_quote(client, original, recipient_address, request_id, original_id)
        authorized = self.authorize(original, options, send)
        assert_equal(authorized["session_state"], "PENDING_PROVIDER")
        assert_equal(authorized["provider_id"], original_id)
        pending = client.resolvepaymastersession(lookup, "refresh")
        assert_equal(pending["session"]["pending_phase"], "USER_SIGNATURE_SENT")
        assert_equal(pending["artifact"], "user_psbt")
        original_inputs = pending["session"]["reserved_user_inputs"]
        assert original_inputs, pending
        signed_budget = client.getpaymasterclientsafetystatus()
        assert_equal(signed_budget["active_reservations"], 1)
        assert_equal(signed_budget["reserved_service_fee_cents"], authorized["service_fee_cents"])
        assert_equal(signed_budget["spent_service_fee_last_day_cents"], 0)
        assert_equal(original_node.getrawmempool(), [])
        self.stop_node(0)

        self.log.info("Keep signed inputs and fees reserved across outage and client restart")
        for action in ("abandon_unsigned", "fallback"):
            assert_raises_rpc_error(-4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
                                    client.resolvepaymastersession, lookup, action)
        assert_raises_rpc_error(-4, "PAYMASTER_NO_ELIGIBLE_RECOVERY_PROVIDER",
                                client.resolvepaymastersession, lookup, "cancel_to_self",
                                {"prepare_only": True, "maximum_recovery_service_fee_cents": 0})
        after_refusal = client.resolvepaymastersession(lookup, "refresh")
        assert_equal(after_refusal["artifact"], "user_psbt")
        assert_equal(after_refusal["recovery"], None)
        assert_equal(after_refusal["session"]["reserved_user_inputs"], original_inputs)
        assert_equal(client.getpaymasterclientsafetystatus(), signed_budget)
        assert_equal(client.listdigidollarunspent(), [])
        for outpoint in original_inputs:
            assert client_node.gettxout(outpoint["txid"], outpoint["vout"]), outpoint
        assert_equal(recipient.getdigidollarbalance()["total"], recipient_total)
        assert_equal(alternate_node.getrawmempool(), [])

        self.restart_node(3, extra_args=self.extra_args[3] + [f"-mocktime={mocktime}"])
        self.reconnect_block_relay(3, 2)
        client = client_node.get_wallet_rpc("blocking-client")
        recipient = client_node.get_wallet_rpc("recipient")
        restarted = client.resolvepaymastersession(lookup, "refresh")
        assert_equal(restarted["artifact"], "user_psbt")
        assert_equal(restarted["session"]["reserved_user_inputs"], original_inputs)
        assert_equal(client.getpaymasterclientsafetystatus(), signed_budget)
        assert_equal(client.listdigidollarunspent(), [])
        self.wait_until(lambda: any(offer["provider_id"] == alternate_id
                                    for offer in client.getpaymasteroffers(client_total)))

        self.log.info("Require a fresh exact authorization for the alternate provider's return")
        prepare = {"prepare_only": True, "maximum_recovery_service_fee_cents": 100}
        prepared = {}

        def recovery_prepared():
            nonlocal prepared
            response = client.resolvepaymastersession(lookup, "cancel_to_self", prepare)
            assert_equal(response["session"]["reserved_user_inputs"], original_inputs)
            recovery = response["recovery"]
            assert_equal(recovery["recovery_provider_id"], alternate_id)
            if recovery["phase"] == "response_validated":
                prepared = recovery
                return True
            assert recovery["phase"] in ("capacity_pending", "request_ready"), recovery
            handled = wait_for_paymaster_idle(self, alternate.processpaymasterrequests)
            if handled.get("message_type") == "capacity":
                # A maintenance pass may consume the only live proof before
                # the next recovery poll. The return still needs fresh approval.
                client_node.mockscheduler(31)
                client_node.syncwithvalidationinterfacequeue()
            return False

        self.wait_until(recovery_prepared)
        expired_draft = prepared
        assert_equal(expired_draft["authorization_accepted"], False)

        self.log.info("Prepare a fresh return with the same provider after an unsigned draft expires")
        mocktime = expired_draft["expires_at"] + 1
        for node in (alternate_node, observer, client_node):
            node.setmocktime(mocktime)
        alternate.getpaymastersafetystatus()
        after_expiry = client.resolvepaymastersession(lookup, "refresh")
        assert_equal(after_expiry["recovery"], None)
        assert_equal(after_expiry["session"]["reserved_user_inputs"], original_inputs)
        assert_equal(client.getpaymasterclientsafetystatus(), signed_budget)
        # Keep the provider alive and inside its replay retention window. The
        # first capacity and recovery request both reached its inbox.
        self.wait_until(recovery_prepared)
        assert prepared["recovery_id"] != expired_draft["recovery_id"]
        assert prepared["authorization_commitment"] != expired_draft["authorization_commitment"]
        assert_equal(prepared["authorization_accepted"], False)
        assert_equal(prepared["user_dd_inputs"], original_inputs)
        assert_equal(client.getpaymasterclientsafetystatus(), signed_budget)
        fee = prepared["service_fee_cents"]
        returned = sum(output["amount_cents"] for output in prepared["wallet_returns"])
        assert_equal(returned + fee, client_total)
        commitment = prepared["authorization_commitment"]
        wrong_commitment = expired_draft["authorization_commitment"]
        authorize = {"maximum_recovery_service_fee_cents": 100,
                     "recovery_authorization_commitment": commitment}
        assert_raises_rpc_error(-8, "PAYMASTER_RECOVERY_AUTHORIZATION_COMMITMENT_MISMATCH",
                                client.resolvepaymastersession, lookup, "cancel_to_self",
                                dict(authorize, recovery_authorization_commitment=wrong_commitment))
        assert_equal(client.getpaymasterclientsafetystatus(), signed_budget)

        recovered = {}

        def recovery_broadcast():
            nonlocal recovered
            response = client.resolvepaymastersession(lookup, "cancel_to_self", authorize)
            recovered = response["recovery"]
            assert_equal(recovered["authorization_accepted"], True)
            assert_equal(recovered["authorization_commitment"], commitment)
            if recovered["phase"] == "final_committed":
                return True
            assert_equal(recovered["phase"], "user_signed")
            submission = wait_for_paymaster_idle(self, alternate.processpaymastersubmits)
            if submission.get("request_id") == request_id:
                assert_equal(submission["message_type"], "recovery_submit")
                assert_equal(submission["recovery"]["deadline_elapsed"], False)
                assert_equal(submission["recovery"]["authorization_commitment"], commitment)
            return False

        self.wait_until(recovery_broadcast)
        recovery_txid = recovered["txid"]
        assert_equal(client.resolvepaymastersession(lookup, "refresh")["session"]["final"], False)
        assert_equal(client.listdigidollarunspent(), [])
        assert_equal(recipient.getdigidollarbalance()["total"], recipient_total)

        self.log.info("Confirm only the recovery and account for each side exactly once")
        self.wait_until(lambda: recovery_txid in alternate_node.getrawmempool())
        self.generatetoaddress(alternate_node, 1, alternate.getnewaddress(), sync_fun=self.no_op)
        self.sync_blocks([alternate_node, observer, client_node])
        settled = client.resolvepaymastersession(lookup, "refresh")
        assert_equal(settled["session"]["session_state"], "CANCELED_SAFE")
        assert_equal(settled["session"]["confirmation_state"], "recovery_confirmed")
        assert_equal(settled["session"]["payment_confirmed"], False)
        assert_equal(settled["session"]["recovery_txid"], recovery_txid)
        assert_equal(client.getdigidollarbalance()["total"], returned)
        assert_equal(recipient.getdigidollarbalance()["total"], recipient_total)
        settled_budget = client.getpaymasterclientsafetystatus()
        # A reorg can still restore the original authorization at this depth.
        assert_equal(settled_budget["active_reservations"], 1)
        assert_equal(settled_budget["reserved_service_fee_cents"], signed_budget["reserved_service_fee_cents"])
        assert_equal(settled_budget["spent_service_fee_last_day_cents"], fee)
        self.wait_until(lambda: alternate.getpaymasterfinancestatus({"period": "all"})[
            "service_fee_income_cents"] == alternate_finance["service_fee_income_cents"] + fee)
        recovered_finance = alternate.getpaymasterfinancestatus({"period": "all", "include_events": True})
        assert_equal(recovered_finance["successful_transfers"], alternate_finance["successful_transfers"])
        recovery_events = [event for event in recovered_finance["events"]
                           if event["transaction_id"] == recovery_txid]
        assert_equal(len(recovery_events), 1)
        assert_equal(recovery_events[0]["kind"], "recovery")
        assert_equal(recovery_events[0]["state"], "confirmed")
        assert_equal(recovery_events[0]["dd_income_cents"], fee)
        for outpoint in original_inputs:
            assert_equal(client_node.gettxout(outpoint["txid"], outpoint["vout"]), None)

        self.start_node(0, extra_args=self.extra_args[0] + [f"-mocktime={mocktime}"])
        self.reconnect_block_relay(1, 0)
        self.sync_blocks()
        original = original_node.get_wallet_rpc("cheap-provider")
        restarted_finance = original.getpaymasterfinancestatus({"period": "all"})
        assert_equal(restarted_finance["service_fee_income_cents"], original_finance["service_fee_income_cents"])
        assert_equal(restarted_finance["successful_transfers"], original_finance["successful_transfers"])
        assert_equal(client.resolvepaymastersession(lookup, "refresh")["session"]["recovery_txid"], recovery_txid)
        assert_raises_rpc_error(-4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
                                client.resolvepaymastersession, lookup, "retry_same")
        assert_equal(client.getpaymasterclientsafetystatus(), settled_budget)
        assert_equal(recipient.getdigidollarbalance()["total"], recipient_total)

    def assert_high_relay_rejected(self, provider, client, request_id, submit):
        # A transport check alone would miss a valid onion route. The order
        # must fail before contacting the provider or binding the request ID.
        before = client.getpaymasterclientsafetystatus()
        locks = client.listlockunspent()
        pool = provider.listpaymasterreservations()
        assert_raises_rpc_error(-8, "PAYMASTER_HIGH_PRIVACY_RELAY_UNAVAILABLE", submit)
        assert_raises_rpc_error(-4, "Paymaster session not found", client.getdigidollarsendsession,
                                {"request_id": request_id})
        assert_equal(client.listlockunspent(), locks)
        assert_equal(client.getpaymasterclientsafetystatus(), before)
        assert_equal(provider.listpaymasterreservations(), pool)

    def provider_first_failover(self, providers, client, recipient, preferred_ids, cheaper_replacement):
        original, standby = providers
        original_node, standby_node, observer, client_node = self.nodes
        original_id, standby_id = preferred_ids
        address = recipient.getdigidollaraddress()
        offers = {offer["provider_id"]: offer for offer in client.getpaymasteroffers(500)}
        coins = client.listdigidollarunspent()
        if cheaper_replacement:
            assert_equal(sorted(coin["amount"] for coin in coins), [503, 510])
            assert_equal(offers[original_id]["service_fee_cents"], 10)
            assert_equal(offers[standby_id]["service_fee_cents"], 3)
        inputs = [{"txid": entry["txid"], "vout": entry["vout"]} for entry in coins
                  if not cheaper_replacement or entry["amount"] == 510]
        replacement_inputs = [{"txid": entry["txid"], "vout": entry["vout"]} for entry in coins]
        assert inputs
        intent = {
            "address": address, "amount_cents": 500, "signing_order": "provider_first",
            "maximum_paymaster_fee_cents": 100, "selected_inputs": inputs,
            "request_id": "550e8400-e29b-41d4-a716-446655442401",
            "offer_id": offers[original_id]["offer_id"],
        }
        assert_raises_rpc_error(-8, "PAYMASTER_HIGH_PRIVACY_RELAY_UNAVAILABLE", client.getpaymasteroffers,
                                500, {"privacy": "high", "signing_order": "provider_first"})
        self.assert_high_relay_rejected(original, client, intent["request_id"],
                                        lambda: client.requestpaymasterquote(original_id, dict(intent, privacy="high")))

        def exact_quote(provider, provider_id, draft, automatic=None):
            quote = {}

            def quoted():
                quote.update(automatic() if automatic else client.requestpaymasterquote(provider_id, draft))
                if quote.get("authorization_commitment"):
                    return True
                wait_for_paymaster_idle(self, provider.processpaymasterrequests)
                return False

            self.wait_until(quoted)
            return quote

        def automatic_first(**overrides):
            # Only the 10-cent fee consumes this explicit input exactly. The
            # cheaper offer must stay ineligible across CREATED retries.
            options = {"fee_mode": "auto", "signing_order": "provider_first", "maximum_paymaster_fee_cents": 10,
                       "request_id": intent["request_id"], "selection": "lowest_total_cost", **overrides}
            return client.senddigidollar(address, 500, "", 0, inputs, "cents", options)

        first = exact_quote(original, original_id, intent, automatic_first if cheaper_replacement else None)
        assert_equal(first["provider_id"], original_id)
        assert_equal(first["reserved_user_inputs"], inputs)
        lookup = {"session_id": first["session_id"]}

        def queued_approval():
            if cheaper_replacement:
                return automatic_first(authorization_commitment=first["authorization_commitment"]).get("queued", False)
            return client.walletprocesspaymasterpsbt(first["psbt"], first["authorization_commitment"]).get("queued", False)

        self.wait_until(queued_approval)
        if self.options.lose_provider_response:
            self.wait_until(lambda: wait_for_paymaster_idle(self, original.processpaymastersubmits)["processed"])
        original_node.setnetworkactive(False)
        self.wait_until(lambda: not original_node.getpeerinfo())
        first_pool = self.reserved_operational_entries(original)
        assert_equal(len(first_pool), 1 if self.options.sponsored else 2)

        replacement = dict(intent, request_id="550e8400-e29b-41d4-a716-446655442402", selected_inputs=replacement_inputs,
                           previous_session_id=first["session_id"], offer_id=offers[standby_id]["offer_id"])
        assert_raises_rpc_error(-4, "PAYMASTER_REPLACEMENT_REQUIRES_CLOSED_ORDER_AND_NEW_PROVIDER",
                                client.requestpaymasterquote, standby_id, replacement)
        assert_equal(client.resolvepaymastersession(lookup, "abandon_unsigned")["unsigned_closed"], True)
        assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], 0)
        assert_equal(recipient.getdigidollarbalance()["total"], 0)
        assert_equal(client_node.getrawmempool(), [])
        assert_equal(self.reserved_operational_entries(original), first_pool)
        assert_raises_rpc_error(-4, "PAYMASTER_REPLACEMENT_RECIPIENT_AMOUNT_MISMATCH",
                                client.requestpaymasterquote, standby_id, dict(replacement, amount_cents=501))
        automatic = None
        if cheaper_replacement:
            # The old input alone leaves 7 cents of invalid change. Core must
            # validate the combined inputs before binding the only successor.
            automatic_options = {
                "fee_mode": "paymaster", "signing_order": "provider_first", "maximum_paymaster_fee_cents": 100,
                "request_id": replacement["request_id"], "previous_session_id": first["session_id"],
                "preferred_provider_id": standby_id, "preferred_offer_id": replacement["offer_id"],
            }

            def automatic(commitment=None):
                options = automatic_options.copy()
                if commitment:
                    options["authorization_commitment"] = commitment
                return client.senddigidollar(address, 500, "", 0, None, "cents", options)

        second = exact_quote(standby, standby_id, replacement, automatic)
        assert second["session_id"] != first["session_id"]
        assert_equal(second["resume_order"]["previous_session_id"], first["session_id"])
        assert_equal(len(second["reserved_user_inputs"]), len(replacement_inputs))
        assert all(entry in second["reserved_user_inputs"] for entry in replacement_inputs)

        def signed():
            commitment = second["authorization_commitment"]
            result = automatic(commitment) if automatic else client.walletprocesspaymasterpsbt(second["psbt"], commitment)
            if result.get("processed"):
                return True
            status = wait_for_paymaster_idle(self, standby.processpaymastersubmits)
            assert_equal(status.get("rejected", False), False)
            return False

        self.wait_until(signed)
        published = client.resolvepaymastersession(
            {"session_id": second["session_id"]}, "publish",
            {"authorization_commitment": second["authorization_commitment"]})
        active = [standby_node, observer, client_node]
        self.sync_mempools(active)
        block, = self.generatetoaddress(standby_node, 1, standby.getnewaddress(), sync_fun=self.no_op)
        self.sync_blocks(active)
        self.wait_until(lambda: client.getdigidollarsendsession({"session_id": second["session_id"]})["payment_confirmed"])
        confirmed = client_node.getrawtransaction(published["txid"], 2, block)
        spending = {(entry["txid"], entry["vout"]) for entry in confirmed["vin"]}
        assert all((entry["txid"], entry["vout"]) in spending for entry in replacement_inputs)
        assert_equal(recipient.getdigidollarbalance()["total"], 500)
        if cheaper_replacement:
            assert_equal(client.getdigidollarbalance()["total"], 510)
        assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"],
                     offers[standby_id]["service_fee_cents"])
        assert_equal(self.reserved_operational_entries(original), first_pool)

    def merchant_voucher_payment(self, provider, client, recipient, merchant_id, invoice, issuance):
        provider_node, standby_node, observer, client_node = self.nodes
        expected_fee = 5 if self.options.merchant_discount_payment else 0
        voucher = issuance["voucher"]
        if expected_fee:
            client.setpaymasterclientsafetypolicy({"maximum_service_fee_per_transaction_cents": expected_fee,
                                                  "maximum_service_fee_per_day_cents": expected_fee})
        inputs = [{"txid": entry["txid"], "vout": entry["vout"]} for entry in client.listdigidollarunspent()]
        assert inputs
        intent = {
            "address": invoice["address"], "amount_cents": 500, "signing_order": "provider_first",
            "maximum_paymaster_fee_cents": expected_fee, "selected_inputs": inputs,
            "request_id": "550e8400-e29b-41d4-a716-446655442451",
            "invoice_commitment": invoice["commitment"], "merchant_voucher": voucher,
        }
        assert_raises_rpc_error(-8, "PAYMASTER_MERCHANT_VOUCHER_INVOICE", client.requestpaymasterquote,
                                merchant_id, dict(intent, amount_cents=501))
        assert_raises_rpc_error(-8, "PAYMASTER_MERCHANT_VOUCHER_OPTIONS", client.requestpaymasterquote,
                                merchant_id, dict(intent, invoice_commitment="ac" * 32))
        voucher_version = 2 if expected_fee else 1
        voucher_commitment = TaggedHash(f"DigiByte Paymaster Merchant Invoice Voucher v{voucher_version}",
                                        bytes.fromhex(voucher)[:-65])[::-1].hex()
        fields = {
            "amount": "5.00", "label": invoice["label"], "pm-version": "1", "pm-provider": merchant_id,
            "pm-invoice": invoice["commitment"], "pm-voucher": voucher_commitment,
        }
        if not expected_fee:
            fields["req-paymaster"] = "1"
        link = issuance["invoice_uri"]
        assert_equal(link, f"digidollar:{invoice['address']}?{urlencode(fields, quote_via=quote)}")
        intent.pop("address")
        intent.pop("amount_cents")
        intent.pop("invoice_commitment")
        intent["invoice_uri"] = link
        without_voucher = dict(intent)
        without_voucher.pop("merchant_voucher")
        assert_raises_rpc_error(-8, "PAYMASTER_INVOICE_URI_VOUCHER_REQUIRED", client.requestpaymasterquote,
                                merchant_id, without_voucher)
        assert_raises_rpc_error(-8, "PAYMASTER_INVOICE_URI_VOUCHER", client.requestpaymasterquote,
                                merchant_id, dict(intent, invoice_uri=link.replace(voucher_commitment, "00" * 31 + "ff")))
        assert_raises_rpc_error(-8, "PAYMASTER_INVOICE_URI_REQUIRED_PARAMETER", client.requestpaymasterquote,
                                merchant_id, dict(intent, invoice_uri=link + "&req-other=1"))
        terms = {}
        send_options = {
            "fee_mode": "paymaster", "signing_order": "provider_first", "maximum_paymaster_fee_cents": expected_fee,
            "request_id": intent["request_id"], "invoice_uri": link, "merchant_voucher": voucher,
        }

        def send_invoice(options, amount=500):
            return client.senddigidollar(invoice["address"], amount, "", 0, None, "cents", options)

        self.assert_high_relay_rejected(provider, client, intent["request_id"],
                                        lambda: client.requestpaymasterquote(merchant_id, dict(intent, privacy="high")))
        self.assert_high_relay_rejected(provider, client, intent["request_id"],
                                        lambda: send_invoice(dict(send_options, privacy="high", prepare_only=True)))

        if self.options.merchant_invoice_form:
            assert_raises_rpc_error(-8, "PAYMASTER_INVOICE_URI_PARAMETERS", send_invoice,
                                    dict(send_options, prepare_only=True), 501)
            assert_raises_rpc_error(-8, "PAYMASTER_INVOICE_URI_PARAMETERS", send_invoice,
                                    dict(send_options, fee_mode="dgb", prepare_only=True))
            assert_raises_rpc_error(-8, "PAYMASTER_INVOICE_URI_PARAMETERS", send_invoice,
                                    dict(send_options, fee_mode="auto", prepare_only=True))

        if expected_fee:
            # Reject locally, then use the same UUID and single-use voucher at
            # the exact limit. No provider reservation or client order may leak.
            if self.options.merchant_invoice_form:
                assert_raises_rpc_error(-8, "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED", send_invoice,
                                        dict(send_options, maximum_paymaster_fee_cents=expected_fee - 1, prepare_only=True))
            else:
                assert_raises_rpc_error(-8, "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED", client.requestpaymasterquote,
                                        merchant_id, dict(intent, maximum_paymaster_fee_cents=expected_fee - 1))
            assert_equal(client.listdigidollarsendsessions({"active_only": False})["count"], 0)
            assert_equal(client.getpaymasterclientsafetystatus()["available_service_fee_today_cents"], expected_fee)
            assert_equal(self.reserved_operational_entries(provider), [])

        def have_quote():
            if self.options.merchant_invoice_form:
                terms.update(send_invoice(dict(send_options, prepare_only=True)))
            else:
                terms.update(client.requestpaymasterquote(merchant_id, intent))
            if terms.get("authorization_commitment"):
                return True
            progress = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
            assert_equal(progress.get("rejected", False), False)
            return False

        def have_provider_signature():
            if self.options.merchant_invoice_form:
                result = send_invoice(dict(send_options, authorization_commitment=terms["authorization_commitment"]))
            else:
                result = client.walletprocesspaymasterpsbt(terms["psbt"], terms["authorization_commitment"])
            if result.get("processed"):
                return True
            progress = wait_for_paymaster_idle(self, provider.processpaymastersubmits)
            assert_equal(progress.get("rejected", False), False)
            return False

        with provider_node.assert_debug_log([], unexpected_msgs=[voucher]), \
                client_node.assert_debug_log([], unexpected_msgs=[voucher]):
            self.wait_until(have_quote)
            assert_equal(terms["service_fee_cents"], expected_fee)
            assert_equal(terms["user_total_cents"], 500 + expected_fee)
            assert_equal(terms["provider_id"], merchant_id)
            assert_equal(terms["resume_order"]["merchant_voucher_required"], True)
            assert voucher not in str(terms["resume_order"])
            if self.options.merchant_invoice_form:
                # A one-entry map resumes the same single-recipient invoice.
                resumed = client.sendmanydigidollar("", {invoice["address"]: 500}, options=send_options)
                assert_equal(resumed["session_id"], terms["session_id"])
                assert_equal(resumed["authorization_commitment"], terms["authorization_commitment"])
            self.wait_until(have_provider_signature)
        if expected_fee:
            assert_equal(client.getpaymasterclientsafetystatus()["available_service_fee_today_cents"], 0)
        assert_equal(client_node.getrawmempool(), [])
        assert_equal(client.getbalance(), 0)
        provider_node.setnetworkactive(False)
        self.wait_until(lambda: not provider_node.getpeerinfo())
        lookup = {"session_id": terms["session_id"]}
        published = client.resolvepaymastersession(lookup, "publish",
            {"authorization_commitment": terms["authorization_commitment"]})
        active = [standby_node, observer, client_node]
        self.sync_mempools(active)
        miner_fee = int(client_node.getmempoolentry(published["txid"])["fees"]["base"] * 100_000_000)
        assert 0 < miner_fee <= invoice["maximum_network_fee_satoshis"]
        assert_equal(terms["network_fee_satoshis"], miner_fee)
        self.generatetoaddress(client_node, 1, recipient.getnewaddress(), sync_fun=self.no_op)
        self.sync_blocks(active)
        self.wait_until(lambda: client.getdigidollarsendsession(lookup)["payment_confirmed"])
        assert_equal(client.getdigidollarsendsession(lookup)["txid"], published["txid"])
        assert_equal(recipient.getdigidollarbalance()["total"], 500)
        assert_equal(client.getdigidollarbalance()["total"], 1_000 - expected_fee)
        assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], expected_fee)
        provider_node.setnetworkactive(True)
        self.reconnect_block_relay(0, 1)
        self.sync_blocks()
        classification = "user_paid_transfers" if expected_fee else "restricted_sponsored_transfers"
        self.wait_until(lambda: provider.getpaymasterfinancestatus({"period": "all"})[classification] == 1)
        finance = provider.getpaymasterfinancestatus({"period": "all", "include_events": True})
        events = [entry for entry in finance["events"] if entry["transaction_id"] == published["txid"]]
        assert_equal(len(events), 1)
        assert_equal(events[0]["dgb_cost_satoshis"], miner_fee)
        assert_equal(events[0]["dd_income_cents"], expected_fee)

    def race_batch_voucher(self, provider, clients, amounts, options):
        # Both wallets start their orders before we let the provider service either request.
        requests = [options, dict(options, request_id="550e8400-e29b-41d4-a716-446655442521")]
        quotes = {}
        rejected = False

        def process_orders():
            nonlocal rejected
            for index, wallet in enumerate(clients):
                if index in quotes:
                    continue
                reply = wallet.sendmanydigidollar("", amounts, options=requests[index])
                if reply.get("authorization_commitment"):
                    quotes[index] = reply
            assert len(quotes) <= 1
            if rejected and quotes:
                return True
            response = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
            if response.get("rejected"):
                assert_equal(response["rejection_reason"], "PAYMASTER_SPONSORSHIP_ALREADY_USED")
                rejected = True
            return False

        self.wait_until(process_orders)
        winner, quote = next(iter(quotes.items()))
        losing_order = {"request_id": requests[1 - winner]["request_id"]}
        closed = clients[1 - winner].resolvepaymastersession(losing_order, "abandon_unsigned")
        assert_equal(closed["unsigned_closed"], True)
        return clients[winner], requests[winner], quote

    def sendmany_payment(self, provider, client, first_wallet, second_wallet, provider_id, competitor):
        node = self.nodes[3]
        amounts = {first_wallet.getdigidollaraddress(): 100, second_wallet.getdigidollaraddress(): 401}
        info = client.getpaymasterclientinfo()
        assert_equal(info["maximum_batch_recipients"], 32)
        assert_equal(info["merchant_voucher_models"], ["merchant_voucher", "merchant_discount"])
        merchant = self.options.merchant_batch or self.options.merchant_discount_payment
        signing_order = self.options.batch_signing_order or ("user_first" if self.options.paid_batch else "provider_first")
        user_first = signing_order == "user_first"
        service_fee = 6 if self.options.merchant_discount_payment else 3 if self.options.paid_batch else 0
        competing_transfer = self.prepare_batch_conflict(client) if self.options.partial_conflict else None
        options = {
            "request_id": "550e8400-e29b-41d4-a716-446655442520",
            "fee_mode": "auto" if user_first else "paymaster",
            "signing_order": signing_order,
            "maximum_paymaster_fee_cents": service_fee,
        }
        if merchant:
            self.wait_until(lambda: provider_id in {entry["provider_id"] for entry in node.listpaymasters()})
            invoice = {
                "commitment": "cd" * 32,
                "recipients": [{"address": address, "amount_cents": cents} for address, cents in amounts.items()],
                "maximum_service_fee_cents": service_fee,
                "maximum_network_fee_satoshis": 10_000_000,
                "expires_in": 600,
            }
            issuance = provider.issuemerchantpaymastervoucher(invoice)
            voucher = bytes.fromhex(issuance["voucher"])
            assert_equal(voucher[:2], b"\x04\x00")
            commitment = TaggedHash("DigiByte Paymaster Canonical Batch Voucher v4", voucher[:-65])[::-1].hex()
            assert "pm-voucher=" + commitment in issuance["invoice_uri"]
            assert "req-pm-batch=" + issuance["batch_commitment"] in issuance["invoice_uri"]
            assert issuance["voucher"] not in issuance["invoice_uri"]
            options.update(merchant_voucher=issuance["voucher"], invoice_uri=issuance["invoice_uri"])
        else:
            def offers():
                return [entry for entry in client.getpaymasteroffers(501, {"signing_order": options["signing_order"], "batch": True})
                        if entry["provider_id"] == provider_id]
            self.wait_until(lambda: bool(offers()))
            if user_first:
                options.update(preferred_provider_id=provider_id, preferred_offer_id=offers()[0]["offer_id"])

        def prepare(entries, **overrides):
            return client.sendmanydigidollar("", entries, options=dict(options, **overrides))

        if not user_first:
            self.assert_high_relay_rejected(provider, client, options["request_id"],
                                            lambda: prepare(amounts, privacy="high"))

        assert_raises_rpc_error(-8, "exact amounts", prepare, amounts, subtract_paymaster_fee_from_amount=True)
        assert_raises_rpc_error(-8, "exact amounts", prepare, amounts, send_all_spendable_dd=True)
        if user_first and self.options.exact_fee_inputs:
            # With no DGB, only the exact 3-cent fee makes this input set
            # spendable. A lower cap must leave the request ID reusable.
            assert_equal(client.getdigidollarbalance()["total"], 504)
            assert_raises_rpc_error(-4, "change is below minimum", prepare, amounts, maximum_paymaster_fee_cents=2)
            assert_equal(client.listdigidollarsendsessions({"active_only": False})["count"], 0)
        if merchant:
            altered_uri = issuance["invoice_uri"].replace(issuance["batch_commitment"], "aa" * 32)
            assert_raises_rpc_error(-8, "PAYMASTER_MERCHANT_VOUCHER_INVOICE", prepare, amounts, invoice_uri=altered_uri)
            assert_raises_rpc_error(-8, "PAYMASTER_MERCHANT_VOUCHER_INVOICE", prepare,
                                    {address: 501 - cents for address, cents in amounts.items()})
            assert_raises_rpc_error(-8, "PAYMASTER_INVOICE_URI_PARAMETERS", prepare, amounts, merchant_voucher=None)
            if service_fee:
                assert_raises_rpc_error(-8, "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED", prepare, amounts,
                                        maximum_paymaster_fee_cents=service_fee - 1)
                assert_equal(client.listdigidollarsendsessions({"active_only": False})["count"], 0)
                assert_equal(self.reserved_operational_entries(provider), [])
        quote = {}

        def receive_quote():
            quote.update(prepare(amounts))
            if quote.get("authorization_commitment"):
                return True
            progress = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
            assert_equal(progress.get("rejected", False), False)
            return False

        if merchant:
            private = [options["merchant_voucher"]]
            with node.assert_debug_log([], unexpected_msgs=private), self.nodes[0].assert_debug_log([], unexpected_msgs=private):
                if self.options.merchant_batch:
                    client, options, quote = self.race_batch_voucher(provider, (client, competitor), amounts, options)
                else:
                    self.wait_until(receive_quote)
        else:
            self.wait_until(receive_quote)
        manifest = quote["authorization_commitment"]
        inbox = client.listdigidollarsendsessions({"active_only": True})
        summary, = [entry for entry in inbox["sessions"] if entry["session_id"] == quote["session_id"]]
        assert_equal(summary["is_batch"], True)
        if merchant:
            assert_equal(quote["resume_order"]["merchant_voucher_required"], True)
            assert options["merchant_voucher"] not in str(quote["resume_order"])
        if not merchant:
            cli = node.cli("-rpcwallet=fallback-client")
            replay = cli.sendmanydigidollar("", amounts, "", None, "cents", options)
            assert_equal(replay["authorization_commitment"], manifest)
            dollars = {address: Decimal(cents) / 100 for address, cents in amounts.items()}
            replay = client.sendmanydigidollar("", dollars, amount_unit="dollars", options=options)
            assert_equal(replay["authorization_commitment"], manifest)
            assert_raises_rpc_error(-4, "PAYMASTER_REQUEST_ID_CONFLICT", prepare, {next(iter(amounts)): 501})
            assert_raises_rpc_error(-4, "PAYMASTER_REQUEST_ID_CONFLICT", prepare, amounts,
                                    maximum_paymaster_fee_cents=service_fee + 1)
        assert_raises_rpc_error(-4, "PAYMASTER_AUTHORIZATION_COMMITMENT_MISMATCH", prepare,
                                amounts, authorization_commitment="ff" * 32)
        assert_equal(prepare(dict(reversed(list(amounts.items()))))["authorization_commitment"], manifest)
        different = amounts.copy()
        different[next(iter(amounts))] += 1
        if merchant:
            assert_raises_rpc_error(-8, "PAYMASTER_INVOICE_URI_PARAMETERS", prepare, different)
        else:
            assert_raises_rpc_error(-4, "PAYMASTER_REQUEST_ID_CONFLICT", prepare, different)
            assert_raises_rpc_error(-4, "PAYMASTER_REQUEST_ID_CONFLICT", prepare,
                                    {address: 501 - cents for address, cents in amounts.items()})
        assert_equal(quote["user_total_cents"], 501 + service_fee)
        assert_equal(quote["service_fee_cents"], service_fee)
        assert_equal({row["address"]: row["amount_cents"] for row in quote["resume_order"]["recipients"]}, amounts)

        def assert_provider_budget(status, *, reserved, spent):
            budget = status[self.batch_funding_class(service_fee)]
            assert_equal(budget["reserved_network_fee_satoshis"], reserved)
            assert_equal(budget["spent_network_fee_last_day_satoshis"], spent)
            assert_equal(budget["completed_last_day"], int(spent > 0))

        if not user_first:
            self.log.info("Tighten the provider's local quote limit after reserving the batch fee")
            status = provider.getpaymastersafetystatus()
            quoted_fee = quote["network_fee_satoshis"]
            assert quoted_fee > 0
            assert_provider_budget(status, reserved=quoted_fee, spent=0)
            policy = status["policy"]
            policy.pop("updated_at")
            policy["maximum_active_quotes_total"] -= 1
            saved = wait_for_paymaster_idle(self, lambda: provider.setpaymastersafetypolicy(policy))
            assert_equal(saved["maximum_active_quotes_total"], policy["maximum_active_quotes_total"])
            assert_provider_budget(provider.getpaymastersafetystatus(), reserved=quoted_fee, spent=0)
            assert_equal(prepare(amounts)["authorization_commitment"], manifest)

        signed = {}

        def receive_signature():
            result = prepare(amounts, authorization_commitment=manifest)
            if result.get("txid" if user_first else "processed"):
                signed.update(result)
                return True
            progress = wait_for_paymaster_idle(self, provider.processpaymastersubmits)
            assert_equal(progress.get("rejected", False), False)
            return False

        self.wait_until(receive_signature)
        if self.options.merchant_discount_payment:
            node.unloadwallet("fallback-client")
            node.loadwallet("fallback-client")
            client = node.get_wallet_rpc("fallback-client")
            assert_equal(prepare(amounts)["authorization_commitment"], manifest)
        if user_first:
            published = signed
        else:
            replay = prepare(amounts, authorization_commitment=manifest)
            assert_equal(replay["processed"], True)
            assert_equal(replay["psbt"], signed["psbt"])
            assert_provider_budget(provider.getpaymastersafetystatus(), reserved=quoted_fee, spent=0)
            published = client.resolvepaymastersession({"request_id": options["request_id"]}, "publish",
                                                        {"authorization_commitment": manifest})
        self.sync_mempools()
        fee = int(node.getmempoolentry(published["txid"])["fees"]["base"] * 100_000_000)
        assert_equal(fee, quote["network_fee_satoshis"])
        if competing_transfer:
            lookup = {"request_id": options["request_id"]}
            balances = [wallet.getdigidollarbalance()["total"] for wallet in (first_wallet, second_wallet)]
            self.mine_partial_conflict(provider, client, lookup, competing_transfer, service_fee)
            node.unloadwallet("fallback-client")
            node.loadwallet("fallback-client")
            assert_equal(client.getdigidollarsendsession(lookup)["provider_attempts"], 1)
            self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
            self.check_client_conflict_closed(client, lookup, competing_transfer, service_fee)
            assert_equal([wallet.getdigidollarbalance()["total"] for wallet in (first_wallet, second_wallet)], balances)
            return
        block = self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())[0]
        self.sync_blocks()
        assert_equal(node.getrawtransaction(published["txid"], 2, block)["txid"], published["txid"])
        rows = {row["address"]: row for row in quote["resume_order"]["recipients"]}
        for address, wallet in zip(amounts, (first_wallet, second_wallet)):
            outputs = [coin for coin in wallet.listdigidollarunspent() if coin["txid"] == published["txid"]]
            assert_equal(len(outputs), 1)
            assert_equal(outputs[0]["vout"], rows[address]["vout"])
            assert_equal(outputs[0]["amount"], amounts[address])
        self.assert_batch_transfer_finance(provider, published["txid"], fee, service_fee)
        self.wait_until(lambda: client.getdigidollarsendsession({"request_id": options["request_id"]})["payment_confirmed"])
        assert_equal(client.getdigidollarbalance()["total"], (504 if self.options.exact_fee_inputs else 1500) - 501 - service_fee)
        assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], service_fee)
        if not merchant:
            lookup = {"request_id": options["request_id"]}
            for peer in self.nodes:
                peer.invalidateblock(block)
            self.wait_until(lambda: not client.getdigidollarsendsession(lookup)["payment_confirmed"])
            for peer in self.nodes:
                peer.reconsiderblock(block)
            self.sync_blocks()
            self.wait_until(lambda: client.getdigidollarsendsession(lookup)["payment_confirmed"])
            self.assert_batch_transfer_finance(provider, published["txid"], fee, service_fee)
            assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], service_fee)
        assert_equal(prepare(amounts)["txid"], published["txid"])
        if not user_first:
            assert_provider_budget(provider.getpaymastersafetystatus(), reserved=0, spent=fee)
        assert_equal(client.getbalance(), 0)

    def sponsored_batch_payment(self, provider, client, first_wallet, second_wallet, provider_id):
        provider_node, standby_node, observer, client_node = self.nodes
        recipients = [
            {"address": first_wallet.getdigidollaraddress(), "amount_cents": 100},
            {"address": second_wallet.getdigidollaraddress(), "amount_cents": 401},
        ]
        second_balance = second_wallet.getdigidollarbalance()["total"]
        offers = []

        def find_offer():
            offers.extend(offer for offer in client.getpaymasteroffers(501, {"signing_order": "provider_first"})
                          if offer["provider_id"] == provider_id and offer["funding_model"] == "sponsored")
            return bool(offers)

        options = {
            "request_id": "550e8400-e29b-41d4-a716-446655442501",
            "recipients": recipients,
            "signing_order": "provider_first",
            "maximum_paymaster_fee_cents": 0,
            "selected_inputs": [{"txid": entry["txid"], "vout": entry["vout"]}
                                for entry in client.listdigidollarunspent()],
        }
        replaceable = self.options.replaceable or self.options.fee_replacement is not None
        competing_transfer = None
        if self.options.fee_replacement in ("conflict-before", "conflict-after"):
            competing_transfer = self.prepare_batch_conflict(client, options["selected_inputs"])
        if replaceable:
            options["maximum_replacement_fee_satoshis"] = 20_000_000
        if self.options.merchant_batch:
            self.wait_until(lambda: provider_id in {entry["provider_id"] for entry in client_node.listpaymasters()})
            commitment = "bc" * 32
            issuance = provider.issuemerchantpaymastervoucher({
                "commitment": commitment,
                "batch_format": "ordered",
                "recipients": recipients,
                "maximum_network_fee_satoshis": 20_000_000 if self.options.estimate_network_fee else 10_000_000,
                "expires_in": 600,
            })
            assert_equal(issuance["provider_id"], provider_id)
            assert_equal(len(issuance["batch_commitment"]), 64)
            options.update(merchant_voucher=issuance["voucher"], invoice_commitment=commitment)
            assert_raises_rpc_error(-8, "PAYMASTER_MERCHANT_VOUCHER_INVOICE", client.requestpaymasterquote,
                                    provider_id, dict(options, recipients=recipients[::-1]))
        else:
            self.wait_until(find_offer)
            options["offer_id"] = offers[0]["offer_id"]
        single_fee = None
        if self.options.estimate_network_fee:
            # The extra signed input needs room for both increases within
            # the same absolute cap. Check the actual signed size below.
            fee_rate = 30_000 if self.options.partial_conflict else 40_000
            assert provider.settxfee(Decimal(fee_rate * 1000) / COIN)
            if not self.options.merchant_batch:
                single_fee = self.estimated_single_quote(provider, second_wallet, provider_id, recipients[0]["address"], options)
        assert_raises_rpc_error(-8, "PAYMASTER_BATCH_DUPLICATE_RECIPIENT", client.requestpaymasterquote,
                                provider_id, dict(options, recipients=[recipients[0], recipients[0]]))
        assert_raises_rpc_error(-8, "PAYMASTER_BATCH_OPTIONS", client.requestpaymasterquote,
                                provider_id, dict(options, amount_cents=501))
        invalid_mode = dict(options, fee_mode="auto")
        if replaceable:
            assert_raises_rpc_error(-8, "PAYMASTER_REPLACEMENT_FEE_LIMIT", client.requestpaymasterquote,
                                    provider_id, invalid_mode)
            invalid_mode.pop("maximum_replacement_fee_satoshis")
        assert_raises_rpc_error(-8, "PAYMASTER_BATCH_OPTIONS", client.requestpaymasterquote, provider_id, invalid_mode)
        terms = {}

        def have_quote():
            terms.update(client.requestpaymasterquote(provider_id, options))
            if terms.get("authorization_commitment"):
                return True
            progress = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
            assert progress.get("rejected", False) is False, progress.get("rejection_reason")
            return False

        self.wait_until(have_quote)
        assert_equal(terms["payment_cents"], 501)
        assert_equal(terms["service_fee_cents"], 0)
        assert_equal(terms["user_total_cents"], 501)
        decoded_tx = client_node.decodepsbt(terms["psbt"])["tx"]
        assert_equal(decoded_tx["vin"][0]["sequence"], 0xfffffffd if replaceable else 0xffffffff)
        if replaceable:
            assert_equal(terms["resume_order"]["maximum_replacement_fee_satoshis"], options["maximum_replacement_fee_satoshis"])
            assert_raises_rpc_error(-4, "PAYMASTER_REQUEST_ID_CONFLICT", client.requestpaymasterquote,
                                    provider_id, dict(options, maximum_replacement_fee_satoshis=19_999_999))
        quoted_fee = int(client_node.decodepsbt(terms["psbt"])["fee"] * 100_000_000)
        assert_equal(terms["network_fee_satoshis"], quoted_fee)
        if self.options.estimate_network_fee:
            assert 10_000_000 < quoted_fee <= 20_000_000
            if single_fee is not None:
                assert 10_000_000 < single_fee < quoted_fee
        else:
            assert_equal(quoted_fee, 10_000_000)
        expected_outputs = [dict(entry, vout=index) for index, entry in enumerate(recipients)]
        assert_equal(terms["resume_order"]["recipients"], expected_outputs)
        assert_equal(client.requestpaymasterquote(provider_id, options)["authorization_commitment"],
                     terms["authorization_commitment"])
        assert_raises_rpc_error(-4, "PAYMASTER_REQUEST_ID_CONFLICT", client.requestpaymasterquote,
                                provider_id, dict(options, recipients=recipients[::-1]))

        if self.options.merchant_batch:
            competing = dict(options, request_id="550e8400-e29b-41d4-a716-446655442502",
                             selected_inputs=[{"txid": entry["txid"], "vout": entry["vout"]}
                                              for entry in second_wallet.listdigidollarunspent()])

            def competing_quote_rejected():
                candidate = second_wallet.requestpaymasterquote(provider_id, competing)
                assert "authorization_commitment" not in candidate
                progress = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
                if not progress.get("rejected"):
                    return False
                assert_equal(progress["rejection_reason"], "PAYMASTER_SPONSORSHIP_ALREADY_USED")
                return True

            self.wait_until(competing_quote_rejected)
            closed = second_wallet.resolvepaymastersession({"request_id": competing["request_id"]}, "abandon_unsigned")
            assert_equal(closed["unsigned_closed"], True)

        if self.options.estimate_network_fee:
            # A fresh quote at this rate exceeds the cap. A saved quote retains
            # its original absolute fee and still authorizes the same template.
            assert provider.settxfee(Decimal("1.00"))
            retained = client.requestpaymasterquote(provider_id, options)
            assert_equal(retained["authorization_commitment"], terms["authorization_commitment"])
            assert_equal(retained["psbt"], terms["psbt"])
            if not self.options.merchant_batch:
                high_fee = dict(options, request_id="550e8400-e29b-41d4-a716-446655442504",
                                selected_inputs=[{"txid": entry["txid"], "vout": entry["vout"]}
                                                 for entry in second_wallet.listdigidollarunspent()])

                def above_cap():
                    candidate = second_wallet.requestpaymasterquote(provider_id, high_fee)
                    assert "authorization_commitment" not in candidate
                    progress = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
                    if not progress.get("rejected"):
                        return False
                    assert_equal(progress["rejection_reason"], "PAYMASTER_NETWORK_FEE_CAP_TOO_LOW")
                    return True

                self.wait_until(above_cap)
                closed = second_wallet.resolvepaymastersession({"request_id": high_fee["request_id"]}, "abandon_unsigned")
                assert_equal(closed["unsigned_closed"], True)

        def have_provider_signature():
            result = client.walletprocesspaymasterpsbt(terms["psbt"], terms["authorization_commitment"])
            if result.get("processed"):
                return True
            progress = wait_for_paymaster_idle(self, provider.processpaymastersubmits)
            assert_equal(progress.get("rejected", False), False)
            return False

        self.wait_until(have_provider_signature)
        if not self.options.fee_replacement:
            provider_node.setnetworkactive(False)
            self.wait_until(lambda: not provider_node.getpeerinfo())
        lookup = {"session_id": terms["session_id"]}
        published = client.resolvepaymastersession(lookup, "publish",
            {"authorization_commitment": terms["authorization_commitment"]})
        active = [standby_node, observer, client_node]
        self.sync_mempools(active)
        miner_fee = int(client_node.getmempoolentry(published["txid"])["fees"]["base"] * 100_000_000)
        assert_equal(miner_fee, quoted_fee)
        if self.options.estimate_network_fee:
            signed_vsize = client_node.getmempoolentry(published["txid"])["vsize"]
            assert miner_fee >= signed_vsize * fee_rate
        if self.options.fee_replacement:
            original_txid = published["txid"]
            original_fee = miner_fee
            self.sync_mempools()
            self.batch_txids = {original_txid}
            self.batch_outflow = terms["user_total_cents"]
            self.assert_active_batch_history(client, original_txid)
            active = self.nodes
            if self.options.fee_replacement == "latest":
                self.log.info("Confirm and disconnect the original before requesting the first fee increase")
                model = "restricted_sponsored" if self.options.merchant_batch else "public_sponsored"
                self.check_batch_replacement_reorg(provider, client, lookup, original_txid, original_fee, model)
            if self.options.fee_replacement == "original":
                observer.setnetworkactive(False)
                self.wait_until(lambda: not observer.getpeerinfo())
                self.reconnect_block_relay(1, 3)
                original_branch = self.generatetoaddress(observer, 1, first_wallet.getnewaddress(), sync_fun=self.no_op)[0]
                assert original_txid in observer.getblock(original_branch)["tx"]
                active = [provider_node, standby_node, client_node]
            predecessor = original_txid
            increments = (50_000, 100_000, 150_000) if self.options.fee_replacement == "latest" else (50_000, 100_000)
            for increment in increments:
                if increment == 150_000:
                    # The first confirmed variant is no longer in the pool.
                    # Observe the new tip with the second variant still live.
                    self.generateblock(provider_node, provider.getnewaddress(), [])
                    for node in self.nodes:
                        node.syncwithvalidationinterfacequeue()
                        assert_equal(node.getrawmempool(), [predecessor])
                miner_fee = original_fee + increment
                predecessor = self.publish_batch_fee_replacement(
                    provider, client, lookup, predecessor, miner_fee, signed_before_expiry=increment == 100_000)
                # Expiry checks froze the clocks. Advance every peer through
                # randomized INV relay deadlines without injecting the tx.
                def relayed():
                    for peer in self.nodes:
                        peer.bumpmocktime(2)
                    return all(peer.getrawmempool() == [predecessor] for peer in active)

                self.wait_until(relayed)
                self.sync_mempools(active)
                self.batch_txids.add(predecessor)
                self.assert_active_batch_history(client, predecessor)
                for node in active:
                    assert_equal(node.getrawmempool(), [predecessor])
            published["txid"] = predecessor
            if competing_transfer:
                self.check_batch_replacement_conflict(provider, client, lookup, competing_transfer,
                                                      predecessor, original_fee, miner_fee)
                assert_equal(first_wallet.getdigidollarbalance()["total"], 0)
                assert_equal(second_wallet.getdigidollarbalance()["total"], second_balance)
                return
        confirmation_block = self.generatetoaddress(client_node, 1, first_wallet.getnewaddress(), sync_fun=self.no_op)[0]
        self.sync_blocks(active)
        self.wait_until(lambda: client.getdigidollarsendsession(lookup)["payment_confirmed"])
        confirmed = client.getdigidollarsendsession(lookup)
        assert_equal(confirmed["txid"], published["txid"])
        assert_equal(confirmed["resume_order"]["recipients"], expected_outputs)
        for wallet, expected in zip((first_wallet, second_wallet), expected_outputs):
            outputs = [entry for entry in wallet.listdigidollarunspent() if entry["txid"] == confirmed["txid"]]
            assert_equal(len(outputs), 1)
            assert_equal(outputs[0]["vout"], expected["vout"])
            assert_equal(outputs[0]["amount"], expected["amount_cents"])
        assert_equal(first_wallet.getdigidollarbalance()["total"], 100)
        assert_equal(second_wallet.getdigidollarbalance()["total"], second_balance + 401)
        assert_equal(client.getdigidollarbalance()["total"], 999)
        assert_equal(client.getbalance(), 0)
        if self.options.fee_replacement:
            self.assert_batch_transfer_finance(provider, published["txid"], miner_fee)
            self.assert_active_batch_history(client, published["txid"])
            if self.options.fee_replacement == "latest":
                self.check_batch_replacement_retirement(provider, client, lookup, published["txid"], miner_fee)
                return
            self.generatetoaddress(observer, 1, first_wallet.getnewaddress(), sync_fun=self.no_op)
            observer.setnetworkactive(True)
            self.reconnect_block_relay(2, 1)
            self.sync_blocks()
            self.wait_until(lambda: client.getdigidollarsendsession(lookup).get("txid") == original_txid)
            assert_equal(client.getdigidollarsendsession(lookup)["payment_confirmed"], True)
            assert_equal(first_wallet.getdigidollarbalance()["total"], 100)
            assert_equal(second_wallet.getdigidollarbalance()["total"], second_balance + 401)
            self.assert_batch_transfer_finance(provider, original_txid, original_fee)
            self.assert_active_batch_history(client, original_txid)
            self.check_batch_replacement_retirement(provider, client, lookup, original_txid, original_fee)
            return
        for node in active:
            node.invalidateblock(confirmation_block)
        self.wait_until(lambda: not client.getdigidollarsendsession(lookup)["payment_confirmed"])
        for node in active:
            node.reconsiderblock(confirmation_block)
        self.sync_blocks(active)
        self.wait_until(lambda: client.getdigidollarsendsession(lookup)["payment_confirmed"])
        assert_equal(client.getdigidollarsendsession(lookup)["resume_order"]["recipients"], expected_outputs)
        provider_node.setnetworkactive(True)
        self.reconnect_block_relay(0, 1)
        self.sync_blocks()
        self.assert_batch_transfer_finance(provider, published["txid"], miner_fee)

    def assert_active_batch_history(self, client, winner):
        # Wallet history retains conflicted and local variants. Exactly one
        # active send must represent the payment without a manual refresh.
        client.syncwithvalidationinterfacequeue()
        active = [row for row in client.listdigidollartxs(1000, 0)
                  if row["txid"] in self.batch_txids and (row["in_mempool"] or row["confirmations"] > 0)]
        assert_equal([row["txid"] for row in active], [winner])
        assert_equal(active[0]["category"], "send")
        assert_equal(active[0]["address"], "multiple")
        assert_equal(active[0]["amount"], -self.batch_outflow)

    def check_batch_replacement_reorg(self, provider, client, lookup, predecessor, previous_fee, model, pending_fee=None):
        block = self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())[0]
        assert predecessor in self.nodes[0].getblock(block)["tx"]
        self.wait_until(lambda: client.getdigidollarsendsession(lookup)["payment_confirmed"])
        assert_equal(client.getdigidollarsendsession(lookup)["txid"], predecessor)
        self.assert_batch_transfer_finance(provider, predecessor, previous_fee)
        self.assert_active_batch_history(client, predecessor)
        assert_equal(provider.getpaymastersafetystatus()[model]["spent_network_fee_last_day_satoshis"], previous_fee)

        self.log.info("Disconnect the confirmation and verify the provider's outstanding fee")
        for node in self.nodes:
            node.invalidateblock(block)
        self.sync_all()
        for node in self.nodes:
            assert_equal(node.getrawmempool(), [predecessor])
        self.wait_until(lambda: not client.getdigidollarsendsession(lookup)["payment_confirmed"])
        # The read-only observation sees the pool before wallet tip work
        # has necessarily persisted the post-reorg state transition.
        self.wait_until(lambda: "replacement_status" in client.resolvepaymastersession(lookup, "refresh")["allowed_actions"])
        self.assert_active_batch_history(client, predecessor)
        if pending_fee is not None:
            self.wait_until(lambda: provider.getpaymastersafetystatus()[model]["reserved_network_fee_satoshis"] == pending_fee)
            budget = provider.getpaymastersafetystatus()[model]
            assert_equal(budget["spent_network_fee_last_day_satoshis"], 0)
            assert_equal(budget["completed_last_day"], 0)
        # A disconnect alone leaves txindex on the old branch. Connect an
        # empty competing block so the next publication can prove absence.
        self.generateblock(self.nodes[0], provider.getnewaddress(), [])
        for node in self.nodes:
            node.syncwithvalidationinterfacequeue()
            self.wait_until(lambda node=node: node.getindexinfo()["txindex"]["best_block_height"] == node.getblockcount())
            assert_equal(node.getrawmempool(), [predecessor])
        if pending_fee is None:
            # Until the first signed bump the provider retains the original
            # charge and committed inputs. A preview cannot reopen that charge.
            budget = provider.getpaymastersafetystatus()[model]
            assert_equal(budget["reserved_network_fee_satoshis"], 0)
            assert_equal(budget["spent_network_fee_last_day_satoshis"], previous_fee)
            assert_equal(budget["completed_last_day"], 1)
            assert any(row["state"] == "committed" for row in provider.getpaymasterpoolinfo()["pool"])

    def publish_batch_fee_replacement(self, provider, client, lookup, predecessor, fee, *, signed_before_expiry):
        assert_equal(client.getmempoolentry(predecessor)["bip125-replaceable"], True)
        assert_equal(provider.getmempoolentry(predecessor)["bip125-replaceable"], True)
        options = {"replacement_network_fee_satoshis": fee}
        preview = client.resolvepaymastersession(lookup, "replacement_preview", options)
        assert_equal(preview["predecessor_txid"], predecessor)
        assert_equal(preview["network_fee_satoshis"], fee)
        assert_equal(preview["additional_network_fee_satoshis"], 50_000)
        assert "approval" not in preview
        approval_options = dict(options, replacement_commitment=preview["commitment"])
        expired = client.resolvepaymastersession(lookup, "replacement_approve", approval_options)
        assert_equal(client.resolvepaymastersession(lookup, "replacement_approve", approval_options), expired)
        old_request = {"replacement_approval": expired["approval"]}
        model = "restricted_sponsored" if self.options.merchant_batch else "public_sponsored"
        if signed_before_expiry:
            # The pending second approval must not hide the first final.
            retry = client.resolvepaymastersession(lookup, "replacement_publish", {"replacement_txid": predecessor})
            assert_equal(retry["txid"], predecessor)
            old_reply = provider.resolvepaymastersession(lookup, "replacement_provider_sign", old_request)
            if self.options.fee_replacement == "latest":
                self.log.info("Confirm the first replacement while the client is missing the second provider response")
                self.check_batch_replacement_reorg(provider, client, lookup, predecessor,
                                                   preview["previous_network_fee_satoshis"], model, fee)
                assert_equal(provider.resolvepaymastersession(lookup, "replacement_provider_sign", old_request), old_reply)
        before_clock_change = provider.getpaymastersafetystatus()[model]
        self.nodes[3].setmocktime(expired["expires_at"] - 1)
        assert_equal(client.resolvepaymastersession(lookup, "replacement_status")["renewal_required"], False)
        for node in self.nodes:
            node.setmocktime(expired["expires_at"])
        # A separate capacity lease for the competing voucher can expire
        # on this clock step. Check every financial field across it and the
        # entire snapshot at the same time before and after the rejected RPC.
        budget_before = provider.getpaymastersafetystatus()[model]
        assert budget_before["active_quotes"] <= before_clock_change["active_quotes"]
        assert_equal(budget_before, dict(before_clock_change, active_quotes=budget_before["active_quotes"]))
        if not signed_before_expiry:
            self.nodes[3].unloadwallet("fallback-client")
            self.nodes[3].loadwallet("fallback-client")
        status = client.resolvepaymastersession(lookup, "replacement_status")
        assert_equal(status["expires_at"], expired["expires_at"])
        assert_equal(status["renewal_required"], True)
        assert_equal(status["approved_network_fee_satoshis"], fee)
        if signed_before_expiry:
            old_response = {"replacement_provider_response": old_reply["provider_response"]}
            assert_raises_rpc_error(-4, "PAYMASTER_REPLACEMENT_APPROVAL_EXPIRED",
                                    client.resolvepaymastersession, lookup, "replacement_finalize", old_response)
        else:
            assert_raises_rpc_error(-4, "PAYMASTER_REPLACEMENT_APPROVAL_BINDING",
                                    provider.resolvepaymastersession, lookup, "replacement_provider_sign", old_request)
            assert_equal(provider.getpaymastersafetystatus()[model], budget_before)
        assert_raises_rpc_error(-4, "PAYMASTER_REPLACEMENT_APPROVAL_EXPIRED",
                                client.resolvepaymastersession, lookup, "replacement_approve", approval_options)
        assert_raises_rpc_error(-4, "PAYMASTER_REPLACEMENT_PENDING", client.resolvepaymastersession, lookup,
                                "replacement_preview", {"replacement_network_fee_satoshis": fee + 1})
        # A fresh review replaces only this pending approval. The previous
        # fee step and any witnesses already issued remain bound to it.
        renewed = client.resolvepaymastersession(lookup, "replacement_preview", options)
        assert renewed["commitment"] != preview["commitment"]
        assert_equal(renewed["predecessor_txid"], predecessor)
        renewal = dict(options, replacement_commitment=renewed["commitment"], renewal_of=renewed["renewal_of"])
        assert_raises_rpc_error(-4, "PAYMASTER_REPLACEMENT_APPROVAL_EXPIRED", client.resolvepaymastersession,
                                lookup, "replacement_approve", dict(renewal, renewal_of="aa" * 32))
        approved = client.resolvepaymastersession(lookup, "replacement_approve", renewal)
        assert_equal(client.resolvepaymastersession(lookup, "replacement_approve", renewal), approved)
        assert approved["approval"] != expired["approval"]
        assert approved["expires_at"] > expired["expires_at"]
        assert_equal(client.resolvepaymastersession(lookup, "replacement_status")["renewal_required"], False)
        replay = client.resolvepaymastersession(lookup, "replacement_preview", options)
        assert_equal(client.resolvepaymastersession(lookup, "replacement_approve",
                                                   dict(options, replacement_commitment=replay["commitment"])), approved)
        if signed_before_expiry:
            assert_raises_rpc_error(-4, "PAYMASTER_REPLACEMENT_RESPONSE_BINDING",
                                    client.resolvepaymastersession, lookup, "replacement_finalize", old_response)
        signature_options = {"replacement_approval": approved["approval"]}
        signed = provider.resolvepaymastersession(lookup, "replacement_provider_sign", signature_options)
        assert_equal(provider.resolvepaymastersession(lookup, "replacement_provider_sign", signature_options), signed)
        budget_after = provider.getpaymastersafetystatus()[model]
        assert_equal(budget_after["reserved_network_fee_satoshis"], fee)
        assert_equal(budget_after["spent_network_fee_last_day_satoshis"], 0)
        assert_equal(budget_after["completed_last_day"], 0)
        if signed_before_expiry:
            assert_equal(budget_before["reserved_network_fee_satoshis"], fee)
            assert signed["provider_response"] != old_reply["provider_response"]
            # The v1 response envelope has a version, four hashes and a
            # timestamp before the signed PSBT and a 64-byte signature after.
            psbt = slice(2 + 4 * 32 + 8, -64)
            assert bytes.fromhex(signed["provider_response"])[psbt] == bytes.fromhex(old_reply["provider_response"])[psbt]
        ready = client.resolvepaymastersession(lookup, "replacement_finalize",
                                               {"replacement_provider_response": signed["provider_response"]})
        assert_equal(client.getrawmempool(), [predecessor])
        published = client.resolvepaymastersession(lookup, "replacement_publish", {"replacement_txid": ready["txid"]})
        assert_equal(published["txid"], ready["txid"])
        assert_equal(published["relay_submitted"], True)
        return ready["txid"]

    def check_batch_replacement_retirement(self, provider, client, lookup, winner, fee):
        self.log.info("Keep RBF sources committed through 239 confirmations and retire only the winner at 240")
        node = self.nodes[0]
        model = "restricted_sponsored" if self.options.merchant_batch else "public_sponsored"
        provider.stoppaymaster({"persistent": True, "pause_setup": True})
        node.unloadwallet("cheap-provider")
        node.loadwallet("cheap-provider")
        depth = provider.gettransaction(winner)["confirmations"]
        assert_equal(depth, 1 if self.options.fee_replacement == "latest" else 2)
        self.generatetoaddress(node, 239 - depth, provider.getnewaddress())
        assert_equal(provider.gettransaction(winner)["confirmations"], 239)
        pool = provider.getpaymasterpoolinfo()["pool"]
        sources = {(row["txid"], row["vout"]) for row in pool if row["state"] == "committed"}
        assert sources, pool
        assert_raises_rpc_error(-4, "PAYMASTER_CAPITAL_RESERVED_OR_UNRESOLVED", provider.releasepaymastercapital)
        self.generatetoaddress(node, 1, provider.getnewaddress())
        for wallet in (provider, client):
            self.wait_until(lambda wallet=wallet: wallet.getdigidollarsendsession(lookup)["provider_attempts"] == 0)
            retained = wallet.getdigidollarsendsession(lookup)
            assert_equal(retained["txid"], winner)
            assert "created_at" not in retained and "updated_at" not in retained
        self.assert_active_batch_history(client, winner)
        pool = provider.getpaymasterpoolinfo()["pool"]
        spent = {(row["txid"], row["vout"]) for row in pool if row["state"] == "spent"}
        assert sources <= spent, pool
        budget = provider.getpaymastersafetystatus()[model]
        assert_equal(budget["reserved_network_fee_satoshis"], 0)
        assert_equal(budget["spent_network_fee_last_day_satoshis"], fee)
        assert_equal(budget["completed_last_day"], 1)
        preview = provider.releasepaymastercapital()
        assert preview["pool_entries"] > 0
        assert_equal(preview["dgb_satoshis"], sum(row["dgb_satoshis"] for row in pool if row["state"] == "available"))
        released = provider.releasepaymastercapital({"execute": True, "plan_id": preview["plan_id"]})
        assert_equal(released, dict(preview, executed=True))
        assert_equal(provider.releasepaymastercapital()["pool_entries"], 0)
        self.assert_batch_transfer_finance(provider, winner, fee)

    def prepare_batch_conflict(self, client, selected_inputs=None):
        self.log.info("Sign an independent DD transfer before reserving the batch inputs")
        # The standby wallet owns an ordinary DGB coin. Neither signature
        # touches a provider reserve or a Paymaster-authorized input.
        standby = self.nodes[1].get_wallet_rpc("standby-provider")
        coins = client.listdigidollarunspent()
        if self.options.partial_conflict:
            token, other = sorted(coins, key=lambda coin: coin["amount"])
        else:
            token, = coins
            other = None
        if selected_inputs is not None:
            assert_equal(selected_inputs, [{"txid": coin["txid"], "vout": coin["vout"]} for coin in coins])
        else:
            # Automatic selection needs both inputs to pay the 501-cent batch.
            assert other["amount"] < 501
        funding, = [coin for coin in standby.listunspent() if coin["amount"] == 3]
        destination = client
        if self.options.external_conflict:
            assert self.options.partial_conflict
            self.nodes[1].createwallet("conflict-payee", descriptors=True)
            destination = self.nodes[1].get_wallet_rpc("conflict-payee")
            self.external_receipt = token["amount"]
        data, version = base58_to_byte(destination.getdigidollaraddress())
        assert_equal((version, data[0], len(data)), (0xa3, 0xa4, 33))
        change = address_to_scriptpubkey(standby.getnewaddress(address_type="bech32m"))
        tx = CTransaction()
        tx.nVersion = 0x02000770
        tx.vin = [CTxIn(COutPoint(int(coin["txid"], 16), coin["vout"])) for coin in (token, funding)]
        tx.vout = [
            CTxOut(0, CScript([OP_1, data[1:]])),
            CTxOut(int(funding["amount"] * COIN) - 10_000_000, change),
            CTxOut(0, CScript([OP_RETURN, b"DD", CScriptNum(2), CScriptNum(token["amount"])])),
        ]
        partial = client.signrawtransactionwithwallet(tx.serialize().hex(), [], "DEFAULT")
        assert_equal(partial["complete"], False)
        signed = standby.signrawtransactionwithwallet(partial["hex"], [], "DEFAULT")
        assert signed["complete"], signed
        admission, = client.testmempoolaccept([signed["hex"]], 0)
        assert admission["allowed"], admission
        expected = other["amount"] if self.options.external_conflict else sum(coin["amount"] for coin in coins)
        return signed["hex"], admission["txid"], other, expected

    @staticmethod
    def survivor_is_spendable(client, other):
        return any(coin["txid"] == other["txid"] and coin["vout"] == other["vout"] and
                   coin["amount"] == other["amount"] and coin["spendable"] for coin in client.listdigidollarunspent())

    def mine_partial_conflict(self, provider, client, lookup, competing_transfer, service_fee):
        node = self.nodes[0]
        raw, txid, other, _ = competing_transfer
        block = self.generateblock(node, provider.getnewaddress(), [raw])["hash"]
        assert txid in node.getblock(block)["tx"]
        provider.stoppaymaster({"persistent": True, "pause_setup": True})
        self.generatetoaddress(node, 238, provider.getnewaddress())
        assert_equal(client.gettransaction(txid)["confirmations"], 239)
        if other:
            assert node.gettxout(other["txid"], other["vout"]) is not None
        self.wait_until(lambda: client.getdigidollarsendsession(lookup)["session_state"] == "CONFLICTED")
        retained = client.getdigidollarsendsession(lookup)
        assert_equal(retained["provider_attempts"], 1)
        assert_equal(retained["payment_confirmed"], False)
        if other:
            assert not self.survivor_is_spendable(client, other)
        assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], service_fee)
        if other and self.options.fee_replacement == "conflict-after":
            assert client.lockunspent(False, [{"txid": other["txid"], "vout": other["vout"]}], True)

    def check_client_conflict_closed(self, client, lookup, competing_transfer, service_fee):
        _, txid, other, total = competing_transfer
        assert_equal(client.gettransaction(txid)["confirmations"], 240)
        if self.options.external_conflict:
            payee = self.nodes[1].get_wallet_rpc("conflict-payee")
            assert_equal(payee.getdigidollarbalance()["total"], self.external_receipt)
        self.wait_until(lambda: client.getdigidollarsendsession(lookup)["provider_attempts"] == 0)
        node = self.nodes[3]
        for reloaded in (False, True):
            if reloaded:
                node.unloadwallet("fallback-client")
                node.loadwallet("fallback-client")
            closed = client.getdigidollarsendsession(lookup)
            assert_equal(closed["session_state"], "CONFLICTED")
            assert_equal(closed["payment_confirmed"], False)
            assert_equal(closed["provider_attempts"], 0)
            assert_equal(client.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], service_fee)
            if other and self.options.fee_replacement == "conflict-after":
                assert not self.survivor_is_spendable(client, other)
                if not reloaded:
                    continue
                assert client.lockunspent(True, [{"txid": other["txid"], "vout": other["vout"]}])
            if other:
                assert self.survivor_is_spendable(client, other)
            assert_equal(client.getdigidollarbalance()["total"], total)
            assert_equal(client.gettransaction(txid)["confirmations"], 240)

    def check_batch_replacement_conflict(self, provider, client, lookup, competing_transfer, latest, original_fee, fee):
        node = self.nodes[0]
        model = "restricted_sponsored" if self.options.merchant_batch else "public_sponsored"
        committed = self.options.fee_replacement == "conflict-after"
        sources = {(row["txid"], row["vout"]) for row in self.reserved_operational_entries(provider)}
        assert sources
        if committed:
            self.log.info("Confirm and account for the last replacement before disconnecting its block")
            block = self.generatetoaddress(node, 1, provider.getnewaddress())[0]
            assert latest in node.getblock(block)["tx"]
            self.wait_until(lambda: client.getdigidollarsendsession(lookup)["payment_confirmed"])
            self.assert_batch_transfer_finance(provider, latest, fee)
            for peer in self.nodes:
                peer.invalidateblock(block)
            self.sync_all()
            assert_equal(node.getrawmempool(), [latest])

        self.log.info("Keep all RBF sources and the highest authorized fee protected through 239 confirmations")
        self.mine_partial_conflict(provider, client, lookup, competing_transfer, 0)
        pool = provider.getpaymasterpoolinfo()["pool"]
        expected = "committed" if committed else "reserved"
        assert sources <= {(row["txid"], row["vout"]) for row in pool if row["state"] == expected}, pool
        budget = provider.getpaymastersafetystatus()[model]
        assert_equal(budget["reserved_network_fee_satoshis"], fee)
        assert_equal(budget["spent_network_fee_last_day_satoshis"], 0)
        # A provider-first signature still awaits its first payment. After a
        # disconnected commit the restored budget hold prevents release.
        gate = "PAYMASTER_CAPITAL_RESERVED" if committed else "PAYMASTER_CAPITAL_OPEN_PAYMENTS"
        assert_raises_rpc_error(-4, gate, provider.releasepaymastercapital)

        self.log.info("At 240 confirmations retire the conflict without recording a recipient payment")
        self.generatetoaddress(node, 1, provider.getnewaddress())
        self.check_client_conflict_closed(client, lookup, competing_transfer, 0)
        self.wait_until(lambda: provider.getpaymastersafetystatus()[model]["reserved_network_fee_satoshis"] == 0)
        session = provider.getdigidollarsendsession(lookup)
        assert_equal(session["session_state"], "CONFLICTED")
        assert_equal(session["provider_attempts"], 0 if committed else 1)
        assert_equal(client.getdigidollarsendsession(lookup)["payment_confirmed"], False)
        pool = provider.getpaymasterpoolinfo()["pool"]
        assert sources <= {(row["txid"], row["vout"]) for row in pool if row["state"] == "available"}, pool
        assert all(row["state"] == "released" for row in pool if row["txid"] == latest)
        budget = provider.getpaymastersafetystatus()[model]
        assert_equal(budget["spent_network_fee_last_day_satoshis"], fee if committed else original_fee)
        assert_equal(budget["completed_last_day"], 1)
        finance = provider.getpaymasterfinancestatus({"period": "all", "include_events": True})
        assert_equal(finance["successful_transfers"], 0)
        assert_equal(finance[model + "_transfers"], 0)
        if not committed:
            assert not any(event["kind"] == "transfer" for event in finance["events"])
        assert provider.releasepaymastercapital()["pool_entries"] >= len(sources)

    def batch_funding_class(self, service_fee):
        if service_fee:
            return "user_paid"
        return "restricted_sponsored" if self.options.merchant_batch else "public_sponsored"

    def assert_batch_transfer_finance(self, provider, txid, miner_fee, service_fee=0):
        classification = self.batch_funding_class(service_fee) + "_transfers"

        def exact_finance():
            finance = provider.getpaymasterfinancestatus({"period": "all", "include_events": True})
            events = [entry for entry in finance["events"] if entry["transaction_id"] == txid]
            if finance[classification] != 1 or not events:
                return False
            assert_equal(len(events), 1)
            assert_equal(events[0]["dgb_cost_satoshis"], miner_fee)
            assert_equal(events[0]["dd_income_cents"], service_fee)
            return True

        self.wait_until(exact_finance)

    def estimated_single_quote(self, provider, client, provider_id, address, batch_options):
        single = {
            "address": address, "amount_cents": 501,
            "request_id": "550e8400-e29b-41d4-a716-446655442503",
            "signing_order": batch_options["signing_order"], "offer_id": batch_options["offer_id"],
            "maximum_paymaster_fee_cents": 0,
            "selected_inputs": [{"txid": entry["txid"], "vout": entry["vout"]}
                                for entry in client.listdigidollarunspent()],
        }
        terms = {}

        def have_quote():
            terms.update(client.requestpaymasterquote(provider_id, single))
            if terms.get("authorization_commitment"):
                return True
            progress = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
            assert_equal(progress.get("rejected", False), False)
            return False

        self.wait_until(have_quote)
        assert_equal(terms["user_total_cents"], 501)
        assert_equal(terms["service_fee_cents"], 0)
        fee = int(client.decodepsbt(terms["psbt"])["fee"] * 100_000_000)
        closed = client.resolvepaymastersession({"session_id": terms["session_id"]}, "abandon_unsigned")
        assert_equal(closed["unsigned_closed"], True)
        return fee

    def run_test(self):
        cheap_node, standby_node, _, client_node = self.nodes

        self.log.info("Create two providers, two contending clients and a recipient")
        cheap_node.createwallet(
            wallet_name="cheap-provider", descriptors=True,
            load_on_startup=True)
        standby_node.createwallet(
            wallet_name="standby-provider", descriptors=True,
            load_on_startup=True)
        for name in ("blocking-client", "fallback-client", "recipient"):
            client_node.createwallet(
                wallet_name=name, descriptors=True, load_on_startup=True)

        cheap = cheap_node.get_wallet_rpc("cheap-provider")
        standby = standby_node.get_wallet_rpc("standby-provider")
        blocking = client_node.get_wallet_rpc("blocking-client")
        fallback_client = client_node.get_wallet_rpc("fallback-client")
        recipient = client_node.get_wallet_rpc("recipient")
        cheap_cli = cheap_node.cli("-rpcwallet=cheap-provider")
        standby_cli = standby_node.cli("-rpcwallet=standby-provider")

        self.log.info("Fund all wallets while both clients remain DGB-less")
        self.generatetoaddress(
            cheap_node, 110, cheap.getnewaddress(address_type="bech32m"))
        self.sync_blocks()
        for node in self.nodes:
            node.setmockoracleprice(500_000)

        cheap.sendtoaddress(
            standby.getnewaddress(address_type="bech32m"), 3)
        self.generatetoaddress(cheap_node, 1, cheap.getnewaddress())
        self.sync_blocks()

        minted = cheap.mintdigidollar(8_000, 0)
        assert_equal(minted["dd_minted"], 8_000)
        self.generatetoaddress(cheap_node, 1, cheap.getnewaddress())
        self.sync_blocks()
        cheaper_replacement = self.options.provider_first and self.options.exact_fee_inputs
        client_amounts = [1_500]
        if self.options.partial_conflict:
            if self.options.fee_replacement in ("conflict-before", "conflict-after"):
                client_amounts = [700, 800]
            else:
                assert self.options.sendmany_rpc and self.options.paid_batch
                client_amounts = [300, 400]
        elif self.options.exact_fee_inputs:
            if cheaper_replacement:
                assert not self.options.sponsored and not self.options.lose_provider_response
                client_amounts = [510, 503]
            else:
                assert self.options.sendmany_rpc and self.options.paid_batch
                client_amounts = [504]
        funding = [(standby, 2_000), (blocking, 1_500)]
        funding.extend((fallback_client, amount) for amount in client_amounts)
        for wallet, amount in funding:
            transfer = cheap.senddigidollar(
                wallet.getdigidollaraddress(), amount)
            assert_equal(len(transfer["txid"]), 64)
            self.generatetoaddress(cheap_node, 1, cheap.getnewaddress())
            self.sync_blocks()
        assert_equal(blocking.getbalance(), 0)
        assert_equal(fallback_client.getbalance(), 0)

        for client in (blocking, fallback_client):
            client.setpaymasterclientsafetypolicy({
                "maximum_service_fee_per_transaction_cents": 100,
                "maximum_service_fee_per_day_cents": 10_000,
            })

        batch_payment = self.options.sponsored_batch or self.options.merchant_batch or self.options.sendmany_rpc
        merchant_offer = self.options.merchant_voucher_offer or self.options.merchant_voucher_payment or self.options.merchant_batch
        merchant_scope = "merchant_discount" if self.options.merchant_discount_payment else "merchant_voucher" if merchant_offer else None
        cheap_identity = self.configure_provider(
            cheap, cheap_cli, "Capacity-limited cheap provider", 200 if self.options.merchant_discount_payment or cheaper_replacement else 50,
            operational_slots=3 if self.options.estimate_network_fee else 2 if self.options.merchant_batch else 1,
            sponsored=self.options.sponsored or (batch_payment and not self.options.paid_batch and not self.options.merchant_discount_payment),
            merchant_scope=merchant_scope,
            estimate_network_fee=self.options.estimate_network_fee)
        if not batch_payment:
            standby_identity = self.configure_provider(
                standby, standby_cli, "Standby provider", 50 if cheaper_replacement else 200,
                operational_slots=2, sponsored=self.options.sponsored)
        self.sync_mempools()
        self.generatetoaddress(cheap_node, 1, cheap.getnewaddress())
        self.sync_blocks()

        assert_equal(cheap.startpaymaster()["ready"], True)
        if self.options.sendmany_rpc:
            self.sendmany_payment(cheap, fallback_client, recipient, standby, cheap_identity["provider_id"], blocking)
            return
        if batch_payment:
            self.sponsored_batch_payment(cheap, fallback_client, recipient, blocking, cheap_identity["provider_id"])
            return

        assert_equal(standby.startpaymaster()["ready"], True)
        provider_ids = {
            cheap_identity["provider_id"],
            standby_identity["provider_id"],
        }
        self.wait_until(lambda: {
            entry["provider_id"] for entry in client_node.listpaymasters()
        }.issuperset(provider_ids))

        if merchant_scope:
            merchant_id = cheap_identity["provider_id"]
            invoice = {
                "commitment": "ab" * 32,
                "address": recipient.getdigidollaraddress(),
                "amount_cents": 500,
                "maximum_network_fee_satoshis": 10_000_000,
                "expires_in": 600,
                "label": "Merchant + invoice",
            }
            if self.options.merchant_discount_payment:
                invoice["maximum_service_fee_cents"] = 5
                assert_raises_rpc_error(-4, "PAYMASTER_MERCHANT_VOUCHER_FEE", cheap.issuemerchantpaymastervoucher,
                                        dict(invoice, maximum_service_fee_cents=4))
            first = cheap_cli.issuemerchantpaymastervoucher(invoice)
            second = cheap.issuemerchantpaymastervoucher(invoice)
            assert_equal(first["provider_id"], merchant_id)
            assert_equal(second["provider_id"], merchant_id)
            assert first["voucher"] != second["voucher"]
            assert invoice["commitment"] in first["voucher"]
            assert first["voucher"] not in first["invoice_uri"]
            assert_raises_rpc_error(-4, "PAYMASTER_MERCHANT_VOUCHER_POLICY", standby.issuemerchantpaymastervoucher, invoice)
            assert_raises_rpc_error(-4, "PAYMASTER_MERCHANT_VOUCHER_FEE", cheap.issuemerchantpaymastervoucher,
                                    dict(invoice, maximum_network_fee_satoshis=20_000_001))
            assert merchant_id not in {offer["provider_id"] for offer in fallback_client.getpaymasteroffers(500)}
            assert all(first["voucher"] not in str(entry) for entry in client_node.listpaymasters())
            if self.options.merchant_voucher_payment or self.options.merchant_discount_payment:
                self.merchant_voucher_payment(cheap, fallback_client, recipient, merchant_id, invoice, first)
            return

        if self.options.provider_first:
            self.wait_until(lambda: {offer["provider_id"] for offer in fallback_client.getpaymasteroffers(500)}.issuperset(provider_ids))
            self.provider_first_failover((cheap, standby), fallback_client, recipient,
                                         (cheap_identity["provider_id"], standby_identity["provider_id"]), cheaper_replacement)
            return

        recipient_address = recipient.getdigidollaraddress()
        self.log.info("First client reserves the cheap provider's only slot")
        blocking_request = "550e8400-e29b-41d4-a716-446655442101"
        blocking_options, blocking_quote, blocking_send = self.wait_for_quote(
            blocking, cheap, recipient_address, blocking_request,
            cheap_identity["provider_id"])
        blocking_inputs = blocking.resolvepaymastersession(
            {"request_id": blocking_request}, "refresh"
        )["session"]["reserved_user_inputs"]
        assert blocking_inputs
        cheap_reserved = self.reserved_operational_entries(cheap)
        assert_equal(len(cheap_reserved), 2)
        assert_equal(
            {entry["asset"] for entry in cheap_reserved},
            {"dgb", "dd_carrier"})
        assert_equal(self.reserved_operational_entries(standby), [])

        self.log.info("Second client falls back without changing reserved DD inputs")
        fallback_request = "550e8400-e29b-41d4-a716-446655442102"
        fallback_options = {
            "fee_mode": "paymaster",
            "request_id": fallback_request,
            "maximum_paymaster_fee_cents": 100,
            "privacy": "standard",
            "selection": "lowest_total_cost",
            "maximum_provider_attempts": 2,
        }

        def fallback_send():
            return fallback_client.senddigidollar(
                recipient_address, 1_000, "", 0, None, "cents", fallback_options)

        first_attempt = fallback_send()
        assert_equal(first_attempt["reserved_user_inputs"], [])
        assert_equal(first_attempt["provider_attempts"], 0)

        def fallback_inputs_reserved():
            candidate = fallback_send()
            if candidate["reserved_user_inputs"]:
                return True
            response = wait_for_paymaster_idle(self, cheap.processpaymasterrequests)
            if response["processed"]:
                assert_equal(response["message_type"], "capacity")
                assert_equal(response["queued"], True)
            return False

        self.wait_until(fallback_inputs_reserved)
        lookup = {"request_id": fallback_request}
        before_fallback = fallback_client.resolvepaymastersession(
            lookup, "refresh")
        original_inputs = before_fallback["session"]["reserved_user_inputs"]
        assert_equal(before_fallback["attempt"]["provider_id"], cheap_identity["provider_id"])
        assert original_inputs
        assert_equal(before_fallback["session"]["provider_attempts"], 1)

        abandoned_attempt = fallback_client.resolvepaymastersession(
            lookup, "fallback")
        assert_equal(abandoned_attempt["attempt"]["attempt_state"], "REJECTED")
        assert_equal(abandoned_attempt["artifact"], "none")
        assert "refresh" in abandoned_attempt["allowed_actions"]
        assert "fallback" not in abandoned_attempt["allowed_actions"]
        assert_equal(abandoned_attempt["recovery"], None)
        assert_equal(
            abandoned_attempt["session"]["session_state"],
            "INPUTS_RESERVED")
        assert_equal(
            abandoned_attempt["session"]["reserved_user_inputs"],
            original_inputs)

        # Fallback itself releases the old operation's transport lease.
        self.wait_until(lambda: not any(
            peer["connection_type"] == "paymaster"
            for peer in client_node.getpeerinfo()
        ))

        capacity_seen = False
        standby_quote = {}

        def standby_quote_ready():
            nonlocal capacity_seen, standby_quote
            candidate = fallback_send()
            if "provider_id" in candidate:
                assert_equal(candidate["provider_id"], standby_identity["provider_id"])
            response = wait_for_paymaster_idle(self, standby.processpaymasterrequests)
            if not response["processed"]:
                return False
            assert_equal(response["queued"], True)
            if response["message_type"] == "capacity":
                capacity_seen = True
                return False
            assert_equal(response["message_type"], "quote")
            assert_equal(response["request_id"], fallback_request)
            standby_quote = response
            return True

        self.wait_until(standby_quote_ready)
        assert_equal(capacity_seen, True)
        assert_equal(
            standby_quote["provider_id"], standby_identity["provider_id"])
        after_fallback = fallback_client.resolvepaymastersession(
            lookup, "refresh")
        assert_equal(after_fallback["session"]["provider_attempts"], 2)
        assert_equal(
            after_fallback["session"]["reserved_user_inputs"],
            original_inputs)
        assert_equal(len(self.reserved_operational_entries(cheap)), 2)
        assert_equal(len(self.reserved_operational_entries(standby)), 2)

        self.log.info("Signing closes the ordinary provider-fallback boundary")
        authorized = self.authorize(
            standby, fallback_options, fallback_send)
        assert_equal(
            authorized["provider_id"], standby_identity["provider_id"])
        signed_snapshot = fallback_client.resolvepaymastersession(
            lookup, "refresh")
        assert_equal(signed_snapshot["artifact"], "user_psbt")
        assert "fallback" not in signed_snapshot["allowed_actions"]
        # The RPC rejects actions outside the authoritative action set before
        # the store's independent no-fallback-after-signing guard is reached.
        assert_raises_rpc_error(
            -4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
            fallback_client.resolvepaymastersession, lookup, "fallback")
        assert_equal(fallback_client.resolvepaymastersession(
            lookup, "refresh"), signed_snapshot)

        commit = {}

        def submit_ready():
            nonlocal commit
            commit = wait_for_paymaster_idle(self, standby.processpaymastersubmits)
            if commit["processed"]:
                return True
            fallback_send()
            return False

        self.wait_until(submit_ready)
        assert_equal(commit["queued"], True)
        assert_equal(commit["request_id"], fallback_request)
        assert_equal(commit["provider_id"], standby_identity["provider_id"])
        txid = commit["txid"]
        assert_equal(set(standby_node.getrawmempool()), {txid})

        result = {}

        def result_ready():
            nonlocal result
            result = fallback_client.processpaymasterresult(fallback_request)
            return result["processed"]

        self.wait_until(result_ready)
        assert_equal(result["txid"], txid)
        assert_equal(result["provider_id"], standby_identity["provider_id"])
        assert_equal(result["service_fee_cents"], 20)
        self.wait_until(lambda: all(
            txid in node.getrawmempool() for node in self.nodes))
        self.generatetoaddress(standby_node, 1, standby.getnewaddress())
        self.sync_blocks()
        self.wait_until(
            lambda: recipient.getdigidollarbalance()["total"] == 1_000)
        assert_equal(fallback_client.getdigidollarbalance()["total"], 480)
        assert_equal(fallback_client.getbalance(), 0)

        self.log.info("Cancel a payment whose signature could not leave the wallet")
        blocking_terms = blocking_send()
        assert_equal(blocking_terms["authorization_required"], True)
        cheap_node.setnetworkactive(False)
        original_endpoint = f"127.0.0.1:{p2p_port(0)}"
        self.wait_until(lambda: not cheap_node.getpeerinfo() and all(
            peer["addr"] != original_endpoint
            for node in (standby_node, client_node) for peer in node.getpeerinfo()
        ))
        blocking_options["authorization_commitment"] = blocking_terms["authorization_commitment"]
        try:
            assert "psbt" not in blocking_send()
        except JSONRPCException as exc:
            assert exc.error["message"].startswith((
                "PAYMASTER_PROXY_OR_ENDPOINT_UNREACHABLE",
                "PAYMASTER_DIRECT_CONNECTION_FAILED",
                "PAYMASTER_DIRECT_WAIT_EXPIRED",
                "PAYMASTER_DIRECT_CANCELED",
            )), exc
        local_lookup = {"request_id": blocking_request}
        pending = blocking.resolvepaymastersession(local_lookup, "refresh")
        assert_equal(pending["session"]["pending_phase"], "CLIENT_SIGNATURE_LOCAL")
        assert_equal(pending["artifact"], "user_psbt")
        assert_equal(pending["session"]["reserved_user_inputs"], blocking_inputs)
        assert_equal(blocking.getpaymasterclientsafetystatus()["active_reservations"], 1)
        assert "abandon_unsigned" in pending["allowed_actions"], pending
        assert "cancel_to_self" not in pending["allowed_actions"], pending
        assert "psbt" not in pending
        assert "psbt" not in pending["session"]
        assert "psbt" not in blocking.getdigidollarsendsession(local_lookup)
        assert_raises_rpc_error(-4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
                                blocking.resolvepaymastersession, local_lookup, "cancel_to_self")
        abandoned_session = blocking.resolvepaymastersession(local_lookup, "abandon_unsigned")
        assert_equal(abandoned_session["session"]["session_state"], "FAILED")
        assert_equal(abandoned_session["session"]["final"], True)
        assert_equal(abandoned_session["artifact"], "none")
        assert_equal(abandoned_session["unsigned_closed"], True)
        assert_equal(abandoned_session["allowed_actions"], ["refresh"])
        assert_equal(
            abandoned_session["session"]["reserved_user_inputs"],
            blocking_inputs)
        assert_equal(
            blocking.getpaymasterclientsafetystatus()["active_reservations"],
            0)
        assert_equal(blocking.getdigidollarbalance()["total"], 1_500)
        assert_equal(blocking.getpaymasterclientsafetystatus()["spent_service_fee_last_day_cents"], 0)
        assert_equal(len(self.reserved_operational_entries(cheap)), 2)
        cheap_node.setnetworkactive(True)
        self.reconnect_block_relay(1, 0)
        canceled = cheap.cancelpaymasterquote(blocking_quote["attempt_id"])
        assert_equal(canceled["attempt_state"], "REJECTED")
        assert_equal(len(self.reserved_operational_entries(cheap)), 2)
        assert_equal(cheap.getpaymastersafetystatus()["user_paid"]["reserved_network_fee_satoshis"], 0)

        self.log.info("Release provider capital only after the signed capacity promise expires")
        mocktime = canceled["expires_at"] + self.policy(50)["quote_ttl"] + 1
        for node in self.nodes:
            node.setmocktime(mocktime)
        canceled = cheap.cancelpaymasterquote(blocking_quote["attempt_id"])
        assert_equal(canceled["attempt_state"], "REJECTED")
        assert_equal(self.reserved_operational_entries(cheap), [])

        cheap_finance = cheap.getpaymasterfinancestatus({"period": "all"})
        assert_equal(cheap_finance["successful_transfers"], 0)
        assert_equal(cheap_finance["service_fee_income_cents"], 0)
        self.wait_until(lambda: standby.getpaymasterfinancestatus({
            "period": "all",
        })["successful_transfers"] == 1)
        standby_finance = standby.getpaymasterfinancestatus({
            "period": "all",
            "include_events": True,
            "limit": 10,
        })
        assert_equal(standby_finance["successful_transfers"], 1)
        assert_equal(standby_finance["service_fee_income_cents"], 20)
        transfer_events = [
            event for event in standby_finance["events"]
            if event["kind"] == "transfer"
        ]
        assert_equal(len(transfer_events), 1)
        assert_equal(transfer_events[0]["transaction_id"], txid)
        assert_equal(transfer_events[0]["state"], "confirmed")

        # A previous Direct connection can leave an expired capacity request in
        # the provider inbox. Finish that work before issuing the next request.
        self.wait_until(lambda: not wait_for_paymaster_idle(
            self, cheap.processpaymasterrequests)["processed"])
        self.check_signed_provider_outage(cheap, standby, blocking, recipient,
                                          cheap_identity["provider_id"], standby_identity["provider_id"],
                                          mocktime)


if __name__ == "__main__":
    PaymasterFailoverTest().main()
