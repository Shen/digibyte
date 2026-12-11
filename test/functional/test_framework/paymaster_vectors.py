#!/usr/bin/env python3
# Copyright (c) 2026 The DigiByte Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Independently read the fixed public Paymaster interoperability vectors."""

import json
import re
import unittest
from decimal import Decimal
from io import BytesIO
from pathlib import Path
from struct import unpack
from urllib.parse import parse_qsl, quote, urlencode, urlsplit

from test_framework.address import base58_to_byte
from test_framework.key import TaggedHash, verify_schnorr
from test_framework.messages import CTransaction, hash256


FIXTURE = Path(__file__).resolve().parents[3] / "src/test/paymaster_wire_vectors.h"


def load_vectors():
    payload = re.findall(r'R"json\((.*?)\)json"', FIXTURE.read_text(encoding="utf-8"), flags=re.DOTALL)
    return json.loads("".join(payload))


class FixtureReader(BytesIO):
    """This fixture set uses a single one-byte CompactSize for every count."""

    def take(self, count):
        data = self.read(count)
        if len(data) != count:
            raise ValueError("truncated vector")
        return data

    def number(self, fmt):
        return unpack("<" + fmt, self.take({"B": 1, "H": 2, "q": 8}[fmt]))[0]

    def compact(self):
        count = self.number("B")
        if count >= 253:
            raise ValueError("unsupported fixture size")
        return count

    def prefixed(self):
        return self.take(self.compact())


def read_intent(reader):
    start = reader.tell()
    intent_version = reader.number("H")
    genesis, provider = reader.take(32), reader.take(32)
    reader.prefixed()  # request ID
    reader.take(32)  # session ID
    nonce = reader.take(32)
    if reader.compact() != 1:
        raise ValueError("expected one DD input")
    outpoint = reader.take(36)
    recipient = reader.prefixed()
    cents = reader.number("q")
    reader.prefixed()  # DD change
    reader.take(32)  # offer
    model = reader.number("B")
    scope = reader.number("B")
    reader.take(64)  # policy hash and sponsorship authorization hash
    expiry = reader.take(8)
    proof_start = reader.tell()
    if reader.compact() != 1 or reader.take(36) != outpoint:
        raise ValueError("expected one proof of the DD input")
    signature = reader.prefixed()
    proof_end = reader.tell()
    reader.take(32)  # canonical local order hash
    fee_mode, privacy, selection = reader.take(3)
    end = reader.tell()
    if model > 1 or scope > 1 or fee_mode > 2 or privacy > 1 or selection > 1:
        raise ValueError("unknown required intent enum")
    if reader.take(2) != b"\0\0" or reader.read():
        raise ValueError("expected a complete public quote request")
    raw = reader.getvalue()
    core = TaggedHash("DigiByte Paymaster Payment Intent Core v2", raw[start:proof_start] + raw[proof_end:end])
    digest = TaggedHash("DigiByte Paymaster Payment Intent v2", core + raw[proof_start:proof_end])
    signature_digest = TaggedHash("DigiByte Paymaster User Input v2", genesis + provider + nonce + core + outpoint + expiry)
    return intent_version, genesis, provider, model, cents, recipient, digest, signature, signature_digest


def read_transaction_hash(reader):
    transaction = CTransaction()
    transaction.deserialize(reader)
    return hash256(transaction.serialize_without_witness())


