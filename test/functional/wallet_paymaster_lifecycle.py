#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Crash/backup recovery, idempotency, and lock-state tests for Paymaster work."""

from test_framework.authproxy import JSONRPCException
from test_framework.paymaster import (
    PaymasterFunctionalHarness,
    default_liquidity_policy,
    paymaster_node_args,
)
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import (
    assert_equal,
    assert_raises_rpc_error,
)


class PaymasterLifecycleTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [
            paymaster_node_args(provider_node=0),
            paymaster_node_args(),
        ]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)
        parser.add_argument("--client-without-change", action="store_true",
                            help="Run payment/restart recovery without client change; reserve-only scenarios use the default variant")
        parser.add_argument("--announcement-refresh-only", action="store_true",
                            help="Only test announcement renewal and quote preparation without mining")

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def wait_chain_ready(self):
        # A completed peer handshake does not prove that a killed provider has
        # recovered its chainstate or txindex. This fixture tests recovery after
        # catchup, not service startup against deliberately missing chain data.
        self.sync_blocks()
        for node in self.nodes:
            self.wait_until(lambda node=node: (
                node.getindexinfo().get("txindex", {}).get("synced", False)
                and node.getindexinfo()["txindex"]["best_block_height"] == node.getblockcount()))
            node.syncwithvalidationinterfacequeue()

    def stop_provider(self, provider):
        # The automatic worker owns a nonblocking wallet work guard. Only its
        # exact, transient exclusion signal may be retried; never retry signing,
        # payment submission, or arbitrary RPC failures here.
        result = None

        def stopped():
            nonlocal result
            try:
                result = provider.stoppaymaster()
            except JSONRPCException as error:
                if error.error.get("code") == -4 and error.error.get("message") == "PAYMASTER_PROVIDER_BUSY":
                    return False
                raise
            assert_equal(result["running"], False)
            return True

        self.wait_until(stopped, timeout=30)
        assert_equal(provider.getpaymasterinfo()["running"], False)
        return result

    def check_announcement_refresh_without_mining(self, harness):
        provider, client = harness.provider, harness.client
        harness.fund_client_dd(1643)
        self.wait_chain_ready()
        assert_equal(provider.startpaymaster()["running"], True)
        preview_options = {"subtract_paymaster_fee_from_amount": True}
        self.wait_until(lambda: bool(client.getpaymasteroffers(1643, preview_options)))
        old_offer = client.getpaymasteroffers(1643, preview_options)[0]
        tips = [node.getbestblockhash() for node in self.nodes]
        mempools = [node.getrawmempool() for node in self.nodes]
        for node in self.nodes:
            node.setmocktime(old_offer["expires_at"] - 4)
        recipient = provider.getdigidollaraddress()
        options = {
            "fee_mode": "paymaster",
            "request_id": "e5147297-9473-4cb6-98fc-000000000001",
            "maximum_paymaster_fee_cents": 100,
            "subtract_paymaster_fee_from_amount": True,
            "prepare_only": True,
        }
        # An old/manual provider still advertises an unexpired offer. It must
        # not cause a new four-second intent or reserve the client's inputs.
        assert_raises_rpc_error(-4, "PAYMASTER_ANNOUNCEMENT_EXPIRING",
                                client.senddigidollar, recipient, 1643, "", 0,
                                None, "cents", options)
        assert_equal(client.getdigidollarsendsession({
            "request_id": options["request_id"]})["reserved_user_inputs"], [])

        self.stop_provider(provider)
        provider.setpaymasterruntimesettings({"operation_mode": "automatic", "autostart": False})
        assert_equal(provider.startpaymaster()["running"], True)
        self.wait_until(lambda: any(offer["expires_at"] > old_offer["expires_at"]
                                   for offer in client.getpaymasteroffers(1643, preview_options)))
        old_offer = client.getpaymasteroffers(1643, preview_options)[0]
        for node in self.nodes:
            node.setmocktime(old_offer["expires_at"] - 120)
        self.wait_until(lambda: any(offer["expires_at"] > old_offer["expires_at"]
                                   for offer in client.getpaymasteroffers(1643, preview_options)))
        renewed = client.getpaymasteroffers(1643, preview_options)[0]
        assert_equal(renewed["provider_id"], old_offer["provider_id"])
        assert_equal(renewed["offer_id"], old_offer["offer_id"])
        # Cross the old deadline without a block. The replacement must remain
        # usable and the exact-gross payment must reach review without signing.
        for node in self.nodes:
            node.setmocktime(old_offer["expires_at"] + 2)
        options["request_id"] = "e5147297-9473-4cb6-98fc-000000000002"
        prepared = {}

        def ready_for_review():
            nonlocal prepared
            prepared = client.senddigidollar(recipient, 1643, "", 0, None, "cents", options)
            return prepared.get("authorization_required", False)

        self.wait_until(ready_for_review, timeout=60)
        assert_equal(prepared["payment_cents"], 1634)
        assert_equal(prepared["service_fee_cents"], 9)
        assert_equal(prepared["user_total_cents"], 1643)
        assert_equal([node.getbestblockhash() for node in self.nodes], tips)
        assert_equal([node.getrawmempool() for node in self.nodes], mempools)
        self.log.info("Announcement renewed and exact offer prepared without mining or payment authorization")

    def run_test(self):
        harness = PaymasterFunctionalHarness(self)
        provider, client = harness.create_wallets()
        harness.fund_and_configure(
            operation_mode="manual", carrier_cents=3_000 if self.options.announcement_refresh_only else 1_000)
        if self.options.announcement_refresh_only:
            self.check_announcement_refresh_without_mining(harness)
            return

        self.log.info("An authorized submit survives an abrupt provider process exit")
        initial_client_cents = 101 if self.options.client_without_change else 500
        harness.fund_client_dd(initial_client_cents)
        assert_equal(provider.startpaymaster()["running"], True)
        recipient = provider.getdigidollaraddress()
        request_id = "72f58f36-babf-4e84-a830-f3e055f5bf54"
        options, _, resume_send = harness.wait_for_quote(
            request_id, recipient, 100)
        unsigned_psbt = resume_send()["psbt"]
        authorized = harness.authorize_quote(options, resume_send)
        assert_equal(authorized["session_state"], "PENDING_PROVIDER")
        mempool_before = set(self.nodes[0].getrawmempool())

        # Preserve an older real SQLite image containing the authorized PSBT,
        # but no provider result. It will be restored after the payment confirms.
        authorized_backup = self.nodes[1].datadir_path / "authorized-client.bak"
        client.backupwallet(authorized_backup)
        signed_session = client.getdigidollarsendsession({"request_id": request_id})

        # Kill only this test's child process, without RPC shutdown/DB flushing.
        # Wallet transactions already committed by the quote must survive.
        provider_node = self.nodes[0]
        provider_node.process.kill()
        crash_exit = provider_node.process.wait(timeout=60 * self.options.timeout_factor)
        assert crash_exit != 0
        assert provider_node.is_node_stopped(expected_ret_code=crash_exit)
        self.start_node(0, paymaster_node_args(provider_node=0))
        self.connect_nodes(0, 1)
        self.wait_chain_ready()
        provider = self.nodes[0].get_wallet_rpc("provider")
        provider.setpaymasterruntimesettings({
            "operation_mode": "automatic",
            "autostart": False,
        })
        assert_equal(provider.startpaymaster()["running"], True)

        completed = {}
        transport_retried = False

        def automatic_submit_completed():
            nonlocal completed, transport_retried
            try:
                completed = resume_send()
            except JSONRPCException as error:
                # The client may have connected while the provider was down.
                # Terminal transport failures need an explicit retry, not more
                # polling. Retry once, preserving the signed payment authority.
                if (transport_retried or error.error.get("code") != -4 or
                        error.error.get("message") not in (
                            "PAYMASTER_PROXY_OR_ENDPOINT_UNREACHABLE",
                            "PAYMASTER_DIRECT_CONNECTION_FAILED")):
                    raise
                transport_retried = True
                persisted = client.getdigidollarsendsession({"request_id": request_id})
                assert_equal(persisted["session_id"], signed_session["session_id"])
                assert_equal(persisted["reserved_user_inputs"], signed_session["reserved_user_inputs"])
                options["retry_transport"] = True
                try:
                    completed = resume_send()
                finally:
                    options.pop("retry_transport")
            return (completed.get("processed", False) and
                    completed.get("session_state") == "MEMPOOL")

        self.wait_until(automatic_submit_completed)
        # The session RPC keeps nullable fields present. Once a signed result
        # exists, its status and sequence must have their documented types.
        resolved = client.resolvepaymastersession(
            {"request_id": request_id}, "refresh")
        assert isinstance(resolved["attempt"], dict)
        assert resolved["recovery"] is None
        assert isinstance(resolved["result_status"], str)
        assert type(resolved["result_sequence"]) is int
        # Observation time describes the response, not the durable nested session.
        assert type(resolved["observed_at"]) is int
        assert resolved["observed_at"] > 0
        assert "observed_at" not in resolved["session"]
        session_status = client.getdigidollarsendsession({"request_id": request_id})
        assert type(session_status["observed_at"]) is int
        assert session_status["observed_at"] > 0
        payment_txid = completed["txid"]
        assert payment_txid in self.nodes[0].getrawmempool()
        assert_equal(
            set(self.nodes[0].getrawmempool()) - mempool_before,
            {payment_txid})

        # Exact retries are idempotent both before and after confirmation.
        replayed = resume_send()
        assert_equal(replayed["txid"], payment_txid)
        assert_equal(len(self.nodes[0].getrawmempool()), 1)
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: client.getdigidollarsendsession({
            "request_id": request_id,
        })["session_state"] == "CONFIRMED")
        confirmed = resume_send()
        assert_equal(confirmed["txid"], payment_txid)
        # The provider's 50 bps policy rounds this one-dollar payment to one
        # cent, charged in addition to the recipient amount.
        assert_equal(client.getdigidollarbalance()["total"], initial_client_cents - 101)

        self.log.info("An older authorized client backup cannot create a second payment")
        self.stop_provider(provider)
        # Let the provider discard its detailed replay journal. A stopped
        # provider cannot deliver a result to the restored client below.
        self.generatetoaddress(self.nodes[0], 240, provider.getnewaddress())
        self.wait_chain_ready()
        self.wait_until(lambda: provider.getdigidollarsendsession({
            "request_id": request_id})["provider_attempts"] == 0)
        # A refill mined in the same interval can still be waiting for
        # wallet notification after the payment journal has been pruned.
        self.wait_until(lambda: provider.getpaymasterfinancestatus({"limit": 100})[
            "pool_capital"]["pending_maintenance_transactions"] == 0)
        finance_before_restore = provider.getpaymasterfinancestatus({"limit": 100})
        # Valuation time is generated by each RPC, not a durable ledger field.
        finance_before_restore.pop("valuation_time")
        self.sync_mempools()
        mempools_before_restore = [set(node.getrawmempool()) for node in self.nodes]
        self.nodes[1].unloadwallet("client")
        try:
            for transport in ("rpc", "cli"):
                for entry in ("refresh", "resolve", "result", "send", "psbt"):
                    self.log.info("Reconcile restored authorization through %s/%s", transport, entry)
                    restore_name = f"authorized_{transport}_{entry}"
                    # Each restore gets its own clock. Expired CLI observations
                    # must not carry over to a live retry_same authorization.
                    expired = transport == "cli" and entry != "resolve"
                    self.nodes[1].setmocktime(authorized["expires_at"] + 1 if expired else 0)
                    self.nodes[1].restorewallet(restore_name, authorized_backup)
                    restored_client = self.nodes[1].get_wallet_rpc(restore_name)
                    try:
                        # Never run two loaded copies of the same wallet during this check.
                        harness.client = restored_client
                        restored_session = restored_client.getdigidollarsendsession({
                            "request_id": request_id})
                        assert_equal(restored_session["session_id"], signed_session["session_id"])
                        assert_equal(restored_session["reserved_user_inputs"],
                                     signed_session["reserved_user_inputs"])
                        restored_budget = restored_client.getpaymasterclientsafetystatus()
                        # A rescan with wallet change finds the exact payment;
                        # startup maintenance now settles it before any RPC.
                        # Without change, the action below must still recover
                        # the exact transaction through txindex.
                        pending_observation = self.options.client_without_change
                        assert_equal(restored_session["session_state"],
                                     "PENDING_PROVIDER" if pending_observation else "CONFIRMED")
                        assert_equal(restored_budget["active_reservations"], int(pending_observation))
                        assert_equal(restored_budget["spent_service_fee_last_day_cents"],
                                     0 if pending_observation else 1)
                        if not pending_observation:
                            assert_equal(restored_session["txid"], payment_txid)
                        # Exact chain evidence settles this old authorization without any
                        # provider response, new signature, broadcast or second fee.
                        api = (self.nodes[1].cli(f"-rpcwallet={restore_name}")
                               if transport == "cli" else restored_client)
                        lookup = {"request_id": request_id}
                        # A status read preserves the original state. Refresh is
                        # itself a reconciliation entry point and would settle
                        # the no-change payment ahead of the other four paths.
                        assert_equal(api.getdigidollarsendsession(lookup)["session_state"],
                                     restored_session["session_state"])
                        assert_equal(api.getpaymasterclientsafetystatus()["active_reservations"],
                                     int(pending_observation))
                        if entry in ("refresh", "resolve"):
                            if entry == "refresh":
                                reconciled = api.resolvepaymastersession(lookup, "refresh")
                            elif pending_observation:
                                reconciled = api.resolvepaymastersession(lookup, "retry_same")
                            else:
                                assert_raises_rpc_error(-4, "PAYMASTER_SESSION_ACTION_NOT_ALLOWED",
                                                        api.resolvepaymastersession, lookup, "retry_same")
                                reconciled = api.resolvepaymastersession(lookup, "refresh")
                            assert_equal(reconciled["session"]["payment_confirmed"], True)
                            assert_equal(reconciled["session"]["txid"], payment_txid)
                            assert_equal(reconciled["artifact"], "final_transaction")
                            assert reconciled["result_status"] is None
                        elif entry == "result":
                            reconciled = api.processpaymasterresult(request_id)
                            assert_equal(reconciled["processed"], pending_observation)
                            assert "result_status" not in reconciled
                        elif entry == "send":
                            reconciled = api.senddigidollar(
                                recipient, 100, "", 0, None, "cents", options)
                            assert_equal(reconciled.get("processed", False), pending_observation)
                        else:
                            assert_raises_rpc_error(-4, "PAYMASTER_AUTHORIZATION_COMMITMENT_MISMATCH",
                                                    api.walletprocesspaymasterpsbt, unsigned_psbt, "11" * 32)
                            reconciled = api.walletprocesspaymasterpsbt(unsigned_psbt)
                            # Terminal replay has no transport operation.
                            assert "queued" not in reconciled
                            assert "connection_pending" not in reconciled
                        if entry not in ("refresh", "resolve"):
                            assert_equal(reconciled["session_state"], "CONFIRMED")
                            assert_equal(reconciled["txid"], payment_txid)
                        # Read-only reconciliation still creates no provider receipt.
                        snapshot = api.resolvepaymastersession(lookup, "refresh")
                        assert snapshot["result_status"] is None
                        assert_equal(snapshot["authorization_may_exist"], True)
                        assert_equal(snapshot["unsigned_closed"], False)
                        # Repeated result processing returns the known txid even without
                        # another provider envelope and never spends the fee twice.
                        repeated = api.processpaymasterresult(request_id)
                        assert_equal(repeated["processed"], False)
                        assert_equal(repeated["txid"], payment_txid)
                        settled_budget = restored_client.getpaymasterclientsafetystatus()
                        assert_equal(settled_budget["active_reservations"], 0)
                        assert_equal(settled_budget["spent_service_fee_last_day_cents"], 1)
                        restored_client.resolvepaymastersession({"request_id": request_id}, "refresh")
                        assert_equal(restored_client.getpaymasterclientsafetystatus()[
                            "spent_service_fee_last_day_cents"], 1)
                        assert_equal([set(node.getrawmempool()) for node in self.nodes],
                                     mempools_before_restore)
                        finance_after_restore = provider.getpaymasterfinancestatus({"limit": 100})
                        finance_after_restore.pop("valuation_time")
                        assert_equal(finance_after_restore, finance_before_restore)
                        self.nodes[1].unloadwallet(restore_name)
                        self.nodes[1].loadwallet(restore_name)
                        restored_client = self.nodes[1].get_wallet_rpc(restore_name)
                        durable = restored_client.getdigidollarsendsession({"request_id": request_id})
                        assert_equal(durable["session_state"], "CONFIRMED")
                        assert_equal(durable["txid"], payment_txid)
                    finally:
                        self.nodes[1].unloadwallet(restore_name)
        finally:
            self.nodes[1].setmocktime(0)
            self.nodes[1].loadwallet("client")
            client = self.nodes[1].get_wallet_rpc("client")
            harness.client = client

        if self.options.client_without_change:
            return

        self.log.info("Pending replenishment counts toward targets across restart")
        expanded = default_liquidity_policy(carriers=True)
        expanded.update({
            "target_admission_dgb": 4,
            "target_operational_dgb": 2,
            "target_admission_carriers": 4,
            "target_operational_carriers": 2,
        })
        provider.setpaymasterliquiditypolicy(expanded)
        assert_equal(provider.startpaymaster()["running"], True)

        # Recurring maintenance fills carriers first, then waits for their
        # confirmation before funding DGB. Pending slots count toward their
        # own target; they do not imply that all asset targets are filled.
        self.wait_until(lambda: all(
            provider.getpaymasterliquiditystatus()[key]["missing"] == 0
            for key in ("admission_carriers", "operational_carriers")))
        first_mempool = set(self.nodes[0].getrawmempool())
        assert_equal(len(first_mempool), 1)
        first_status = provider.getpaymasterliquiditystatus()
        assert_equal(first_status["maintenance_state"], "waiting_for_liquidity_confirmation")
        assert first_status["admission_dgb"]["missing"] + first_status["operational_dgb"]["missing"] > 0
        pending_before = sum(first_status[key]["pending"] for key in (
            "admission_dgb", "operational_dgb", "admission_carriers",
            "operational_carriers"))
        assert pending_before > 0
        for key in ("admission_dgb", "operational_dgb",
                    "admission_carriers", "operational_carriers"):
            counts = first_status[key]
            assert counts["ready"] + counts["pending"] <= counts["target"]

        self.restart_node(0, paymaster_node_args(provider_node=0))
        self.connect_nodes(0, 1)
        self.wait_chain_ready()
        provider = self.nodes[0].get_wallet_rpc("provider")
        assert_equal(provider.getpaymasterinfo()["running"], False)
        assert_equal(set(self.nodes[0].getrawmempool()), first_mempool)
        assert_equal(provider.startpaymaster()["running"], True)

        # Several scheduler passes after a restart must continue the stored
        # operation rather than create another transaction for the same gap.
        self.wait_until(lambda: provider.getpaymasterliquiditystatus()[
            "maintenance_fee_reserved_satoshis"] > 0)
        self.nodes[0].mockscheduler(3)
        assert_equal(provider.getpaymasterliquiditystatus()["maintenance_state"],
                     "waiting_for_liquidity_confirmation")
        assert_equal(set(self.nodes[0].getrawmempool()), first_mempool)

        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: all(
            provider.getpaymasterliquiditystatus()[key]["missing"] == 0
            for key in ("admission_dgb", "operational_dgb",
                        "admission_carriers", "operational_carriers")))
        second_mempool = set(self.nodes[0].getrawmempool())
        assert_equal(len(second_mempool), 1)
        assert not first_mempool & second_mempool
        dgb_pending = provider.getpaymasterliquiditystatus()
        for key in ("admission_dgb", "operational_dgb"):
            assert_equal(dgb_pending[key]["ready"] + dgb_pending[key]["pending"],
                         dgb_pending[key]["target"])
        assert dgb_pending["operational_dgb"]["pending"] > 0
        self.nodes[0].mockscheduler(3)
        assert_equal(set(self.nodes[0].getrawmempool()), second_mempool)
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: all(
            provider.getpaymasterliquiditystatus()[key]["ready"] == expanded["target_" + key]
            for key in ("admission_dgb", "operational_dgb",
                        "admission_carriers", "operational_carriers")))
        final_status = provider.getpaymasterliquiditystatus()
        for key in ("admission_dgb", "operational_dgb",
                    "admission_carriers", "operational_carriers"):
            counts = final_status[key]
            assert_equal(counts["ready"], counts["target"])
            assert_equal(counts["pending"], 0)

        self.log.info("Locked autostart pauses a real replenishment gap")
        self.stop_provider(provider)
        locked_targets = dict(expanded)
        locked_targets.update({
            "target_admission_dgb": 5,
            "target_operational_dgb": 3,
        })
        provider.setpaymasterliquiditypolicy(locked_targets)
        reservations_before_lock = provider.listpaymasterreservations()
        provider.encryptwallet("paymaster lifecycle passphrase")
        settings = provider.setpaymasterruntimesettings({
            "operation_mode": "automatic",
            "autostart": True,
        })
        assert_equal(settings["autostart"], True)
        self.restart_node(0, paymaster_node_args(provider_node=0))
        self.connect_nodes(0, 1)
        self.wait_chain_ready()
        provider = self.nodes[0].get_wallet_rpc("provider")
        locked = provider.getpaymasterinfo()
        assert_equal(locked["running"], False)
        assert_equal(locked["service_state"], "waiting_for_unlock")
        assert_equal(provider.listpaymasterreservations(),
                     reservations_before_lock)
        locked_status = provider.getpaymasterliquiditystatus()
        assert any(locked_status[key]["missing"] > 0 for key in (
            "admission_dgb", "operational_dgb",
            "admission_carriers", "operational_carriers"))
        assert_equal(self.nodes[0].getrawmempool(), [])

        provider.walletpassphrase("paymaster lifecycle passphrase", 3600)
        # Existing confirmed capacity can serve payments while the additional
        # target slots wait for confirmation. Service and refill are distinct.
        self.wait_until(lambda: (
            provider.getpaymasterinfo()["running"] and
            provider.getpaymasterinfo()["service_state"] == "active" and
            provider.getpaymasterliquiditystatus()["maintenance_state"] == "waiting_for_liquidity_confirmation"))
        self.wait_until(lambda: len(self.nodes[0].getrawmempool()) == 1)
        maintenance_txid = self.nodes[0].getrawmempool()[0]
        unlocked_status = provider.getpaymasterliquiditystatus()
        assert all(unlocked_status[key]["missing"] == 0 for key in (
            "admission_dgb", "operational_dgb",
            "admission_carriers", "operational_carriers"))

        # Repeated scheduler passes while the maintenance transaction is
        # pending must keep exactly the same transaction and slot counts.
        self.wait_until(lambda: provider.getpaymasterliquiditystatus()[
            "maintenance_fee_reserved_satoshis"] > 0)
        assert_equal(self.nodes[0].getrawmempool(), [maintenance_txid])
        self.generatetoaddress(self.nodes[0], 1, provider.getnewaddress())
        self.sync_blocks()
        self.wait_until(lambda: all(
            provider.getpaymasterliquiditystatus()[key]["ready"] ==
            provider.getpaymasterliquiditystatus()[key]["target"]
            for key in ("admission_dgb", "operational_dgb",
                        "admission_carriers", "operational_carriers")))
        self.wait_until(lambda: provider.getpaymasterinfo()["service_state"] == "active")
        assert not any(entry["state"] in (
            "reserved", "committed", "pending_successor")
            for entry in provider.listpaymasterreservations())


if __name__ == "__main__":
    PaymasterLifecycleTest().main()
