#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Exercise same-payment opt-in RBF through ordinary DigiByte relay."""

from decimal import Decimal

from test_framework.address import base58_to_byte
from test_framework.messages import COIN, COutPoint, CTransaction, CTxIn, CTxOut
from test_framework.script import CScript, CScriptNum, OP_1, OP_RETURN
from test_framework.test_framework import DigiByteTestFramework
from test_framework.util import assert_equal


class PaymasterRBFCompatibilityTest(DigiByteTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [
            ["-digidollar=1", "-dandelion=0", "-txindex=1"] for _ in range(self.num_nodes)
        ]

    def add_options(self, parser):
        self.add_wallet_options(parser, legacy=False)
        parser.add_argument("--reject-replacement", action="store_true")

    def setup_network(self):
        if self.options.reject_replacement:
            self.extra_args[1].extend(["-minrelaytxfee=0.001", "-incrementalrelayfee=0.50"])
        super().setup_network()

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

        if self.options.reject_replacement:
            original = node.sendrawtransaction(self.build_variant(sender, provider, root, 10_000_000), 0)
            self.sync_mempools()
            candidate = self.build_variant(sender, provider, root, 11_000_000)
            assert_equal(node.testmempoolaccept([candidate], 0)[0]["allowed"], True)
            admission = peer.testmempoolaccept([candidate], 0)[0]
            assert_equal(admission["allowed"], False)
            bumped = node.sendrawtransaction(candidate, 0)
            assert_equal(node.getrawmempool(), [bumped])
            assert_equal(peer.getrawmempool(), [original])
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