def read_quote(reader):
    reader.prefixed()  # request ID
    reader.take(32)  # session ID
    start = reader.tell()
    version = reader.number("H")
    genesis = reader.take(32)
    provider = reader.take(32)
    reader.take(32 * 4)  # quote, intent, offer and policy
    model, scope = reader.take(2)
    reader.take(36)  # sponsorship authorization hash and fee rate
    service_fee = reader.number("q")
    carrier = reader.number("B")
    if carrier != 0:
        raise ValueError("expected a sponsored quote without a DD carrier")
    prefix_end = reader.tell()
    count = reader.compact()
    if count != 1:
        raise ValueError("expected one DGB input")
    input_binding = reader.take(36) + read_transaction_hash(reader) + reader.take(8)
    policy_start = reader.tell()
    for _ in range(3):  # carrier return, provider service fee and DGB change
        present = reader.number("B")
        if present:
            reader.prefixed()
    network_fee = reader.number("q")
    reader.take(24)  # created, expires and retry time
    tx_start = reader.tell()
    tx_hash = read_transaction_hash(reader)
    template = reader.take(64)  # unsigned txid and template commitment
    signature = reader.prefixed()
    if reader.read():
        raise ValueError("trailing quote bytes")
    raw = reader.getvalue()
    preimage = (raw[start:prefix_end] + count.to_bytes(8, "little") + input_binding
                + raw[policy_start:tx_start] + tx_hash + template)
    digest = TaggedHash("DigiByte Paymaster Quote v1", preimage)
    return version, genesis, provider, model, scope, service_fee, network_fee, digest, signature


