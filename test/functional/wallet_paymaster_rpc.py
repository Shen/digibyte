#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Direct contract tests for Paymaster wallet RPCs.

The broad provider scenario proves the complete product flow.  This file keeps
the public RPC boundaries independently testable, especially preview binding,
idempotency, redacted reservation output, and atomic release semantics.
"""

import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hmac
import http.client
import json
import sqlite3
from decimal import Decimal
import time
from urllib.parse import quote, urlsplit

from test_framework.paymaster import (
    PaymasterFunctionalHarness,
    assert_session_unchanged,
    assert_snapshot_equal,
    confirm_pool_preparation,
    default_liquidity_policy,
    paymaster_node_args,
    provider_safety_policy,
    value_snapshot,
    wait_for_paymaster_idle,
)
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import (
    assert_equal,
    assert_raises_rpc_error,
    get_rpc_proxy,
    rpc_url,
    str_to_b64str,
    try_rpc,
)


class PaymasterRPCContractsTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [
            paymaster_node_args(provider_node=0),
            paymaster_node_args(),
        ]

        # These credentials authorize only read RPCs on disposable regtest wallets.
        self.reader_password = "paymaster-reader-test-password"
        salt = "paymaster-rpc-test-salt"
        password_hash = hmac.new(
            salt.encode(), self.reader_password.encode(), "sha256").hexdigest()
        self.extra_args[0] += [
            f"-rpcauth=paymaster_reader:{salt}${password_hash}",
            "-rpcwhitelist=paymaster_reader:getpaymasterinfo",
            "-rpcwhitelistdefault=0",
        ]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)
        parser.add_argument("--client-preparation-only", action="store_true",
                            help="Run capability, failed-preparation and paused-provider cancellation contracts only")
        parser.add_argument("--client-protection-only", action="store_true",
                            help="Run percentage-cap persistence, RPC/CLI and pre-signature checks only")
        parser.add_argument("--legacy-client-policy-only", action="store_true",
                            help="Run authentic v1 client-policy reload and upgrade through RPC and CLI only")
        parser.add_argument("--reserved-capacity-only", action="store_true",
                            help="Run automatic admission, drain and refill checks for reserved payment slots")
        parser.add_argument("--offer-models-only", action="store_true",
                            help="Run dual-model previews and diagnostic fee rejections through RPC and CLI only")
        parser.add_argument("--restricted-disabled-only", action="store_true",
                            help="Run disabled Restricted RPC/CLI contracts without executing payments")

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def check_rpc_access(self, provider, client, recipient_wallet):
        self.log.info("HTTP authentication and method whitelists protect Paymaster RPCs")
        node = self.nodes[0]
        # --usecli deliberately leaves node.url unset. Authentication and real
        # JSON-RPC batches still require HTTP, with the same fixture endpoint.
        url = urlsplit(node.url or rpc_url(node.datadir_path, node.index, node.chain, node.rpchost))
        path = "/wallet/" + quote("provider", safe="")

        def request(payload, credentials):
            headers = {"Content-Type": "application/json"}
            if credentials is not None:
                headers["Authorization"] = "Basic " + str_to_b64str(credentials)
            connection = http.client.HTTPConnection(
                url.hostname, url.port, timeout=10 * self.options.timeout_factor)
            try:
                connection.request("POST", path, json.dumps(payload), headers)
                response = connection.getresponse()
                return response.status, response.read()
            finally:
                connection.close()

        reader = f"paymaster_reader:{self.reader_password}"
        allowed = {"id": 1, "method": "getpaymasterinfo", "params": []}
        status, body = request(allowed, reader)
        assert_equal(status, 200)
        assert_equal(json.loads(body)["result"]["provider_id"],
                     provider.getpaymasterinfo()["provider_id"])
        before = value_snapshot(self.nodes[0], provider, client, recipient_wallet)
        info_before = provider.getpaymasterinfo()
        # Test positional and named dispatch, including signing and withdrawal.
        calls = [
            ("startpaymaster", []),
            ("setpaymasterenabled", {"enabled": False}),
            ("setpaymastersafetypolicy", {
                "policy": provider_safety_policy(["user_paid"])}),
            ("walletprocesspaymasterpsbt", {"psbt": "not-a-psbt"}),
            ("withdrawpaymastercarrier", {"options": {"mode": "all_excess"}}),
        ]
        for method, params in calls:
            denied = {"id": 2, "method": method, "params": params}
            for credentials, expected in (
                    (None, 401), (reader + "-wrong", 401), (reader, 403)):
                assert_equal(request(denied, credentials)[0], expected)
            # A permitted sibling in a batch must not authorize the denied call.
            assert_equal(request([allowed, denied], reader)[0], 403)
        assert_equal(provider.getpaymasterinfo(), info_before)
        assert_snapshot_equal(
            before, value_snapshot(self.nodes[0], provider, client, recipient_wallet))

    def check_legacy_client_policy(self):
        self.log.info("Authentic v1 client limits remain readable and explicitly upgrade through RPC and CLI")
        node = self.nodes[1]
        key = b"\x0epmclientsafety"
        limits = {"maximum_service_fee_per_transaction_cents": 100,
                  "maximum_service_fee_per_day_cents": 1000}
        for use_cli in (False, True):
            name = "legacy_cli" if use_cli else "legacy_rpc"
            node.createwallet(wallet_name=name, descriptors=True, load_on_startup=False)
            client = node.get_wallet_rpc(name)
            client.setpaymasterclientsafetypolicy(limits)
            client.unloadwallet()
            path = node.wallets_path / name / "wallet.dat"
            # Modify only an unloaded disposable test wallet. This is the exact
            # pre-percentage layout, not a v2 record with an omitted JSON field.
            # SQLite's transaction context does not close the Windows file handle.
            with closing(sqlite3.connect(path)) as database, database:
                encoded = database.execute("SELECT value FROM main WHERE key=?", (key,)).fetchone()[0]
                assert_equal(encoded[:2], b"\x02\x00")
                assert_equal(len(encoded), 30)
                database.execute("UPDATE main SET value=? WHERE key=?", (b"\x01\x00" + encoded[2:-4], key))
            node.loadwallet(name)
            api = node.cli(f"-rpcwallet={name}") if use_cli else node.get_wallet_rpc(name)
            status = api.getpaymasterclientsafetystatus()
            assert_equal(status["configured"], True)
            assert_equal(status["policy"]["maximum_service_fee_per_transaction_cents"], 100)
            assert_equal(status["policy"]["maximum_service_fee_per_day_cents"], 1000)
            assert "maximum_service_fee_bps" not in status["policy"]
            assert_equal(api.getpaymasteroffers(100), [])
            saved = api.setpaymasterclientsafetypolicy({**limits, "maximum_service_fee_bps": 100})
            assert_equal(saved["maximum_service_fee_bps"], 100)
            assert_equal(api.setpaymasterclientsafetypolicy(limits)["maximum_service_fee_bps"], 100)
            node.get_wallet_rpc(name).unloadwallet()
            with closing(sqlite3.connect(path)) as database:
                encoded = database.execute("SELECT value FROM main WHERE key=?", (key,)).fetchone()[0]
                assert_equal(encoded[:2], b"\x02\x00")
                assert_equal(len(encoded), 30)
            node.loadwallet(name)
            assert_equal(api.getpaymasterclientsafetystatus()["policy"]["maximum_service_fee_bps"], 100)

    def check_client_percentage_protection(self, harness, provider, client):
        self.log.info("Client percentage approval is preserved and enforced through RPC and CLI")
        client_cli = self.nodes[1].cli("-rpcwallet=client")
        recipient = provider.getdigidollaraddress()
        policy = {"maximum_service_fee_per_transaction_cents": 100,
                  "maximum_service_fee_per_day_cents": 1000}
        assert "maximum_service_fee_bps" not in client.getpaymasterclientsafetystatus()["policy"]
        provider.startpaymaster()
        self.wait_until(lambda: len(client.getpaymasteroffers(100)) > 0)
        reservations = client.listpaymasterreservations()
        for api in (client, client_cli):
            for invalid in (-1, 10001, 0.5, None):
                assert_raises_rpc_error(-8, "maximum_service_fee_bps", api.setpaymasterclientsafetypolicy,
                                       {**policy, "maximum_service_fee_bps": invalid})
            saved = api.setpaymasterclientsafetypolicy({**policy, "maximum_service_fee_bps": 100})
            assert_equal(saved["maximum_service_fee_bps"], 100)
            assert_equal(api.setpaymasterclientsafetypolicy(policy)["maximum_service_fee_bps"], 100)
            assert_equal(api.getpaymasteroffers(100), [])  # Provider charges 19%.
            assert_equal(api.getpaymasteroffers(119, {"subtract_paymaster_fee_from_amount": True}), [])
            options = {"fee_mode": "paymaster", "prepare_only": True,
                       "request_id": "550e8400-e29b-41d4-a716-446655449300",
                       "maximum_paymaster_fee_cents": 100}
            assert_raises_rpc_error(-4, "PAYMASTER_CLIENT_PERCENTAGE_FEE_LIMIT_EXCEEDED",
                                   api.senddigidollar, recipient, 100, "", 0, None, "cents", options)
            assert_equal(api.listpaymasterreservations(), reservations)
        client.setpaymasterclientsafetypolicy({**policy, "maximum_service_fee_bps": 1900})
        offer = client.getpaymasteroffers(100)[0]
        assert_equal(offer["payment_cents"], 100)
        assert_equal(offer["service_fee_cents"], 19)
        gross = client.getpaymasteroffers(119, {"subtract_paymaster_fee_from_amount": True})[0]
        assert_equal(gross["payment_cents"], 100)
        assert_equal(gross["user_total_cents"], 119)
        request_id = "550e8400-e29b-41d4-a716-446655449301"
        options, _, send = harness.wait_for_quote(request_id, recipient, 100)
        prepared = send()
        options["authorization_commitment"] = prepared["authorization_commitment"]
        client.setpaymasterclientsafetypolicy({**policy, "maximum_service_fee_bps": 0})
        assert_raises_rpc_error(-4, "PAYMASTER_CLIENT_PERCENTAGE_FEE_LIMIT_EXCEEDED", send)
        state = client.resolvepaymastersession({"request_id": request_id}, "refresh")
        assert_equal(state["artifact"], "none")
        assert "abandon_unsigned" in state["allowed_actions"]
        assert_equal(client.getpaymasterclientsafetystatus()["reserved_service_fee_cents"], 0)
        # A genuinely approved fee can sign. Tightening afterwards must not
        # invalidate the already signed artifact or free its reserved inputs.
        client.setpaymasterclientsafetypolicy({**policy, "maximum_service_fee_bps": 1900})
        authorized = send()
        assert_equal(authorized["authorization_accepted"], True)
        client.setpaymasterclientsafetypolicy({**policy, "maximum_service_fee_bps": 0})
        resumed = send()
        assert_equal(resumed["session_id"], authorized["session_id"])
        # A local signature can still be discarded until transport handoff.
        # Retry the same approved order under the tighter limit until queued.
        if not resumed.get("queued", False):
            self.wait_until(lambda: send().get("queued", False))
        state = client.resolvepaymastersession({"request_id": request_id}, "refresh")
        assert_equal(state["artifact"], "user_psbt")
        assert "retry_same" in state["allowed_actions"]
        assert "abandon_unsigned" not in state["allowed_actions"]
        signed_reservations = client.listpaymasterreservations()
        assert_equal(client.getpaymasterclientsafetystatus()["reserved_service_fee_cents"], 19)
        self.restart_node(1)
        client = self.nodes[1].get_wallet_rpc("client")
        assert_equal(client.getpaymasterclientsafetystatus()["policy"]["maximum_service_fee_bps"], 0)
        assert_equal(client.getpaymasterclientsafetystatus()["reserved_service_fee_cents"], 19)
        assert_equal(client.listpaymasterreservations(), signed_reservations)
        restored = client.resolvepaymastersession({"request_id": request_id}, "refresh")
        assert_equal(restored["artifact"], "user_psbt")
        assert "abandon_unsigned" not in restored["allowed_actions"]

    def check_restricted_disabled(self, provider, client):
        self.log.info("Restricted is disabled through RPC and CLI without new reservations")
        provider_cli = self.nodes[0].cli("-rpcwallet=provider")
        client_cli = self.nodes[1].cli("-rpcwallet=client")
        saved_policy = provider.getpaymasterinfo()["policy"]
        saved_safety = provider.getpaymastersafetystatus()
        provider_reservations = provider.listpaymasterreservations()
        client_reservations = client.listpaymasterreservations()
        sessions = client.listdigidollarsendsessions()
        recipient = provider.getdigidollaraddress()
        disabled = "PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED"
        restricted_policy = dict(saved_policy)
        restricted_policy.pop("policy_hash", None)
        restricted_policy.update(funding_models=["sponsored"],
                                 sponsorship_scope="restricted", fee_rate_bps=0)
        restricted_options = {
            "request_id": "550e8400-e29b-41d4-a716-446655449201",
            "fee_mode": "paymaster", "maximum_paymaster_fee_cents": 0,
            "maximum_provider_attempts": 1,
            "provider_identity_key": "11" * 32,
            "restricted_service_descriptor": "00",
            "sponsorship_capability": "00",
        }
        for provider_api, client_api in ((provider, client), (provider_cli, client_cli)):
            assert_equal(client_api.getpaymasterclientinfo()["sponsorship_scopes"], ["public"])
            assert_raises_rpc_error(-4, disabled, provider_api.setpaymasterpolicy, restricted_policy)
            assert_raises_rpc_error(-8, disabled, provider_api.createrestrictedpaymasterdescriptor,
                                   "11" * 32, "Disabled test", 300)
            assert_raises_rpc_error(-8, disabled, client_api.senddigidollar,
                                   recipient, 100, "", 0, None, "cents", restricted_options)
            assert_raises_rpc_error(-8, disabled, client_api.requestpaymasterquote,
                                   "11" * 32, {**restricted_options, "address": recipient,
                                              "amount_cents": 100,
                                              "selected_inputs": [{"txid": "22" * 32, "vout": 0}]})
        assert_equal(provider.getpaymasterinfo()["policy"], saved_policy)
        assert_equal(provider.getpaymastersafetystatus(), saved_safety)
        assert_equal(provider.listpaymasterreservations(), provider_reservations)
        assert_equal(client.listpaymasterreservations(), client_reservations)
        assert_equal(client.listdigidollarsendsessions(), sessions)

    def check_offer_models(self, provider, client):
        self.log.info("Both public models remain visible; rejected fees are diagnostic only")
        provider.startpaymaster()
        self.wait_until(lambda: len(client.getpaymasteroffers(200)) == 2)
        client.setpaymasterclientsafetypolicy({
            "maximum_service_fee_per_transaction_cents": 100,
            "maximum_service_fee_per_day_cents": 1000,
            "maximum_service_fee_bps": 100,
        })
        client_cli = self.nodes[1].cli("-rpcwallet=client")
        reservations = client.listpaymasterreservations()
        sessions = client.listdigidollarsendsessions()
        for api in (client, client_cli):
            for amount in (200, 300):
                offers = api.getpaymasteroffers(amount)
                assert_equal({offer["funding_model"] for offer in offers}, {"sponsored", "user_paid"})
                assert_equal(len({offer["provider_id"] for offer in offers}), 1)
                assert_equal(len({offer["offer_id"] for offer in offers}), 2)
            normal = api.getpaymasteroffers(222)
            assert_equal([offer["funding_model"] for offer in normal], ["sponsored"])
            diagnostic = api.getpaymasteroffers(222, {"include_fee_rejected": True})
            assert_equal(len(diagnostic), 2)
            sponsored, paid = diagnostic
            assert_equal(sponsored["eligible"], True)
            assert_equal(paid["funding_model"], "user_paid")
            assert_equal(paid["eligible"], False)
            assert_equal(paid["service_fee_cents"], 3)
            assert_equal(paid["fee_limit_reason"], "percentage")
            assert_equal(paid["maximum_service_fee_bps"], 100)
            limited = api.getpaymasteroffers(222, {"include_fee_rejected": True, "maximum_paymaster_fee_cents": 0})
            assert_equal(limited[1]["fee_limit_reason"], "absolute_or_daily")
            gross = api.getpaymasteroffers(223, {"include_fee_rejected": True, "subtract_paymaster_fee_from_amount": True})
            assert_equal(gross[1]["payment_cents"], 220)
            assert_equal(gross[1]["service_fee_cents"], 3)
            assert_equal(gross[1]["eligible"], False)
            assert_equal(gross[1]["fee_limit_reason"], "percentage")
        assert_equal(client.listpaymasterreservations(), reservations)
        assert_equal(client.listdigidollarsendsessions(), sessions)

    def check_refill_after_drain(self, harness, provider, client):
        self.log.info("Complete the only admitted quote in drain mode and automatically replace its spent slot")
        node = self.nodes[0]
        # Keep the recipient output out of subsequent provider funding.
        node.createwallet("drain-recipient", descriptors=True)
        recipient = node.get_wallet_rpc("drain-recipient")
        harness.fund_client_dd(119)  # 100 cents plus the configured 19% service fee.
        wait_for_paymaster_idle(self, provider.startpaymaster)
        self.wait_until(lambda: bool(client.getpaymasteroffers(100)))
        options, _, send = harness.wait_for_quote(
            "550e8400-e29b-41d4-a716-446655442010", recipient.getdigidollaraddress(), 100)
        quote = send()
        assert_equal(quote["user_total_cents"], 119)
        wait_for_paymaster_idle(self, provider.stoppaymaster)
        provider.setpaymasterruntimesettings({"operation_mode": "automatic", "autostart": False})
        started = wait_for_paymaster_idle(self, provider.startpaymaster)
        assert_equal(started["service_state"], "drain_only")
        assert_equal(started["ready"], False)
        options["authorization_commitment"] = quote["authorization_commitment"]
        result = {}

        def have_payment():
            result.update(send())
            return result.get("processed", False)

        self.wait_until(have_payment, timeout=30)
        assert_equal(result["session_state"], "MEMPOOL")
        node.mockscheduler(5)
        assert_equal(node.getrawmempool(), [result["txid"]])
        status = provider.getpaymasterliquiditystatus()
        assert_equal(status["operational_carriers"]["pending"], 1)
        assert_equal(status["operational_dgb"]["missing"], 1)
        self.generatetoaddress(node, 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: provider.getpaymasterliquiditystatus()["operational_dgb"]["pending"] == 1)
        node.mockscheduler(5)
        assert_equal(len(node.getrawmempool()), 1)
        assert_equal(provider.getpaymasterinfo()["ready"], False)
        self.generatetoaddress(node, 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: provider.getpaymasterinfo()["service_state"] == "active")
        assert_equal(provider.getpaymasterinfo()["ready"], True)
        assert_equal(provider.getpaymastersafetystatus()["user_paid"]["completed_last_day"], 1)
        assert_equal(recipient.getdigidollarbalance()["total"], 100)
        assert_equal(node.getrawmempool(), [])
        wait_for_paymaster_idle(self, provider.stoppaymaster)

    def check_reserved_capacity(self, harness, provider, client):
        self.log.info("Independent free slots remain usable while earlier offers reserve capacity")
        targets = {
            "admission_dgb_slots": 3,
            "operational_dgb_slots": 3,
            "admission_carrier_slots": 3,
            "operational_carrier_slots": 3,
        }
        preview = provider.preparepaymasterpool(targets)
        execution = dict(targets, execute=True, plan_id=preview["plan_id"])
        prepared = provider.preparepaymasterpool(execution)
        confirm_pool_preparation(self, self.nodes[0], provider, execution, prepared)
        liquidity = default_liquidity_policy()
        liquidity.update(target_operational_dgb=3, target_operational_carriers=3)
        provider.setpaymasterliquiditypolicy(liquidity)
        # Each simultaneous request needs an independently spendable DD coin.
        for _ in range(3):
            provider.senddigidollar(client.getdigidollaraddress(), 300)
            self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
            self.sync_blocks()
        for node in self.nodes:
            self.wait_until(lambda node=node: node.getindexinfo()["txindex"]["best_block_height"] == node.getblockcount())
            node.syncwithvalidationinterfacequeue()
        provider.setpaymasterruntimesettings({"operation_mode": "automatic", "autostart": False})
        provider.startpaymaster()
        before = provider.getpaymastersafetystatus()
        recipient = provider.getdigidollaraddress()

        def reserve_slot(index):
            options = {
                "request_id": f"550e8400-e29b-41d4-a716-44665544200{index}",
                "fee_mode": "paymaster", "privacy": "standard",
                "maximum_paymaster_fee_cents": 100,
                "selection": "lowest_total_cost", "maximum_provider_attempts": 1,
            }

            def receive_quote():
                response = client.senddigidollar(recipient, 100, "", 0, None, "cents", options)
                return response.get("authorization_required", False)

            self.wait_until(receive_quote, timeout=20)
            return options

        for index in range(3):
            options = reserve_slot(index)
            self.nodes[0].mockscheduler(5)
            self.wait_until(lambda: provider.getpaymasteroperatorinfo()["provider"]["pool"]["complete_operational_slots"] == 2 - index)
            self.log.info("Offer %d: %d independent payment reserves remain", index + 1, 2 - index)
            if index < 2:
                self.wait_until(lambda: provider.getpaymasteroperatorinfo()["provider"]["service_state"] == "active", timeout=10)
                assert_equal(provider.getpaymasteroperatorinfo()["provider"]["ready"], True)
                closed = client.resolvepaymastersession({"request_id": options["request_id"]}, "abandon_unsigned")
                assert_equal(closed["artifact"], "none")
                self.log.info("Client canceled unsigned offer %d; provider reservation remains until expiry", index + 1)
        self.wait_until(lambda: provider.getpaymasteroperatorinfo()["provider"]["service_state"] == "waiting_for_liquidity_confirmation")
        full = provider.getpaymasteroperatorinfo()["provider"]
        assert_equal(full["ready"], False)
        assert_equal(full["pool"]["complete_operational_slots"], 0)
        assert_equal(full["pool"]["activity"]["active_payments"], 3)
        assert_equal(self.nodes[0].getrawmempool(), [])
        after = provider.getpaymastersafetystatus()
        assert_equal(after["user_paid"]["active_quotes"], 3)
        assert_equal(after["user_paid"]["spent_network_fee_last_day_satoshis"], before["user_paid"]["spent_network_fee_last_day_satoshis"])
        # No signatures or transactions were created. Expiry releases these
        # unsigned reservations without creating an unnecessary refill.
        for node in self.nodes:
            node.setmocktime(int(time.time()) + 120)
        self.nodes[0].mockscheduler(5)
        self.wait_until(lambda: provider.getpaymasteroperatorinfo()["provider"]["pool"]["complete_operational_slots"] == 3)
        self.wait_until(lambda: provider.getpaymasteroperatorinfo()["provider"]["service_state"] == "active")
        assert_equal(self.nodes[0].getrawmempool(), [])
        assert_equal(provider.getpaymastersafetystatus()["user_paid"]["active_quotes"], 0)

        self.log.info("Refill one missing DGB slot while a confirmed quote reservation remains in use")
        # Mock time stays fixed so the quote cannot expire during the refill.
        reserve_slot(3)

        def reserved_inputs():
            return {(entry["txid"], entry["vout"], entry["reservation_id"])
                    for entry in provider.getpaymasterpoolinfo()["pool"]
                    if entry["state"] == "reserved"}

        held = reserved_inputs()
        assert_equal(len(held), 2)
        usage = provider.getpaymastersafetystatus()["user_paid"]
        assert_equal(usage["active_quotes"], 1)
        status = provider.getpaymasterliquiditystatus()
        for key in ("operational_dgb", "operational_carriers"):
            assert_equal(status[key]["ready"], 2)
            assert_equal(status[key]["counted_toward_target"], 3)
            assert_equal(status[key]["pending"], 0)
        liquidity["target_operational_dgb"] = 4
        wait_for_paymaster_idle(self, lambda: provider.setpaymasterliquiditypolicy(liquidity))
        self.wait_until(lambda: provider.getpaymasterliquiditystatus()["operational_dgb"]["pending"] == 1)
        self.nodes[0].mockscheduler(5)
        assert_equal(len(self.nodes[0].getrawmempool()), 1)
        assert_equal(reserved_inputs(), held)
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: provider.getpaymasterliquiditystatus()["operational_dgb"]["ready"] == 3)
        status = provider.getpaymasterliquiditystatus()
        assert_equal(status["operational_dgb"]["counted_toward_target"], 4)
        assert_equal(status["operational_dgb"]["missing"], 0)
        assert_equal(status["operational_carriers"]["ready"], 2)
        assert_equal(reserved_inputs(), held)
        assert_equal(provider.getpaymastersafetystatus()["user_paid"], usage)
        assert_equal(self.nodes[0].getrawmempool(), [])

    def run_test(self):
        if self.options.legacy_client_policy_only:
            self.check_legacy_client_policy()
            return
        harness = PaymasterFunctionalHarness(self)
        provider, client = harness.create_wallets()
        info = harness.fund_and_configure(
            operation_mode="manual", carrier_cents=4_000,
            funding_models=["sponsored", "user_paid"] if self.options.offer_models_only else None,
            fee_rate_bps=100 if self.options.offer_models_only else 1_900)
        assert_equal(info["operation_mode"], "manual")
        if self.options.offer_models_only:
            self.check_offer_models(provider, client)
            return
        if self.options.reserved_capacity_only:
            self.check_refill_after_drain(harness, provider, client)
            self.check_reserved_capacity(harness, provider, client)
            return
        if self.options.client_protection_only:
            harness.fund_client_dd(500)
            self.check_client_percentage_protection(harness, provider, client)
            return
        if self.options.restricted_disabled_only:
            harness.fund_client_dd(200)
            self.check_restricted_disabled(provider, client)
            return
        # Keep one independent operational carrier available after the submit
        # contract spends another one.  This lets release_slot be tested
        # without depending on successor promotion timing.
        expanded_targets = {
            "admission_dgb_slots": 3,
            "operational_dgb_slots": 2,
            "admission_carrier_slots": 3,
            "operational_carrier_slots": 2,
        }
        expanded_preview = harness.provider_cli.preparepaymasterpool(
            expanded_targets)
        expanded_targets["execute"] = True
        expanded_targets["plan_id"] = expanded_preview["plan_id"]
        expanded_pool = harness.provider_cli.preparepaymasterpool(
            expanded_targets)
        assert_equal(expanded_pool["executed"], True)
        expanded_liquidity = default_liquidity_policy(carriers=True)
        expanded_liquidity.update({
            "target_operational_dgb": 2,
            "target_operational_carriers": 2,
            "maximum_maintenance_fee_per_transaction_satoshis": 200_000_000,
            "maximum_maintenance_fee_per_hour_satoshis": 500_000_000,
            "maximum_maintenance_fee_per_day_satoshis": 1_000_000_000,
        })
        provider.setpaymasterliquiditypolicy(expanded_liquidity)
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        # Two simultaneous sessions must reserve disjoint confirmed DD inputs.
        # Keep the original total balance, split into independently usable coins.
        harness.fund_client_dd(750)
        provider.senddigidollar(client.getdigidollaraddress(), 750)
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        assert_equal(client.getdigidollarbalance()["total"], 1_500)
        self.check_restricted_disabled(provider, client)

        # Use a third wallet as an independent recipient so every value-moving
        # assertion distinguishes client change from recipient value.
        self.nodes[0].createwallet(
            wallet_name="recipient", descriptors=True, load_on_startup=True)
        recipient_wallet = self.nodes[0].get_wallet_rpc("recipient")
        recipient = recipient_wallet.getdigidollaraddress()

        self.check_rpc_access(provider, client, recipient_wallet)

        self.log.info("Client capabilities are wallet-scoped and do not reserve or reconcile")
        before_info = value_snapshot(self.nodes[0], provider, client, recipient_wallet)
        reservations = client.listpaymasterreservations()
        client_info = client.getpaymasterclientinfo()
        assert_equal(client_info["integration_version"], 1)
        assert_equal(client_info["network"], "regtest")
        assert_equal(client_info["genesis_hash"], self.nodes[1].getblockhash(0))
        assert_equal(client_info["amount_unit"], "cents")
        assert_equal(client_info["minimum_payment_cents"], 100)
        assert_equal(client_info["maximum_payment_cents"], 10_000_000)
        # INT-02: the new RPC is a full public contract, not merely a ready bit.
        assert_equal(client_info["maximum_user_total_cents"], 10_000_000)
        assert_equal(set(client_info["fee_modes"]), {"dgb", "auto", "paymaster"})
        assert_equal(client_info["funding_models"], ["user_paid", "sponsored"])
        assert_equal(client_info["sponsorship_scopes"], ["public"])
        assert_equal(client_info["supported"], True)
        self.wait_until(lambda: client.getpaymasterclientinfo()["ready"])
        assert_equal(client.getpaymasterclientinfo()["readiness_errors"], [])
        assert "getpaymasterclientinfo" in client.help("getpaymasterclientinfo")
        assert_raises_rpc_error(-8, "Unknown named parameter",
                               client.getpaymasterclientinfo, unexpected_argument=0)
        for extra in (0, {}):
            assert_raises_rpc_error(-1, "getpaymasterclientinfo",
                                   client.getpaymasterclientinfo, extra)
        missing = self.nodes[1].get_wallet_rpc("missing_integration_wallet")
        assert_raises_rpc_error(-18, "", missing.getpaymasterclientinfo)
        assert_equal(client.listpaymasterreservations(), reservations)
        assert_snapshot_equal(before_info, value_snapshot(
            self.nodes[0], provider, client, recipient_wallet))
        self.nodes[1].createwallet(wallet_name="locked_info", descriptors=True,
                                  passphrase="client-info-test")
        locked = self.nodes[1].get_wallet_rpc("locked_info")
        locked_info = locked.getpaymasterclientinfo()
        assert_equal(locked_info["supported"], True)
        assert_equal(locked_info["ready"], False)
        assert "PAYMASTER_WALLET_LOCKED" in locked_info["readiness_errors"]
        assert_equal(locked.listpaymasterreservations(), [])
        assert_equal(locked.listdigidollarsendsessions()["count"], 0)
        self.nodes[1].unloadwallet("locked_info")
        assert_raises_rpc_error(-18, "", locked.getpaymasterclientinfo)

        # INT-03: ready does not promise spendable funds or a provider offer.
        self.nodes[1].createwallet(wallet_name="empty_info", descriptors=True)
        empty = self.nodes[1].get_wallet_rpc("empty_info")
        empty.setpaymasterclientsafetypolicy({
            "maximum_service_fee_per_transaction_cents": 100,
            "maximum_service_fee_per_day_cents": 100,
        })
        self.wait_until(lambda: empty.getpaymasterclientinfo()["ready"])
        assert_equal(empty.getbalance(), 0)
        assert_equal(empty.getdigidollarbalance()["total"], 0)
        assert_equal(empty.listpaymasterreservations(), [])
        assert_equal(empty.listdigidollarsendsessions()["count"], 0)
        self.nodes[1].unloadwallet("empty_info")
        self.nodes[1].createwallet(wallet_name="watch_info", descriptors=True,
                                  disable_private_keys=True, blank=True)
        watch = self.nodes[1].get_wallet_rpc("watch_info")
        watch_info = watch.getpaymasterclientinfo()
        assert_equal(watch_info["supported"], True)
        assert_equal(watch_info["ready"], False)
        assert "PAYMASTER_PRIVATE_KEYS_REQUIRED" in watch_info["readiness_errors"]
        assert_equal(watch.listpaymasterreservations(), [])
        self.nodes[1].unloadwallet("watch_info")

        started = provider.startpaymaster()
        assert_equal(started["running"], True)
        self.wait_until(lambda: len(client.getpaymasteroffers(500)) > 0)

        self.log.info("Client session inbox is bounded and read-only")
        empty_inbox = client.listdigidollarsendsessions()
        assert_equal(empty_inbox["active_only"], True)
        assert_equal(empty_inbox["count"], 0)
        assert_equal(empty_inbox["sessions"], [])
        assert "next_cursor" not in empty_inbox
        assert_raises_rpc_error(
            -8, "limit must be between 1 and 100",
            client.listdigidollarsendsessions, {"limit": 0})
        assert_raises_rpc_error(
            -8, "cursor must be a canonical lowercase request UUID",
            client.listdigidollarsendsessions, {"cursor": "not-a-cursor"})

        self.log.info("Paused provider announcements do not trap failed RPC or CLI preparation")
        client_cli = self.nodes[1].cli("-rpcwallet=client")
        assert_equal(provider.stoppaymaster({"persistent": True, "pause_setup": True})["running"], False)
        # Discovery is a cached announcement, not proof that the provider is running.
        assert len(client.getpaymasteroffers(500)) > 0
        client.setpaymasterclientsafetypolicy({
            "maximum_service_fee_per_transaction_cents": 300,
            "maximum_service_fee_per_day_cents": 10_000,
        })
        before_failed_prepare = value_snapshot(self.nodes[0], provider, client, recipient_wallet)
        missing_lookup = {"request_id": "550e8400-e29b-41d4-a716-446655449001"}
        for rpc in (client, client_cli):
            for fee_mode in ("paymaster", "auto"):
                failed_options = {
                    **missing_lookup,
                    "fee_mode": fee_mode,
                    "maximum_paymaster_fee_cents": 300,
                    "prepare_only": True,
                }
                # The 1,500 cents cover the recipient but not its extra service fee.
                assert_raises_rpc_error(
                    -6, "PAYMASTER_DD_INPUT_SELECTION_FAILED: Insufficient confirmed DD balance",
                    rpc.senddigidollar, recipient, 1_500, "", 0, None, "cents", failed_options)
                for action in ("refresh", "abandon_unsigned"):
                    assert_raises_rpc_error(
                        -4, "PAYMASTER_SESSION_NOT_FOUND: Paymaster session not found",
                        rpc.resolvepaymastersession, missing_lookup, action)
                assert_raises_rpc_error(
                    -4, "PAYMASTER_SESSION_NOT_FOUND: Paymaster session not found",
                    rpc.getdigidollarsendsession, missing_lookup)
        assert_equal(client.listdigidollarsendsessions()["count"], 0)
        assert_equal(client.listpaymasterreservations(), [])
        assert_snapshot_equal(before_failed_prepare, value_snapshot(self.nodes[0], provider, client, recipient_wallet))

        self.log.info("RPC and CLI preserve fee deduction after insufficient funds and one-cent change")
        for transport_index, rpc in enumerate((client, client_cli)):
            for mode_index, fee_mode in enumerate(("paymaster", "auto")):
                lookup = {"request_id": f"550e8400-e29b-41d4-a716-{449010 + transport_index * 2 + mode_index:012d}"}
                deducted_options = {
                    **lookup,
                    "fee_mode": fee_mode,
                    "maximum_paymaster_fee_cents": 300,
                    "subtract_paymaster_fee_from_amount": True,
                    "prepare_only": True,
                }
                assert_raises_rpc_error(
                    -6 if fee_mode == "paymaster" else -4,
                    "below minimum DigiDollar output. Change: 1 cents, Minimum: 100 cents",
                    rpc.senddigidollar, recipient, 1_499, "", 0, None, "cents", deducted_options)
                assert_raises_rpc_error(
                    -4, "PAYMASTER_SESSION_NOT_FOUND",
                    rpc.getdigidollarsendsession, lookup)
                # Change the amount after an uncreated request. Exact full
                # outflow must prepare successfully, without adding the fee.
                preview = rpc.getpaymasteroffers(1_500, {
                    "subtract_paymaster_fee_from_amount": True,
                    "maximum_paymaster_fee_cents": 300,
                })
                assert_equal(preview[0]["payment_cents"] + preview[0]["service_fee_cents"], 1_500)
                prepared = rpc.senddigidollar(recipient, 1_500, "", 0, None, "cents", deducted_options)
                assert_equal(prepared["requested_amount_cents"], 1_500)
                assert_equal(prepared["subtract_paymaster_fee_from_amount"], True)
                session = rpc.resolvepaymastersession(lookup, "refresh")
                assert_equal(session["session"]["requested_amount_cents"], 1_500)
                assert_equal(session["session"]["subtract_paymaster_fee_from_amount"], True)
                assert_equal(session["artifact"], "none")
                assert "abandon_unsigned" in session["allowed_actions"]
                rpc.resolvepaymastersession(lookup, "abandon_unsigned")
                assert_equal(client.listpaymasterreservations(), [])
        assert_snapshot_equal(before_failed_prepare, value_snapshot(self.nodes[0], provider, client, recipient_wallet))
        client.setpaymasterclientsafetypolicy({
            "maximum_service_fee_per_transaction_cents": 100,
            "maximum_service_fee_per_day_cents": 10_000,
        })

        # With sufficient inputs a request can exist before the provider replies.
        # CLI cancellation uses Core's unsigned capability and needs no provider.
        paused_lookup = {"request_id": "550e8400-e29b-41d4-a716-446655449002"}
        paused_options = {**paused_lookup, "fee_mode": "paymaster",
                          "maximum_paymaster_fee_cents": 100, "prepare_only": True}
        client_cli.senddigidollar(recipient, 500, "", 0, None, "cents", paused_options)
        paused_session = client_cli.resolvepaymastersession(paused_lookup, "refresh")
        assert_equal(paused_session["artifact"], "none")
        assert "abandon_unsigned" in paused_session["allowed_actions"]
        closed = client_cli.resolvepaymastersession(paused_lookup, "abandon_unsigned")
        assert_equal(closed["session"]["session_state"], "FAILED")
        assert_equal(closed["artifact"], "none")
        assert_equal(client.listpaymasterreservations(), [])
        assert_equal(client.listdigidollarsendsessions()["count"], 0)
        provider.setpaymasterenabled(True)
        assert_equal(provider.startpaymaster()["running"], True)
        self.wait_until(lambda: len(client.getpaymasteroffers(500)) > 0)

        if self.options.client_preparation_only:
            return

        self.log.info("Reject malformed client PSBTs at the direct RPC boundary")
        assert_raises_rpc_error(
            -22, "Paymaster PSBT decode failed",
            client.walletprocesspaymasterpsbt, "not-a-psbt")

        self.log.info("Reject malformed inputs at the remaining public RPC boundaries")
        assert_raises_rpc_error(
            -3, "retry_transport", client.senddigidollar,
            recipient, 100, "", 0, None, "cents",
            {"fee_mode": "paymaster", "retry_transport": "yes"})
        assert_raises_rpc_error(
            -8, "fee_mode dgb does not accept", client.senddigidollar,
            recipient, 100, "", 0, None, "cents",
            {"fee_mode": "dgb", "retry_transport": True})
        assert_raises_rpc_error(
            -8, "fee_mode dgb does not accept", client.senddigidollar,
            recipient, 100, "", 0, None, "cents",
            {"fee_mode": "dgb", "request_id": "550e8400-e29b-41d4-a716-446655440158"})
        assert_raises_rpc_error(
            -8, "", client.requestpaymasterquote, "00", {})
        assert_raises_rpc_error(
            -8, "", client.resolvepaymastersession,
            {"request_id": "not-a-canonical-request-id"}, "refresh")
        assert_raises_rpc_error(
            -8, "PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED", provider.createrestrictedpaymasterdescriptor,
            "00", "invalid sponsor", 300)
        assert_raises_rpc_error(
            -8, "request_id must be a canonical lowercase UUID",
            client.processpaymasterresult, "not-a-canonical-request-id")

        # Rebalancing defaults to a side-effect-free preview.  Calling the
        # boundary directly with the current targets also proves that a no-op
        # retirement cannot mutate the live pool.
        before_rebalance = value_snapshot(
            self.nodes[0], provider, client, recipient_wallet)
        rebalance = provider.rebalancepaymasterpool({
            "admission_dgb_slots": 3,
            "operational_dgb_slots": 2,
            "admission_carrier_slots": 3,
            "operational_carrier_slots": 2,
        })
        assert_equal(rebalance["executed"], False)
        assert_snapshot_equal(
            before_rebalance,
            value_snapshot(self.nodes[0], provider, client, recipient_wallet))

        self.log.info("Unsigned quote cancellation releases budget but honors the capacity proof")
        first_options, quote, _ = harness.wait_for_quote(
            "550e8400-e29b-41d4-a716-446655441001", recipient, 500)
        assert "attempt_id" in quote

        first_lookup = {
            "request_id": "550e8400-e29b-41d4-a716-446655441001"}
        first_snapshot = client.resolvepaymastersession(
            first_lookup, "refresh")
        assert_equal(first_snapshot["action"], "refresh")
        assert_equal(first_snapshot["artifact"], "none")
        assert first_snapshot["attempt"] is not None
        assert first_snapshot["recovery"] is None
        assert_equal(first_snapshot["session"]["to_address"], recipient)
        assert "refresh" in first_snapshot["allowed_actions"]
        assert "resume" in first_snapshot["allowed_actions"]
        assert "abandon_unsigned" in first_snapshot["allowed_actions"]
        assert "retry_same" not in first_snapshot["allowed_actions"]
        assert_equal(first_snapshot["requires_attention"], False)
        assert_raises_rpc_error(
            -4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
            client.resolvepaymastersession, first_lookup, "retry_same")

        self.log.info("Session identifiers cannot address another loaded wallet's records")
        self.nodes[1].createwallet(wallet_name="other_client", descriptors=True)
        other_client = self.nodes[1].get_wallet_rpc("other_client")
        session_before = client.getdigidollarsendsession(first_lookup)
        reservations_before = client.listpaymasterreservations()
        for lookup in (first_lookup, {"session_id": session_before["session_id"]}):
            assert_raises_rpc_error(
                -4, "Paymaster session not found",
                other_client.getdigidollarsendsession, lookup)
            assert_raises_rpc_error(
                -4, "Paymaster session not found",
                other_client.resolvepaymastersession, lookup, "abandon_unsigned")
        assert_equal(other_client.listdigidollarsendsessions()["count"], 0)
        assert_equal(other_client.listpaymasterreservations(), [])
        assert_session_unchanged(session_before, client.getdigidollarsendsession(first_lookup))
        assert_equal(client.listpaymasterreservations(), reservations_before)
        self.nodes[1].unloadwallet("other_client")

        # The preparation/cancellation contracts above can exhaust the four
        # initial Direct admissions from this localhost netgroup. Refill one
        # permit (4 per 20 real seconds) before opening another channel. Mock
        # time cannot advance this monotonic transport clock. Do not suppress
        # connection failures or relax the production admission limits.
        next_admission = time.monotonic() + 5
        self.wait_until(lambda: time.monotonic() >= next_admission)
        second_request_id = "550e8400-e29b-41d4-a716-446655441000"
        second_options = dict(first_options)
        second_options["request_id"] = second_request_id
        second_pending = {}

        def second_inputs_reserved():
            nonlocal second_pending
            second_pending = client.senddigidollar(
                recipient, 200, "", 0, None, "cents", second_options)
            if second_pending["reserved_user_inputs"]:
                return True
            response = wait_for_paymaster_idle(self, provider.processpaymasterrequests)
            if response["processed"]:
                assert_equal(response["message_type"], "capacity")
                assert_equal(response["queued"], True)
            return False

        # Drive Capacity only: this session must reserve client inputs but not
        # consume another provider pool slot by requesting a signed quote.
        self.wait_until(second_inputs_reserved)
        assert_equal(second_pending["request_id"], second_request_id)
        second_snapshot = client.resolvepaymastersession(
            {"request_id": second_request_id}, "refresh")
        first_inputs = {(entry["txid"], entry["vout"])
                        for entry in first_snapshot["session"]["reserved_user_inputs"]}
        second_inputs = {(entry["txid"], entry["vout"])
                         for entry in second_snapshot["session"]["reserved_user_inputs"]}
        assert first_inputs and second_inputs
        assert first_inputs.isdisjoint(second_inputs)
        # The upstream amount_unit argument stays before Paymaster options.
        # Equivalent cents/dollars retries must resume the same durable request.
        dollars_retry = client.senddigidollar(
            recipient, Decimal("2.00"), "", 0, None, "dollars", second_options)
        assert_equal(dollars_retry["request_id"], second_request_id)
        assert_equal(dollars_retry["requested_amount_cents"], 200)
        assert_equal(dollars_retry["session_id"], second_pending["session_id"])
        # Independent HTTP clients exercise concurrent idempotent resumes.
        def same_order(_):
            node = self.nodes[1]
            if node.use_cli:
                rpc = node.get_wallet_rpc("client")
            else:
                # get_wallet_rpc creates a URL wrapper but shares the parent's
                # HTTPConnection. Each worker needs a genuinely new proxy.
                rpc = get_rpc_proxy(node.url + "/wallet/client", node.index,
                                    timeout=node.rpc_timeout, coveragedir=node.coverage_dir)
            return rpc.senddigidollar(recipient, 200, "", 0, None, "cents", second_options)
        with ThreadPoolExecutor(max_workers=2) as pool:
            repeats = list(pool.map(same_order, range(2)))
        assert_equal({entry["session_id"] for entry in repeats}, {second_pending["session_id"]})
        assert_equal(client.getdigidollarsendsession(
            {"request_id": second_request_id})["reserved_user_inputs"],
            second_snapshot["session"]["reserved_user_inputs"])
        assert_raises_rpc_error(-4, "CONFLICT",
            client.senddigidollar, recipient, 201, "", 0, None, "cents", second_options)

        # Each cursor advances over a scanned row, even for an abandoned
        # unsigned order filtered out of the active inbox.
        history = client.listdigidollarsendsessions({"active_only": False, "limit": 100})
        assert "next_cursor" not in history
        expected_ids = sorted([first_lookup["request_id"], second_request_id])
        assert history["count"] > len(expected_ids)
        options = {"limit": 1}
        active = []
        for row in history["sessions"]:
            page = client.listdigidollarsendsessions(options)
            assert_equal(page["active_only"], True)
            assert_equal(page["next_cursor"], row["request_id"])
            assert page["next_cursor"] > options.get("cursor", "")
            assert_equal(page["count"], len(page["sessions"]),
                         int(row["request_id"] in expected_ids))
            active.extend(page["sessions"])
            options["cursor"] = page["next_cursor"]
        end = client.listdigidollarsendsessions(options)
        assert_equal(end["count"], 0)
        assert_equal(end["sessions"], [])
        assert "next_cursor" not in end
        assert_equal([entry["request_id"] for entry in active], expected_ids)
        for entry in active:
            assert "raw_transaction" not in entry
            assert "psbt" not in entry
            assert "authorization_commitment" not in entry
            assert_equal(entry["artifact"], "none")
            assert "allowed_actions" in entry

        self.log.info(
            "Active unsigned sessions survive wallet reload and node restart")
        persisted_request_ids = {
            first_lookup["request_id"], second_request_id}

        def unsigned_session_snapshots(wallet_rpc):
            inbox = wallet_rpc.listdigidollarsendsessions({"limit": 100})
            summaries = {
                entry["request_id"]: entry for entry in inbox["sessions"]
                if entry["request_id"] in persisted_request_ids
            }
            assert_equal(set(summaries), persisted_request_ids)
            snapshots = {}
            for request_id in sorted(persisted_request_ids):
                snapshot = wallet_rpc.resolvepaymastersession(
                    {"request_id": request_id}, "refresh")
                assert_equal(snapshot["artifact"], "none")
                assert snapshot["attempt"] is not None
                assert_equal(snapshot["recovery"], None)
                assert_equal(snapshot["result_status"], None)
                assert_equal(snapshot["result_sequence"], None)
                assert "txid" not in snapshot["session"]
                assert "recovery_txid" not in snapshot["session"]
                # Observation time belongs to this read, not the persisted order.
                summary = summaries[request_id]
                observed_at = summary.pop("observed_at")
                assert_equal(type(observed_at), int)
                assert observed_at >= summary["updated_at"]
                snapshots[request_id] = {
                    "summary": summary,
                    "session": snapshot["session"],
                    "attempt": snapshot["attempt"],
                    "artifact": snapshot["artifact"],
                    "recovery": snapshot["recovery"],
                    "result_status": snapshot["result_status"],
                    "result_sequence": snapshot["result_sequence"],
                    "requires_attention": snapshot["requires_attention"],
                    "allowed_actions": snapshot["allowed_actions"],
                }
            return snapshots

        before_reload = unsigned_session_snapshots(client)
        mempool_before_restart = set(self.nodes[0].getrawmempool())
        client_balance_before_restart = client.getdigidollarbalance()
        client_safety_before_restart = (
            client.getpaymasterclientsafetystatus())

        self.nodes[1].unloadwallet("client")
        assert "client" not in self.nodes[1].listwallets()
        self.nodes[1].loadwallet("client")
        client = self.nodes[1].get_wallet_rpc("client")
        harness.client = client
        assert_equal(unsigned_session_snapshots(client), before_reload)
        assert_equal(set(self.nodes[0].getrawmempool()),
                     mempool_before_restart)
        assert_equal(client.getdigidollarbalance(),
                     client_balance_before_restart)
        assert_equal(client.getpaymasterclientsafetystatus(),
                     client_safety_before_restart)

        self.restart_node(1)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        assert "client" in self.nodes[1].listwallets()
        client = self.nodes[1].get_wallet_rpc("client")
        harness.client = client
        assert_equal(unsigned_session_snapshots(client), before_reload)
        assert_equal(set(self.nodes[0].getrawmempool()),
                     mempool_before_restart)
        assert_equal(client.getdigidollarbalance(),
                     client_balance_before_restart)
        assert_equal(client.getpaymasterclientsafetystatus(),
                     client_safety_before_restart)
        self.nodes[1].setmockoracleprice(500_000)

        abandoned_second = client.resolvepaymastersession(
            {"request_id": second_request_id}, "abandon_unsigned")
        assert_equal(abandoned_second["session"]["session_state"], "FAILED")
        assert_equal(abandoned_second["artifact"], "none")
        assert_equal(abandoned_second["recovery"], None)
        assert_equal(abandoned_second["result_status"], None)
        assert_equal(abandoned_second["result_sequence"], None)
        assert_equal(abandoned_second["allowed_actions"], ["refresh"])
        for disallowed_action in (
                "retry_same", "fallback", "cancel_to_self"):
            assert_raises_rpc_error(
                -4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
                client.resolvepaymastersession,
                {"request_id": second_request_id}, disallowed_action)
        active_ids = {
            entry["request_id"]
            for entry in client.listdigidollarsendsessions()["sessions"]
        }
        assert second_request_id not in active_ids
        all_ids = {
            entry["request_id"]
            for entry in client.listdigidollarsendsessions({
                "active_only": False})["sessions"]
        }
        assert second_request_id in all_ids

        reservations = provider.listpaymasterreservations()
        assert_equal(len(reservations) >= 1, True)
        required_fields = {
            "txid", "vout", "purpose", "asset", "state",
            "dgb_satoshis", "dd_cents", "confirmation_height", "updated_at",
        }
        for reservation in reservations:
            assert required_fields.issubset(reservation)
            assert reservation["state"] != "available"
            # This diagnostic RPC must not expose payment or network metadata.
            assert "recipient" not in reservation
            assert "amount" not in reservation
            assert "peer_id" not in reservation
            assert "netgroup" not in reservation

        canceled = provider.cancelpaymasterquote(quote["attempt_id"])
        assert_equal(canceled["attempt_state"], "REJECTED")
        # A canceled quote cannot spend the fee budget, but its signed
        # capacity proof still protects the same DGB and carrier outpoints.
        held = provider.listpaymasterreservations()
        assert_equal(sorted(entry["asset"] for entry in held), ["dd_carrier", "dgb"])
        for entry in held:
            assert_equal(entry["state"], "reserved")
        assert_equal({(r["txid"], r["vout"], r["reservation_id"]) for r in held},
                     {(r["txid"], r["vout"], r["reservation_id"]) for r in reservations})
        safety = provider.getpaymastersafetystatus()["user_paid"]
        assert_equal(safety["reserved_network_fee_satoshis"], 0)
        # Exact cancellation retries are intentionally idempotent.
        assert_equal(provider.cancelpaymasterquote(quote["attempt_id"]), canceled)
        assert_equal(provider.listpaymasterreservations(), held)
        # Move past both proofs, including the second capacity-only order.
        # Keep the nodes on that clock when restarting the provider.
        after_expiry = max(canceled["expires_at"], second_snapshot["session"]["expires_at"])
        after_expiry += harness.policy["quote_ttl"] + 1
        for node in self.nodes:
            node.setmocktime(after_expiry)
        assert_equal(provider.cancelpaymasterquote(quote["attempt_id"]), canceled)
        assert_equal(provider.listpaymasterreservations(), [])

        self.restart_node(0, paymaster_node_args(provider_node=0))
        self.nodes[0].setmocktime(after_expiry)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        provider = self.nodes[0].get_wallet_rpc("provider")
        recipient_wallet = self.nodes[0].get_wallet_rpc("recipient")
        harness.provider_node = self.nodes[0]
        harness.provider = provider
        harness.provider_cli = self.nodes[0].cli("-rpcwallet=provider")
        assert_equal(provider.listpaymasterreservations(), [])
        assert_equal(provider.cancelpaymasterquote(quote["attempt_id"])[
            "attempt_state"], "REJECTED")

        # Keep the cancellation tombstone isolated from the independent submit
        # contract.  A fresh wallet must not inherit capacity evidence or
        # reservations from the first client.
        self.nodes[1].createwallet(
            wallet_name="submit_client", descriptors=True,
            load_on_startup=True)
        client = self.nodes[1].get_wallet_rpc("submit_client")
        client_cli = self.nodes[1].cli("-rpcwallet=submit_client")
        client.setpaymasterclientsafetypolicy({
            "maximum_service_fee_per_transaction_cents": 100,
            "maximum_service_fee_per_day_cents": 10_000,
        })
        harness.client = client
        provider.senddigidollar(client.getdigidollaraddress(), 1_500)
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        provider.startpaymaster()

        self.log.info("Manual submit rejects mutation and commits exact retries once")
        submit_request_id = "550e8400-e29b-41d4-a716-446655441002"
        assert_equal(client.getbalance(), 0)
        options, provider_quote, send = harness.wait_for_quote(
            submit_request_id, recipient, 500)
        # Simulated external client: prepare without authorization, explicitly
        # accept the returned commitment, then discard one response and resume.
        options["prepare_only"] = True
        self.wait_until(lambda: send().get("authorization_required", False))
        options.pop("prepare_only")
        authorization = harness.authorize_quote(options, send)
        send()  # response deliberately lost; the same request id is retained
        resumed = send()
        assert_equal(resumed["session_id"], authorization["session_id"])
        assert_equal(resumed["status"], "pending")
        assert_equal(resumed["payment_confirmed"], False)
        # Authorization persists the PSBT before a replacement Direct channel
        # is ready. Queue PMSUBMIT before exercising local provider commit;
        # otherwise there is no wire request for deliver_committed_result.
        self.wait_until(lambda: send().get("queued", False))
        psbt = authorization["psbt"]

        authorized_snapshot = client.resolvepaymastersession(
            {"request_id": submit_request_id}, "refresh")
        assert_equal(authorized_snapshot["artifact"], "user_psbt")
        assert authorized_snapshot["attempt"] is not None
        assert authorized_snapshot["recovery"] is None
        assert_equal(
            authorized_snapshot["attempt"]["privacy_profile"], "standard")
        assert_equal(
            authorized_snapshot["session"]["to_address"], recipient)
        assert "retry_same" in authorized_snapshot["allowed_actions"]
        assert "cancel_to_self" in authorized_snapshot["allowed_actions"]
        assert "fallback" not in authorized_snapshot["allowed_actions"]
        assert "abandon_unsigned" not in authorized_snapshot["allowed_actions"]

        tampered = bytearray(base64.b64decode(psbt))
        tampered[-1] ^= 1
        assert_raises_rpc_error(
            -22, "Paymaster PSBT decode failed",
            provider.submitpaymasterdigidollar,
            base64.b64encode(tampered).decode())

        before_commit = value_snapshot(
            self.nodes[0], provider, client, recipient_wallet)
        assert_equal(
            before_commit.provider_budget["user_paid"]
            ["reserved_network_fee_satoshis"] > 0,
            True)
        commit = provider.submitpaymasterdigidollar(psbt)
        assert_equal(len(commit["txid"]), 64)
        assert_equal(commit["broadcast"], True)
        # Provider and client attempt IDs have independent authority. Exercise
        # the provider-signature veto using the actual provider quote.
        signed_snapshot = value_snapshot(
            self.nodes[0], provider, client, recipient_wallet)
        assert_raises_rpc_error(
            -4, "PAYMASTER_PROVIDER_SIGNATURE_MAY_EXIST",
            provider.cancelpaymasterquote, provider_quote["attempt_id"])
        assert_snapshot_equal(signed_snapshot, value_snapshot(
            self.nodes[0], provider, client, recipient_wallet))

        def check_public_transaction_metadata():
            # Durable commit/recovery markers remain in the wallet database,
            # but are neither public transaction fields nor documented RPC
            # results. With -rpcdoccheck, exposing one also fails the RPC.
            transaction = provider.gettransaction(commit["txid"])
            assert_equal(transaction["txid"], commit["txid"])
            listed = provider.listtransactions("*", 1000)
            since = provider.listsinceblock()["transactions"]
            for entries in ([transaction], listed, since):
                assert any(entry["txid"] == commit["txid"] for entry in entries)
                for entry in entries:
                    assert "paymaster_durable_commit" not in entry
                    assert "paymaster_retirement_provider" not in entry

        check_public_transaction_metadata()
        after_commit = value_snapshot(
            self.nodes[0], provider, client, recipient_wallet)
        replay = provider.submitpaymasterdigidollar(psbt)
        assert_equal(replay["txid"], commit["txid"])
        assert_equal(len(self.nodes[0].getrawmempool()), 1)
        after_replay = value_snapshot(
            self.nodes[0], provider, client, recipient_wallet)
        assert_equal(after_replay.mempool, frozenset({commit["txid"]}))
        # Replaying an exact durable commit cannot reserve another budget or
        # create another transaction.
        assert_equal(
            after_replay.provider_budget["user_paid"]
            ["reserved_network_fee_satoshis"],
            after_commit.provider_budget["user_paid"]
            ["reserved_network_fee_satoshis"])

        # INT-04: accepted into the mempool is not recipient settlement. Read
        # the same local observation through all documented session views.
        lookup = {"request_id": submit_request_id}

        def assert_session_views(expected_status, confirmed):
            session = client.getdigidollarsendsession(lookup)
            listed = [entry for entry in client.listdigidollarsendsessions(
                {"active_only": False})["sessions"]
                if entry["request_id"] == submit_request_id]
            assert_equal(len(listed), 1)
            refreshed = client.resolvepaymastersession(lookup, "refresh")["session"]
            for view in (session, listed[0], refreshed, send()):
                assert_equal(view["status"], expected_status)
                assert_equal(view["payment_confirmed"], confirmed)
                assert_equal(view["payment_view"], session["payment_view"])
            return session

        # Advance the relay clock until the submitted transaction reaches
        # the client. A frozen mock clock would also freeze inventory relay.
        def relayed():
            nonlocal after_expiry
            if commit["txid"] in self.nodes[1].getrawmempool():
                return True
            after_expiry += 1
            for node in self.nodes:
                node.setmocktime(after_expiry)
            return False

        self.wait_until(relayed)
        self.sync_mempools()
        # The local submit RPC above commits a transaction, but does not send
        # PMRESULT. Drain the already authorized wire submit and consume its
        # signed result before checking high-level session views. Do not ask
        # send() to progress against stale pre-commit capacity in this gap.
        harness.deliver_committed_result(submit_request_id, commit["txid"])
        self.wait_until(lambda: send().get("txid") == commit["txid"])
        pending = assert_session_views("pending", False)
        observation = pending["payment_view"]["payment"]
        assert_equal(observation["observation_available"], True)
        assert_equal(observation["confirmations"], 0)
        assert_equal(observation["in_mempool"], True)
        assert "block_hash" not in observation

        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(
            lambda: recipient_wallet.getdigidollarbalance()["total"] == 500)
        assert_equal(client.getdigidollarbalance()["total"], 905)
        # Resume exclusively through the documented high-level client API.
        self.wait_until(lambda: send()["payment_confirmed"])
        paid = client.getdigidollarsendsession({"request_id": submit_request_id})
        assert_equal(paid["status"], "success")
        assert_equal(send()["payment_view"], paid["payment_view"])
        assert_raises_rpc_error(-4, "PAYMASTER_REQUEST_ID_CONFLICT",
            client.senddigidollar, client.getdigidollaraddress(), 500, "", 0, None, "cents", options)
        changed_cap = dict(options, maximum_paymaster_fee_cents=101)
        assert_raises_rpc_error(-4, "PAYMASTER_REQUEST_ID_CONFLICT",
            client.senddigidollar, recipient, 500, "", 0, None, "cents", changed_cap)
        proof = paid["payment_view"]["payment"]
        assert_equal(proof["txid"], commit["txid"])
        assert_equal(proof["recipient"]["amount_cents"], 500)
        assert_equal(proof["confirmations"], 1)
        # INT-05: bind the receipt to the recipient output, not same-value
        # change or the provider service fee; verify the observed local tip.
        assert_equal(proof["recipient"]["vout"], 0)
        decoded = provider.decoderawtransaction(provider.gettransaction(commit["txid"])["hex"])
        assert_equal(proof["recipient"]["script_pub_key"], decoded["vout"][0]["scriptPubKey"]["hex"])
        assert_equal(proof["block_hash"], self.nodes[1].getbestblockhash())
        assert_equal(paid["payment_view"]["observed_tip_height"], self.nodes[1].getblockcount())
        assert_equal(paid["payment_view"]["observed_tip_hash"], self.nodes[1].getbestblockhash())
        assert_session_views("success", True)

        # INT-06: terminal status does not waive canonical order validation.
        # Valid but different options must conflict, not start another payment.
        original_inputs = paid["reserved_user_inputs"]
        assert original_inputs
        before_retries = value_snapshot(self.nodes[0], provider, client, recipient_wallet)
        sessions_before = client.listdigidollarsendsessions({"active_only": False})["count"]
        txcount_before = client.getwalletinfo()["txcount"]
        mutations = (
            (501, None, {}),
            (500, [{"txid": "01" * 32, "vout": 0}], {}),
            (500, None, {"privacy": "high"}),
            (500, None, {"selection": "privacy_weighted"}),
            (500, None, {"maximum_provider_attempts": 2}),
            (500, None, {"fee_mode": "auto"}),
            (500, None, {"subtract_paymaster_fee_from_amount": True}),
        )
        for amount, inputs, changes in mutations:
            assert_raises_rpc_error(
                -4, "PAYMASTER_REQUEST_ID_CONFLICT", client.senddigidollar,
                recipient, amount, "", 0, inputs, "cents", dict(options, **changes))
        # Explicit saved inputs and equivalent dollars/cents are the SAME order.
        for replay in (
                client.senddigidollar(recipient, 500, "", 0, original_inputs, "cents",
                                     dict(options, retry_transport=True)),
                client.senddigidollar(recipient, 500, "", 0, original_inputs, "cents", options),
                client.senddigidollar(address=recipient, amount=Decimal("5.00"),
                                     amount_unit="dollars", options=options)):
            assert_equal(replay["session_id"], paid["session_id"])
            assert_equal(replay["txid"], commit["txid"])
            assert_equal(replay["status"], "success")
        assert_equal(client.listdigidollarsendsessions({"active_only": False})["count"], sessions_before)
        assert_equal(client.getwalletinfo()["txcount"], txcount_before)
        assert_snapshot_equal(before_retries, value_snapshot(
            self.nodes[0], provider, client, recipient_wallet))
        assert_equal(client.getbalance(), 0)
        # INT-07: this payment belongs to submit_client, not the earlier client.
        self.nodes[1].unloadwallet("submit_client")
        self.nodes[1].loadwallet("submit_client")
        client = self.nodes[1].get_wallet_rpc("submit_client")
        harness.client = client
        self.wait_until(lambda: client.getpaymasterclientinfo()["ready"])
        recovered_receipt = client.getdigidollarsendsession({"request_id": submit_request_id})
        assert_equal(recovered_receipt["payment_view"], paid["payment_view"])
        assert_equal(send()["txid"], commit["txid"])
        assert_equal(send()["status"], "success")
        check_public_transaction_metadata()

        # A single sub-DD fee is intentionally below the minimum ordinary DD
        # output.  Recycle the successor once more so all_excess can prove its
        # intended batching contract rather than manufacture dust.
        second_options, _, second_send = harness.wait_for_quote(
            "550e8400-e29b-41d4-a716-446655441003", recipient, 500)
        second_authorization = harness.authorize_quote(
            second_options, second_send)
        second_commit = provider.submitpaymasterdigidollar(
            second_authorization["psbt"])
        assert_equal(len(second_commit["txid"]), 64)
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(
            lambda: recipient_wallet.getdigidollarbalance()["total"] == 1_000)
        assert_equal(client.getdigidollarbalance()["total"], 310)

        self.log.info("Carrier release preview is inert and plan-bound")
        self.restart_node(0, paymaster_node_args(provider_node=0))
        self.nodes[0].setmocktime(after_expiry)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        provider = self.nodes[0].get_wallet_rpc("provider")
        recipient_wallet = self.nodes[0].get_wallet_rpc("recipient")
        harness.provider = provider
        harness.provider_cli = self.nodes[0].cli("-rpcwallet=provider")

        self.log.info("Automatic service excludes manual processing RPCs")
        provider.setpaymasterruntimesettings({
            "operation_mode": "automatic",
            "autostart": False,
        })
        provider.startpaymaster()
        assert_raises_rpc_error(
            -4, "PAYMASTER_AUTOMATIC_SERVICE_ACTIVE",
            provider.processpaymasterrequests)
        assert_raises_rpc_error(
            -4, "PAYMASTER_AUTOMATIC_SERVICE_ACTIVE",
            provider.processpaymastersubmits)
        provider.stoppaymaster()
        provider.setpaymasterruntimesettings({
            "operation_mode": "manual",
            "autostart": False,
        })

        self.log.info("Carrier excess withdrawal preserves every 1 DD base")
        liquidity_before_excess = provider.getpaymasterliquiditystatus()
        self.log.info(
            "Carrier accounting before withdrawal: %s",
            {
                "base": liquidity_before_excess["carrier_base_cents"],
                "excess": liquidity_before_excess[
                    "carrier_withdrawable_excess_cents"],
                "pool": [
                    (entry["purpose"], entry["state"], entry["dd_cents"])
                    for entry in provider.getpaymasterpoolinfo()["pool"]
                    if entry["asset"] == "dd_carrier"
                ],
            })
        assert_equal(
            liquidity_before_excess["carrier_withdrawable_excess_cents"] > 0,
            True)
        before_excess_preview = value_snapshot(
            self.nodes[0], provider, client, recipient_wallet)
        available_before_excess = provider.getdigidollarbalance()["total"]
        excess_preview = provider.withdrawpaymastercarrier({
            "mode": "all_excess",
        })
        assert_equal(excess_preview["executed"], False)
        assert_equal(excess_preview["withdrawable_excess_cents"] > 0, True)
        assert_equal(excess_preview["source_carriers"] > 0, True)
        assert_equal(
            excess_preview["retained_carrier_cents"],
            excess_preview["source_carriers"] * 100)
        assert_snapshot_equal(
            before_excess_preview,
            value_snapshot(self.nodes[0], provider, client, recipient_wallet))
        execution_preview = provider.withdrawpaymastercarrier({
            "mode": "all_excess",
        })
        excess_result = provider.withdrawpaymastercarrier({
            "mode": "all_excess",
            "execute": True,
            "plan_id": execution_preview["plan_id"],
        })
        assert_equal(excess_result["executed"], True)
        assert_equal(len(excess_result["txid"]), 64)
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: provider.getpaymasterliquiditystatus()[
            "carrier_withdrawable_excess_cents"] == 0)
        assert_equal(
            provider.getdigidollarbalance()["total"],
            available_before_excess +
            excess_preview["withdrawable_excess_cents"])

        carrier = next(entry for entry in provider.getpaymasterpoolinfo()["pool"]
                       if entry["purpose"] == "operational" and
                       entry["asset"] == "dd_carrier" and
                       entry["state"] == "available")

        before_preview = value_snapshot(
            self.nodes[0], provider, client, recipient_wallet)
        preview = provider.withdrawpaymastercarrier({
            "mode": "release_slot", "txid": carrier["txid"],
            "vout": carrier["vout"],
        })
        assert_equal(preview["executed"], False)
        after_preview = value_snapshot(
            self.nodes[0], provider, client, recipient_wallet)
        assert_snapshot_equal(before_preview, after_preview)

        release_policy = default_liquidity_policy(True)
        release_policy["target_operational_carriers"] = 2
        provider.setpaymasterliquiditypolicy(release_policy)
        assert_raises_rpc_error(
            -4, "PAYMASTER_CARRIER_WITHDRAWAL_PLAN_CHANGED",
            provider.withdrawpaymastercarrier,
            {"mode": "release_slot", "execute": True,
             "plan_id": preview["plan_id"]})

        release_preview = provider.withdrawpaymastercarrier({
            "mode": "release_slot", "txid": carrier["txid"],
            "vout": carrier["vout"],
        })
        released = provider.withdrawpaymastercarrier({
            "mode": "release_slot", "execute": True,
            "plan_id": release_preview["plan_id"],
        })
        assert_equal(released["executed"], True)
        assert_equal(released["operational_carrier_target"], 1)

        # Earlier transaction contract cases may also consume the operational
        # DGB slot. Restore that independent asset while one valid carrier is
        # still present, so the automatic scenario below has exactly one
        # missing carrier and cannot legitimately choose DGB maintenance.
        restored_targets = {
            "admission_dgb_slots": 3,
            "operational_dgb_slots": 1,
            "admission_carrier_slots": 3,
            "operational_carrier_slots": 1,
        }
        restored_preview = harness.provider_cli.preparepaymasterpool(
            restored_targets)
        restored_targets["execute"] = True
        restored_targets["plan_id"] = restored_preview["plan_id"]
        restored_dgb = harness.provider_cli.preparepaymasterpool(
            restored_targets)
        if restored_dgb["executed"]:
            self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
            self.sync_blocks()

        # Empty the operational-carrier target deliberately.  The wallet has
        # two independently prepared carriers at this point; leaving either
        # one available would make a later target of one already satisfied and
        # would exercise DGB replenishment instead of carrier replenishment.
        remaining_carrier = next(
            entry for entry in provider.getpaymasterpoolinfo()["pool"]
            if entry["purpose"] == "operational" and
            entry["asset"] == "dd_carrier" and
            entry["state"] == "available")
        final_release_preview = provider.withdrawpaymastercarrier({
            "mode": "release_slot", "txid": remaining_carrier["txid"],
            "vout": remaining_carrier["vout"],
        })
        released = provider.withdrawpaymastercarrier({
            "mode": "release_slot", "execute": True,
            "plan_id": final_release_preview["plan_id"],
        })
        assert_equal(released["executed"], True)
        assert_equal(released["operational_carrier_target"], 0)

        self.log.info(
            "A released final carrier is a deliberate stopped target, not an automatic repair")
        provider.setpaymasterruntimesettings({
            "operation_mode": "automatic",
            "autostart": False,
        })
        released_liquidity = provider.getpaymasterliquiditystatus()
        assert_equal(
            released_liquidity["targets_satisfy_provider_policy"], False)
        assert_equal(
            released_liquidity["maintenance_state"],
            "waiting_for_target_configuration")
        released_info = provider.getpaymasterinfo()
        assert_equal(released_info["ready"], False)
        assert (
            "PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE" in
            released_info["readiness_errors"])
        refused_start = provider.startpaymaster()
        assert_equal(refused_start["running"], False)
        assert_equal(refused_start["ready"], False)
        assert (
            "PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE" in
            refused_start["readiness_errors"])

        def carrier_policy(*, automatic=True, approved=True,
                           per_transaction=200_000_000,
                           per_hour=500_000_000,
                           per_day=1_000_000_000):
            """Return one explicit operational-carrier recovery policy."""
            policy = default_liquidity_policy(carriers=True)
            policy.update({
                "automatic_replenishment": automatic,
                "paid_maintenance_approved": approved,
                "maximum_maintenance_fee_per_transaction_satoshis":
                    per_transaction,
                "maximum_maintenance_fee_per_hour_satoshis": per_hour,
                "maximum_maintenance_fee_per_day_satoshis": per_day,
            })
            return policy

        def set_liquidity_policy_when_idle(policy):
            """Wait for bounded in-flight work after stopping the provider."""
            self.wait_until(lambda: not try_rpc(
                -4, "PAYMASTER_PROVIDER_BUSY",
                provider.setpaymasterliquiditypolicy, policy))

        def release_operational_carrier():
            """Release exactly one confirmed operational carrier and target."""
            entry = next(
                candidate
                for candidate in provider.getpaymasterpoolinfo()["pool"]
                if candidate["purpose"] == "operational" and
                candidate["asset"] == "dd_carrier" and
                candidate["state"] == "available")
            release = provider.withdrawpaymastercarrier({
                "mode": "release_slot",
                "txid": entry["txid"],
                "vout": entry["vout"],
            })
            result = provider.withdrawpaymastercarrier({
                "mode": "release_slot",
                "execute": True,
                "plan_id": release["plan_id"],
            })
            assert_equal(result["executed"], True)
            assert_equal(result["operational_carrier_target"], 0)
            return entry

        self.log.info(
            "Automatic carrier maintenance respects disabled and approval gates")
        mempool_before_maintenance = set(self.nodes[0].getrawmempool())
        provider.setpaymasterliquiditypolicy(
            carrier_policy(automatic=False, approved=True))
        disabled_start = provider.startpaymaster()
        assert_equal(disabled_start["running"], False)
        assert_equal(disabled_start["ready"], False)
        assert (
            "PAYMASTER_OPERATIONAL_SLOT_MISSING" in
            disabled_start["readiness_errors"])
        assert_equal(set(self.nodes[0].getrawmempool()),
                     mempool_before_maintenance)

        provider.setpaymasterliquiditypolicy(
            carrier_policy(automatic=True, approved=False))
        unapproved_start = provider.startpaymaster()
        assert_equal(unapproved_start["running"], True)
        assert_equal(unapproved_start["ready"], False)
        assert_equal(unapproved_start["service_state"],
                     "waiting_for_maintenance_approval")
        self.wait_until(
            lambda: provider.getpaymasterinfo()["service_state"] ==
            "waiting_for_maintenance_approval")
        assert_equal(
            provider.getpaymasterliquiditystatus()["maintenance_state"],
            "waiting_for_maintenance_approval")
        assert_equal(set(self.nodes[0].getrawmempool()),
                     mempool_before_maintenance)
        assert_equal(provider.stoppaymaster()["running"], False)

        self.log.info(
            "Automatic carrier maintenance creates one durable replacement")
        set_liquidity_policy_when_idle(carrier_policy())
        maintenance_start = provider.startpaymaster()
        assert_equal(maintenance_start["running"], True)
        assert_equal(maintenance_start["ready"], False)

        maintenance_txids = set()

        def one_carrier_maintenance_transaction():
            nonlocal maintenance_txids
            maintenance_txids = (
                set(self.nodes[0].getrawmempool()) -
                mempool_before_maintenance)
            return len(maintenance_txids) == 1

        self.wait_until(one_carrier_maintenance_transaction)
        maintenance_txid = next(iter(maintenance_txids))
        maintenance_entries = [
            entry for entry in provider.getpaymasterpoolinfo()["pool"]
            if entry["txid"] == maintenance_txid
        ]
        assert_equal(
            [(entry["purpose"], entry["asset"], entry["state"],
              entry["dd_cents"]) for entry in maintenance_entries],
            [("operational", "dd_carrier", "pending_successor", 100)])
        pending_liquidity = provider.getpaymasterliquiditystatus()
        assert_equal(pending_liquidity["operational_carriers"]["ready"], 0)
        assert_equal(pending_liquidity["operational_carriers"]["pending"], 1)
        assert_equal(pending_liquidity["operational_carriers"]["missing"], 0)
        assert_equal(pending_liquidity["maintenance_state"],
                     "waiting_for_liquidity_confirmation")

        # Pending successors count toward the target. Multiple scheduler ticks
        # must neither spend another ordinary DD input nor reserve another
        # maintenance budget while the first transaction awaits confirmation.
        duplicate_check_at = time.monotonic() + 2
        self.wait_until(lambda: time.monotonic() >= duplicate_check_at)
        assert_equal(
            set(self.nodes[0].getrawmempool()) - mempool_before_maintenance,
            maintenance_txids)

        self.log.info(
            "Pending carrier maintenance survives restart without duplication")
        self.restart_node(0, paymaster_node_args(provider_node=0))
        self.nodes[0].setmocktime(after_expiry)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        provider = self.nodes[0].get_wallet_rpc("provider")
        harness.provider_node = self.nodes[0]
        harness.provider = provider
        harness.provider_cli = self.nodes[0].cli("-rpcwallet=provider")
        restarted_start = provider.startpaymaster()
        assert_equal(restarted_start["running"], True)
        self.wait_until(
            lambda: provider.getpaymasterinfo()["service_state"] ==
            "waiting_for_liquidity_confirmation")
        assert_equal(
            set(self.nodes[0].getrawmempool()) - mempool_before_maintenance,
            maintenance_txids)

        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()

        def carrier_maintenance_confirmed():
            status = provider.getpaymasterliquiditystatus()
            return (
                status["operational_carriers"]["ready"] == 1 and
                status["operational_carriers"]["pending"] == 0 and
                status["operational_carriers"]["missing"] == 0 and
                provider.getpaymasterinfo()["service_state"] == "active")

        self.wait_until(carrier_maintenance_confirmed)
        confirmed_carriers = [
            entry for entry in provider.getpaymasterpoolinfo()["pool"]
            if entry["txid"] in maintenance_txids and
            entry["purpose"] == "operational" and
            entry["asset"] == "dd_carrier" and
            entry["state"] == "available" and
            entry["dd_cents"] == 100
        ]
        assert_equal(len(confirmed_carriers), 1)

        self.log.info(
            "Rolling maintenance budget blocks a second paid replacement")
        assert_equal(provider.stoppaymaster()["running"], False)
        # Stop rejects new work but deliberately lets a bounded scheduler step
        # release its exclusive guard.  Use an idempotent policy write as a
        # barrier before the multi-RPC release sequence.
        set_liquidity_policy_when_idle(carrier_policy())
        release_operational_carrier()
        set_liquidity_policy_when_idle(carrier_policy(
            per_transaction=200_000_000,
            per_hour=200_000_000,
            per_day=200_000_000))
        budget_mempool = set(self.nodes[0].getrawmempool())
        budget_start = provider.startpaymaster()
        assert_equal(budget_start["running"], True)

        def maintenance_budget_exhausted():
            info = provider.getpaymasterinfo()
            return (
                info["service_state"] ==
                "waiting_for_maintenance_approval")

        self.wait_until(maintenance_budget_exhausted)
        assert_equal(set(self.nodes[0].getrawmempool()), budget_mempool)
        exhausted_liquidity = provider.getpaymasterliquiditystatus()
        assert_equal(exhausted_liquidity["operational_carriers"]["ready"], 0)
        assert_equal(exhausted_liquidity["operational_carriers"]["pending"], 0)
        assert_equal(exhausted_liquidity["operational_carriers"]["missing"], 1)
        assert_equal(
            exhausted_liquidity["maintenance_fee_spent_last_hour_satoshis"] >
            0,
            True)
        assert_equal(provider.stoppaymaster()["running"], False)

        self.log.info("Reputation listing and clearing have deterministic contracts")
        records = client.getpaymasterreputation()
        assert records, "Completed payments must produce nonempty reliability records"
        assert_equal(client_cli.getpaymasterreputation(), records)
        assert_equal(records, sorted(records, key=lambda item: item["provider_id"]))
        provider_id = records[0]["provider_id"]
        assert_equal(client.getpaymasterreputation(provider_id), [records[0]])
        assert_equal(client_cli.getpaymasterreputation(provider_id), [records[0]])
        assert_equal(client.clearpaymasterreputation(provider_id)["cleared"], 1)
        assert_equal(client.getpaymasterreputation(provider_id), [])
        remaining_records = len(client.getpaymasterreputation())
        assert_equal(client.clearpaymasterreputation()["cleared"],
                     remaining_records)
        assert_equal(client.getpaymasterreputation(), [])


if __name__ == "__main__":
    PaymasterRPCContractsTest().main()
