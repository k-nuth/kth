import unittest

from chipnet_replay import compact_size, parse_block
from types import SimpleNamespace
from unittest.mock import patch

from relay import decode_sketch, make_sketch, protocol
from wire import Reader, RelayError, hash256, synthetic_fixture


class GrapheneRelayTests(unittest.TestCase):
    def setUp(self):
        self.args = SimpleNamespace(estimated_missing=24, rows=0, force_sketch=False)

    def test_reconciles_extra_candidates_without_repair(self):
        header, block, mempool = synthetic_fixture(300, 500, 0)
        with patch("relay.token_bytes", return_value=b"testseed"):
            sender, receiver = protocol(header, block, mempool, self.args)
        self.assertEqual(receiver["path"], "graphene")
        self.assertEqual(receiver["block"], block)
        self.assertEqual(sender["repair_response_bytes"], 0)

    def test_fetches_only_missing_transactions(self):
        header, block, mempool = synthetic_fixture(300, 500, 20)
        with patch("relay.token_bytes", return_value=b"testseed"):
            sender, receiver = protocol(header, block, mempool, self.args)
        self.assertEqual(receiver["path"], "repair")
        self.assertEqual(receiver["block"], block)
        self.assertEqual(sender["repair_response_bytes"], 5 + 32 + 4 + 20 * (4 + 250))

    def test_undersized_table_falls_back_to_full_block(self):
        header, block, mempool = synthetic_fixture(100, 200, 20)
        self.args.rows = 1
        self.args.force_sketch = True
        sender, receiver = protocol(header, block, mempool, self.args)
        self.assertEqual(receiver["path"], "fallback")
        self.assertEqual(receiver["block"], block)
        self.assertGreater(sender["repair_response_bytes"], 0)

    def test_large_sketch_is_bypassed(self):
        header, block, mempool = synthetic_fixture(1, 1, 0)
        sender, receiver = protocol(header, block, mempool, self.args)
        self.assertEqual(receiver["path"], "full")
        self.assertEqual(receiver["block"], block)
        self.assertEqual(sender["repair_response_bytes"], 0)

    def test_truncated_and_overlong_sketches_are_rejected(self):
        header, block, mempool = synthetic_fixture(100, 200, 1)
        payload, _, _ = make_sketch(header, block, len(mempool), 16, 0)
        for malformed in (payload[:-1], payload + b"\x00"):
            with self.subTest(length=len(malformed)), self.assertRaises(RelayError):
                decode_sketch(malformed, mempool)


class ChipnetReplayTests(unittest.TestCase):
    def test_raw_block_framing(self):
        tx = bytes.fromhex("0100000001") + bytes(32) + bytes.fromhex("ffffffff0100ffffffff01")
        tx += bytes(8) + bytes.fromhex("015100000000")
        header = bytes(36) + hash256(tx) + bytes(12)
        raw = header + bytes([1]) + tx
        self.assertEqual(parse_block(raw), (header, [tx]))
        with self.assertRaises(RelayError):
            parse_block(raw[:-1])

    def test_noncanonical_compactsize(self):
        with self.assertRaisesRegex(RelayError, "noncanonical"):
            compact_size(Reader(bytes.fromhex("fd0100")))


if __name__ == "__main__":
    unittest.main()