class TestPaymasterWireVectors(unittest.TestCase):
    def test_invoice_uri_vector(self):
        fixture = load_vectors()
        uri = fixture["invoice_uri"]
        voucher = fixture["merchant_voucher"]
        address_data, prefix = base58_to_byte(uri["address"])
        self.assertEqual(prefix, 0x52)
        self.assertEqual(address_data.hex(), "85" + voucher["recipient_script"][4:])
        self.assertEqual(quote(uri["label"], safe=""), uri["encoded_label"])
        provider_key = bytes.fromhex(fixture["provider_identity_key"])
        fields = {
            "amount": uri["amount"],
            "label": uri["label"],
            "message": "A&B=1",
            "pm-version": "1",
            "pm-provider": TaggedHash("DigiByte Paymaster Id v1", provider_key)[::-1].hex(),
            "pm-invoice": voucher["invoice_commitment"],
            "pm-voucher": voucher["signature_hash"],
            "req-paymaster": "1",
        }
        encoded = "digidollar:" + uri["address"] + "?" + urlencode(fields, quote_via=quote)
        self.assertEqual(hash256(encoded.encode())[::-1].hex(), uri["encoding_hash"])
        split = urlsplit(encoded)
        self.assertEqual((split.scheme, split.path, split.netloc), ("digidollar", uri["address"], ""))
        self.assertEqual(dict(parse_qsl(split.query, strict_parsing=True)), fields)
        self.assertEqual(Decimal(uri["amount"]) * 100, 500)
        self.assertEqual(Decimal(uri["legacy_amount"]) * 100, 500)

    def test_merchant_voucher_vectors(self):
        fixture = load_vectors()
        vectors = fixture["merchant_voucher"]
        wire = bytes.fromhex("".join(vectors["wire_hex"]))
        reader = FixtureReader(wire)
        version, purpose = reader.number("H"), reader.number("B")
        genesis, provider, nonce, invoice = (reader.take(32) for _ in range(4))
        recipient = reader.prefixed()
        amount, funding = reader.number("q"), reader.number("B")
        network_cap, service_cap = reader.number("q"), reader.number("q")
        tariff = reader.take(32)
        issued_at, expires_at = reader.number("q"), reader.number("q")
        body = wire[:reader.tell()]
        signature = reader.prefixed()
        self.assertEqual(reader.read(), b"")
        digest = TaggedHash("DigiByte Paymaster Merchant Invoice Voucher v1", body)
        redemption_key = TaggedHash("DigiByte Paymaster Merchant Voucher Redemption v1", genesis + provider + nonce)
        self.assertEqual(digest[::-1].hex(), vectors["signature_hash"])
        self.assertEqual(redemption_key[::-1].hex(), vectors["redemption_key"])
        provider_key = bytes.fromhex(fixture["provider_identity_key"])
        self.assertEqual(provider, TaggedHash("DigiByte Paymaster Id v1", provider_key))
        for case in vectors["cases"]:
            with self.subTest(case=case["name"]):
                now = case.get("now", fixture["now"])
                if (version, purpose) != (1, 1) or genesis[::-1].hex() != case.get("genesis", fixture["genesis"]):
                    error = "PAYMASTER_MERCHANT_VOUCHER_VERSION_OR_CHAIN"
                elif (invoice[::-1].hex() != case.get("invoice_commitment", vectors["invoice_commitment"])
                      or recipient.hex() != case.get("recipient_script", vectors["recipient_script"])
                      or amount != case.get("recipient_cents", 500)):
                    error = "PAYMASTER_MERCHANT_VOUCHER_INVOICE"
                elif funding != 1 or any(tariff) or service_cap != 0 or case.get("service_fee_cents", 0) != 0 or not (
                        0 < case.get("network_fee_satoshis", 10_000_000) <= network_cap):
                    error = "PAYMASTER_MERCHANT_VOUCHER_FEE"
                elif not 0 < issued_at <= now < expires_at:
                    error = "PAYMASTER_MERCHANT_VOUCHER_EXPIRED"
                else:
                    error = "" if verify_schnorr(provider_key, signature, digest) else "PAYMASTER_MERCHANT_VOUCHER_SIGNATURE"
                self.assertEqual(error, case["expected_error"])

    def test_interoperability_vectors(self):
        fixture = load_vectors()
        self.assertEqual(fixture["format_version"], 1)
        for case in fixture["cases"]:
            with self.subTest(case=case["name"]):
                self.check_case(fixture, case)

    def check_case(self, fixture, case):
        reader = FixtureReader(bytes.fromhex("".join(case["wire_hex"])))
        wire_version = reader.number("H")
        expected = case["expected_error"]
        expected_genesis = bytes.fromhex(case.get("expected_genesis", fixture["genesis"]))[::-1]
        provider_key = bytes.fromhex(fixture["provider_identity_key"])
        if expected == "decode_error":
            with self.assertRaisesRegex(ValueError, "unknown required intent enum"):
                read_intent(reader)
            return
        self.assertEqual(wire_version, case["wire_version"])
        if case["message"] == "PMQUOTEREQ":
            version, genesis, provider, model, cents, recipient, digest, signature, signed_digest = read_intent(reader)
            self.assertEqual(recipient.hex(), case["recipient_script"])
            self.assertEqual(cents, case["recipient_cents"])
            self.assertEqual(digest[::-1].hex(), case["intent_hash"])
            provider_first = case.get("signing_order") == "provider_first"
            accepted_versions = ((7, 3),) if provider_first else ((5, 2), (6, 2))
            if (wire_version, version) not in accepted_versions or genesis != expected_genesis or cents < 100:
                error = "PAYMASTER_INVALID_QUOTE_REQUEST"
            elif not verify_schnorr(bytes.fromhex(fixture["client_output_key"]), signature, signed_digest):
                error = "PAYMASTER_INVALID_USER_INPUT_SIGNATURE"
            else:
                error = ""
        else:
            self.assertEqual(case["message"], "PMQUOTERESP")
            version, genesis, provider, model, scope, service, network, digest, signature = read_quote(reader)
            self.assertEqual((version, genesis, scope), (1, expected_genesis, 0))
            self.assertEqual((service, network), (case["service_fee_cents"], case["network_fee_satoshis"]))
            self.assertEqual(digest[::-1].hex(), case["quote_signature_hash"])
            error = "" if verify_schnorr(provider_key, signature, digest) else "invalid_quote_signature"
        self.assertEqual(provider, TaggedHash("DigiByte Paymaster Id v1", provider_key))
        self.assertEqual(case["funding_model"], ("user_paid", "sponsored")[model])
        self.assertEqual(error, expected)


if __name__ == "__main__":
    unittest.main()
