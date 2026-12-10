import unittest

from chipnet_replay import compact_size, parse_block
from types import SimpleNamespace

from relay import acknowledge, inventory_offer, make_announcement, protocol, reconstruct
from relay import GAPS, decode_selection, encode_selection, insert
from wire import Reader, RelayError, hash256, synthetic_fixture


class InventoryRelayTests(unittest.TestCase):
    def setUp(self):
        self.header, self.block, self.mempool = synthetic_fixture(100, 200, 3)
        self.txids = [hash256(tx) for tx in self.block[1:]]
        self.args = SimpleNamespace(inventory=self.txids, retain_bytes=100_000, reset=False)

    def test_batched_ack_and_inline_transaction(self):
        self.args.inventory = self.txids[1:]
        sender, receiver = protocol(self.header, self.block, self.mempool, self.args)
        self.assertEqual(receiver["path"], "inventory")
        self.assertEqual(receiver["block"], self.block)
        self.assertGreaterEqual(sender["inline_transactions"], 3)
        self.assertLessEqual(sender["inline_transactions"], 4)
        self.assertEqual(sender["fallback_response_bytes"], 0)

    def test_retention_limit_prefers_full_block(self):
        self.args.retain_bytes = 0
        sender, receiver = protocol(self.header, self.block, self.mempool, self.args)
        self.assertEqual(receiver["path"], "full")
        self.assertEqual(receiver["block"], self.block)
        self.assertEqual(receiver["retained_bytes"], 0)
        self.assertEqual(sender["inline_transactions"], 100)

    def test_reconnect_recovers_full_block(self):
        self.args.reset = True
        sender, receiver = protocol(self.header, self.block, self.mempool, self.args)
        self.assertEqual(receiver["path"], "fallback")
        self.assertEqual(receiver["block"], self.block)
        self.assertGreater(sender["fallback_response_bytes"], 0)

    def test_sparse_inventory_selection(self):
        bitmap = bytearray(256)
        positions = [0, 127, 256, 2000]
        for position in positions:
            insert(bitmap, position)
        encoded = encode_selection(bitmap)
        self.assertEqual(encoded[0], GAPS)
        reader = Reader(encoded)
        self.assertEqual(list(decode_selection(reader, 2048, 5)), positions)
        reader.finish()

    def test_padding_and_merkle_checks(self):
        generation, slots, offer = inventory_offer(self.txids)
        ack, retained, _, count = acknowledge(offer, self.mempool, self.args.retain_bytes)
        with self.assertRaisesRegex(RelayError, "padding"):
            make_announcement(self.header, self.block, generation, slots,
                              ack[:-1] + bytes([ack[-1] | 0x80]))
        payload, _ = make_announcement(self.header, self.block, generation, slots, ack)
        damaged_header = payload[:36] + bytes([payload[36] ^ 1]) + payload[37:]
        with self.assertRaisesRegex(RelayError, "Merkle"):
            reconstruct(damaged_header, generation, count, retained)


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
