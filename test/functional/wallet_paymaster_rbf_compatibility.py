#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Exercise same-payment opt-in RBF through ordinary DigiByte relay."""

from decimal import Decimal
from struct import pack

from test_framework.address import base58_to_byte
from test_framework.messages import COIN, MSG_DANDELION, CInv, COutPoint, CTransaction, CTxIn, CTxOut, msg_getdata, tx_from_hex
from test_framework.p2p import P2PInterface
from test_framework.script import CScript, CScriptNum, OP_1, OP_RETURN
from test_framework.test_framework import DigiByteTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal, assert_raises_rpc_error


class PaymasterRBFCompatibilityTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [
            ["-digidollar=1", "-dandelion=0", "-txindex=1"] for _ in range(self.num_nodes)
        ]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)
        parser.add_argument("--expiry-candidate", help="Path to the isolated Regtest expiry candidate executable")
        parser.add_argument("--expiry-stem", action="store_true", help="Test expiry in the candidate's Dandelion stempool")

    def setup_nodes(self):
        if not self.options.expiry_candidate:
            assert not self.options.expiry_stem, "--expiry-stem requires --expiry-candidate"
            super().setup_nodes()
            return
        self.extra_args[1].append("-ddtransferexpiryheight=113")
        if self.options.expiry_stem:
            self.extra_args[1].extend(["-dandelion=1", "-debug=dandelion"])
        self.add_nodes(self.num_nodes, self.extra_args, binary=[self.options.digibyted, self.options.expiry_candidate])
        self.start_nodes()
        self.import_deterministic_coinbase_privkeys()

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def build_variant(self, source, provider, original, fee):
        variant = CTransaction(original)
        variant.vout[-2].nValue = COIN - fee
        partial = source.signrawtransactionwithwallet(variant.serialize().hex(), [], "DEFAULT")
        assert_equal(partial["complete"], False)
        signed = provider.signrawtransactionwithwallet(partial["hex"], [], "DEFAULT")
        assert signed["complete"], signed
        return signed["hex"]

    def exercise_expiry(self, node, candidate, sender, provider, root, mining_address):
        assert_equal(node.getblockcount(), 111)
        assert_equal(pack("<I", 0x80000000 | 1080).hex(), "38040080")
        root.nVersion = 0x02800770
        root.vin[0].nSequence = 0x80000000 | 1
        early = self.build_variant(sender, provider, root, 10_000_000)
        assert_equal(candidate.testmempoolaccept([early], 0)[0]["allowed"], True)
        self.generatetoaddress(node, 1, mining_address)
        assert_equal(candidate.getblockcount(), 112)

        root.vin[0].nSequence = 0x80000000 | 113
        raw = self.build_variant(sender, provider, root, 10_000_000)
        decoded = node.decoderawtransaction(raw)
        assert_equal(decoded["vin"][0]["sequence"], 0x80000071)
        assert_equal(decoded["digidollar"]["flags"], 0x80)
        self.sync_blocks()
        other_flags = CTransaction(root)
        other_flags.nVersion = 0x02810770
        other_flags.vin[0].nSequence = 0x80000000 | 1
        marked_differently = self.build_variant(sender, provider, other_flags, 10_000_000)
        assert_equal(candidate.testmempoolaccept([marked_differently], 0)[0]["allowed"], True)
        for sequence, locktime, expected in (
            (0x80000000 | 1, 0, "bad-dd-expired"),
            (0x80000000 | 1080, 0, None),
            (0x80000000 | 499_999_999, 0, None),
            (0x80000000, 0, "bad-dd-expiry-encoding"),
            (0x80000000 | 500_000_000, 0, "bad-dd-expiry-encoding"),
            (113, 0, "bad-dd-expiry-encoding"),
            (0x80000000 | 113, 1, "bad-dd-expiry-encoding"),
        ):
            example = CTransaction(root)
            example.vin[0].nSequence = sequence
            example.nLockTime = locktime
            encoded = self.build_variant(sender, provider, example, 10_000_000)
            policy = candidate.testmempoolaccept([encoded], 0)[0]
            assert_equal(policy["allowed"], expected is None)
            if expected:
                assert_equal(policy["reject-reason"], expected)

        mutated = tx_from_hex(raw)
        mutated.vin[0].nSequence += 1
        for chain_node in self.nodes:
            assert_equal(chain_node.testmempoolaccept([mutated.serialize().hex()], 0)[0]["allowed"], False)
        reordered = tx_from_hex(raw)
        reordered.vin.reverse()
        reordered.wit.vtxinwit.reverse()
        for chain_node in self.nodes:
            assert_equal(chain_node.testmempoolaccept([reordered.serialize().hex()], 0)[0]["allowed"], False)

        original = node.sendrawtransaction(raw, 0)
        self.sync_mempools()
        assert_equal(candidate.getrawmempool(), [original])
        bumped = self.build_variant(sender, provider, root, 11_000_000)
        replacement = node.sendrawtransaction(bumped, 0)
        self.sync_mempools()
        assert_equal(candidate.getrawmempool(), [replacement])

        good = node.generateblock(mining_address, [replacement], False, invalid_call=False)
        assert_equal(candidate.submitblock(good["hex"]), None)
        assert_equal(node.submitblock(good["hex"]), None)
        self.sync_blocks()
        assert_equal(node.getblockcount(), 113)
        assert_equal(candidate.getbestblockhash(), good["hash"])

        self.disconnect_nodes(1, 0)
        for chain_node in self.nodes:
            chain_node.invalidateblock(good["hash"])
            assert_equal(chain_node.sendrawtransaction(bumped, 0), replacement)
        change_index = len(root.vout) - 2
        predecessor_change = tx_from_hex(bumped).vout[change_index]
        child = CTransaction()
        child.vin = [CTxIn(COutPoint(int(replacement, 16), change_index))]
        child.vout = [CTxOut(predecessor_change.nValue - 1_000_000, predecessor_change.scriptPubKey)]
        signed_child = provider.signrawtransactionwithwallet(child.serialize().hex(), [], "DEFAULT")
        assert_equal(signed_child["complete"], True)
        child_txid = candidate.sendrawtransaction(signed_child["hex"], 0)
        assert_equal(node.sendrawtransaction(signed_child["hex"], 0), child_txid)
        assert_equal(candidate.getmempoolentry(child_txid)["depends"], [replacement])
        empty = node.generateblock(mining_address, [], False, invalid_call=False)
        for chain_node in self.nodes:
            assert_equal(chain_node.submitblock(empty["hex"]), None)
        assert_equal(candidate.getblockcount(), 113)
        assert_equal(candidate.getrawmempool(), [])
        assert_equal(set(node.getrawmempool()), {replacement, child_txid})
        assert_equal(candidate.testmempoolaccept([bumped], 0)[0]["reject-reason"], "bad-dd-expired")
        assert_equal(candidate.getblocktemplate({"rules": ["segwit"]})["transactions"], [])

        self.restart_node(1)
        assert_equal(candidate.getbestblockhash(), empty["hash"])
        assert_equal(candidate.getrawmempool(), [])
        assert_equal(candidate.testmempoolaccept([bumped], 0)[0]["reject-reason"], "bad-dd-expired")

        late = node.generateblock(mining_address, [bumped], False, invalid_call=False)
        assert_equal(node.submitblock(late["hex"]), None)
        assert_equal(candidate.submitblock(late["hex"]), "bad-dd-expired")
        assert_equal(node.getblockcount(), 114)
        assert_equal(candidate.getbestblockhash(), empty["hash"])

        expiry_disabled = [arg for arg in self.extra_args[1] if not arg.startswith("-ddtransferexpiryheight=")]
        self.restart_node(1, extra_args=expiry_disabled)
        assert_equal(candidate.testmempoolaccept([bumped], 0)[0]["allowed"], True)
        self.restart_node(1)

        node.invalidateblock(late["hash"])
        root.nVersion = 0x02000770
        unmarked = self.build_variant(sender, provider, root, 12_000_000)
        control = node.generateblock(mining_address, [unmarked], False, invalid_call=False)
        for chain_node in self.nodes:
            assert_equal(chain_node.submitblock(control["hex"]), None)
            assert_equal(chain_node.getblockcount(), 114)

        self.restart_node(1, extra_args=self.extra_args[1] + ["-reindex"])
        self.wait_until(lambda: candidate.getbestblockhash() == control["hash"])
        assert_equal(candidate.getblockcount(), 114)
        candidate.invalidateblock(good["hash"])
        candidate.invalidateblock(empty["hash"])
        assert_equal(candidate.getblockcount(), 112)
        assert_equal(candidate.testmempoolaccept([early], 0)[0]["reject-reason"], "bad-dd-expired")
        candidate.invalidateblock(candidate.getbestblockhash())
        assert_equal(candidate.getblockcount(), 111)
        # A disconnected control block can resurrect a conflicting transfer.
        self.restart_node(1, extra_args=self.extra_args[1] + ["-persistmempool=0"])
        assert_equal(candidate.getblockcount(), 111)
        assert_equal(candidate.getrawmempool(), [])
        before_activation = candidate.testmempoolaccept([early], 0)[0]
        assert before_activation["allowed"], before_activation
        self.check_expiry_startup_options(candidate, expiry_disabled)

    def check_expiry_startup_options(self, candidate, base_args):
        self.stop_node(1)
        for invalid_height in ("-1", "2147483647", "1.5"):
            candidate.assert_start_raises_init_error(
                base_args + [f"-ddtransferexpiryheight={invalid_height}"],
                expected_msg="Invalid height value .* for -ddtransferexpiryheight",
                match=ErrorMatch.PARTIAL_REGEX,
            )
        no_network = ["-connect=0", "-listen=0", "-dnsseed=0", "-fixedseeds=0", "-discover=0", "-listenonion=0"]
        for chain in ("main", "test", "signet"):
            candidate.assert_start_raises_init_error(
                base_args + ["-regtest=0", f"-chain={chain}", "-ddtransferexpiryheight=113"] + no_network,
                expected_msg="-ddtransferexpiryheight is only accepted on regtest",
                match=ErrorMatch.PARTIAL_REGEX,
            )
        self.start_node(1)

    def exercise_stem_expiry(self, node, candidate, sender, provider, root, mining_address):
        self.generatetoaddress(node, 1, mining_address)
        assert_equal(candidate.getblockcount(), 112)
        self.disconnect_nodes(1, 0)
        discovery = CInv(MSG_DANDELION, (1 << 256) - 1)

        def connect_stem_peer():
            stem_peer = candidate.add_p2p_connection(P2PInterface())
            stem_peer.send_and_ping(msg_getdata([discovery]))

        connect_stem_peer()

        root.nVersion = 0x02800770
        root.vin[0].nSequence = 0x80000000 | 113
        raw = self.build_variant(sender, provider, root, 10_000_000)
        with candidate.assert_debug_log(expected_msgs=["DANDELION SUCCESS", "is in stempool"]):
            txid = candidate.sendrawtransaction(raw, 0)
        assert_equal(candidate.getrawmempool(), [])

        empty = node.generateblock(mining_address, [], False, invalid_call=False)
        assert_equal(candidate.submitblock(empty["hex"]), None)
        assert_equal(candidate.getblockcount(), 113)
        assert_raises_rpc_error(-26, "bad-dd-expired", candidate.sendrawtransaction, raw, 0)
        assert_equal(candidate.getrawmempool(), [])

        candidate.invalidateblock(empty["hash"])
        assert_equal(candidate.getblockcount(), 112)
        # A fresh peer has no inventory entry for this exact transaction.
        candidate.disconnect_p2ps()
        connect_stem_peer()
        with candidate.assert_debug_log(expected_msgs=["DANDELION SUCCESS", "is in stempool"]):
            assert_equal(candidate.sendrawtransaction(raw, 0), txid)
        assert_equal(candidate.getrawmempool(), [])

    def run_test(self):
        node, peer = self.nodes
        assert_equal(node.getmempoolinfo()["fullrbf"], False)
        node.setmockoracleprice(500_000)
        peer.setmockoracleprice(500_000)
        node.createwallet("sender")
        node.createwallet("provider")
        node.createwallet("first-recipient")
        node.createwallet("second-recipient")
        sender = node.get_wallet_rpc("sender")
        provider = node.get_wallet_rpc("provider")
        first = node.get_wallet_rpc("first-recipient")
        second = node.get_wallet_rpc("second-recipient")
        mining_address = sender.getnewaddress(address_type="bech32m")
        self.generatetoaddress(node, 110, mining_address)
        funded = sender.sendtoaddress(provider.getnewaddress(address_type="bech32m"), Decimal("1.0"))
        minted = sender.mintdigidollar(1500, 0)
        self.generatetoaddress(node, 1, mining_address)

        token, = [coin for coin in sender.listdigidollarunspent() if coin["txid"] == minted["txid"]]
        funding, = [coin for coin in provider.listunspent() if coin["txid"] == funded]

        def taproot_script(wallet):
            address = wallet.getnewaddress(address_type="bech32m")
            return bytes.fromhex(wallet.getaddressinfo(address)["scriptPubKey"])

        # A DigiDollar address wraps the same witness program as its DGB
        # counterpart. Derive the token outputs from the wallet's DD addresses
        # so the recipient wallets also exercise incoming DD recognition.
        def dd_script(wallet):
            address = wallet.getdigidollaraddress()
            data, version = base58_to_byte(address)
            assert_equal((version, data[0], len(data)), (0xa3, 0xa4, 33))
            return CScript([OP_1, data[1:]])

        root = CTransaction()
        root.nVersion = 0x02000770
        root.vin = [CTxIn(COutPoint(int(token["txid"], 16), token["vout"]), nSequence=0xfffffffd),
                    CTxIn(COutPoint(int(funding["txid"], 16), funding["vout"]), nSequence=0xffffffff)]
        root.vout = [CTxOut(0, dd_script(first)), CTxOut(0, dd_script(second)), CTxOut(0, dd_script(sender)),
                    CTxOut(COIN, taproot_script(provider)),
                    CTxOut(0, CScript([OP_RETURN, b"DD", CScriptNum(2), CScriptNum(100), CScriptNum(401), CScriptNum(999)]))]

        if self.options.expiry_stem:
            self.exercise_stem_expiry(node, peer, sender, provider, root, mining_address)
            return
        if self.options.expiry_candidate:
            self.exercise_expiry(node, peer, sender, provider, root, mining_address)
            return

        known = []
        for fee in (10_000_000, 11_000_000, 12_000_000):
            raw = self.build_variant(sender, provider, root, fee)
            txid = node.sendrawtransaction(raw, 0)
            known.append(txid)
            self.sync_mempools()
            assert_equal(node.getrawmempool(), [txid])
            assert_equal(peer.getrawmempool(), [txid])
            assert_equal(node.getmempoolentry(txid)["fees"]["base"], Decimal(fee) / COIN)
            if len(known) == 1:
                original_block = node.generateblock(mining_address, [txid], False, invalid_call=False)["hex"]
                below_relay_delta = self.build_variant(sender, provider, root, fee + 1)
                assert_equal(peer.testmempoolaccept([below_relay_delta], 0)[0]["allowed"], False)

        block, = self.generatetoaddress(node, 1, mining_address)
        assert_equal(node.getblock(block)["tx"][1:], known[-1:])
        assert_equal(first.getdigidollarbalance()["total"], 100)
        assert_equal(second.getdigidollarbalance()["total"], 401)
        for chain_node in self.nodes:
            chain_node.invalidateblock(block)
        assert_equal(node.submitblock(original_block), None)
        self.sync_blocks()
        assert_equal(node.getblock(node.getbestblockhash())["tx"][1:], known[:1])
        for wallet, amount in ((first, 100), (second, 401)):
            assert_equal(wallet.getdigidollarbalance()["total"], amount)
            outputs = [coin["txid"] for coin in wallet.listdigidollarunspent()]
            assert_equal(outputs, known[:1])


if __name__ == "__main__":
    PaymasterRBFCompatibilityTest().main()
