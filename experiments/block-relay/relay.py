"""Experimental shared-inventory relay over a dedicated TCP stream."""

import argparse
import json
from pathlib import Path
from secrets import token_bytes
from time import perf_counter

from wire import (
    FULL_BLOCK, MAX_TRANSACTIONS, Reader, RelayError, add_transport_arguments, encode_transactions,
    hash256, receive, receive_fallback, run_and_print, run_loopback, send,
    serve_fallback, u32, verify_reconstruction,
)

OFFER = 1
ACK = 2
ANNOUNCE = 3
DONE = 4
BITMAP = 0
GAPS = 1
GENERATION_SIZE = 8
MAX_RETAINED_BYTES = 64 * 1024 * 1024


def bitmap_size(count):
    return (count + 7) // 8


def insert(bitmap, index):
    bitmap[index // 8] |= 1 << (index % 8)


def contains(bitmap, index):
    return bitmap[index // 8] & (1 << (index % 8))


def read_bitmap(reader, slots):
    bitmap = reader.take(bitmap_size(slots))
    if slots % 8 and bitmap[-1] >> (slots % 8):
        raise RelayError("nonzero bitmap padding")
    return bitmap


def selected_positions(bitmap):
    for offset, byte in enumerate(bitmap):
        while byte:
            low = byte & -byte
            yield offset * 8 + low.bit_length() - 1
            byte ^= low


def encode_selection(bitmap):
    gaps = bytearray()
    previous = -1
    count = 0
    for position in selected_positions(bitmap):
        count += 1
        delta = position - previous - 1
        previous = position
        while delta >= 0x80:
            gaps.append((delta & 0x7f) | 0x80)
            delta >>= 7
        gaps.append(delta)
        if len(gaps) + 4 >= len(bitmap):
            return bytes([BITMAP]) + bitmap
    if len(gaps) + 4 < len(bitmap):
        return bytes([GAPS]) + u32(count) + gaps
    return bytes([BITMAP]) + bitmap


def decode_selection(reader, slots, expected):
    encoding = reader.take(1)[0]
    if encoding == BITMAP:
        yield from selected_positions(read_bitmap(reader, slots))
    elif encoding == GAPS:
        count = reader.count(min(slots, expected - 1), 1)
        position = -1
        for _ in range(count):
            delta = 0
            for shift in (0, 7, 14):
                byte = reader.take(1)[0]
                delta |= (byte & 0x7f) << shift
                if byte < 0x80:
                    if shift and byte == 0:
                        raise RelayError("noncanonical inventory gap")
                    break
            else:
                raise RelayError("oversized inventory gap")
            position += delta + 1
            if position >= slots:
                raise RelayError("inventory gap outside generation")
            yield position
    else:
        raise RelayError("unknown inventory encoding")


def acknowledge(payload, mempool, byte_limit):
    reader = Reader(payload)
    generation = reader.take(GENERATION_SIZE)
    count = reader.count(MAX_TRANSACTIONS, 32)
    accepted = bytearray(bitmap_size(count))
    retained = {}
    retained_bytes = 0
    for index in range(count):
        tx = mempool.get(bytes(reader.take(32)))
        if tx is not None and retained_bytes + len(tx) <= byte_limit:
            insert(accepted, index)
            retained[index] = tx
            retained_bytes += len(tx)
    reader.finish()
    return bytes(generation) + accepted, retained, retained_bytes, count


def make_announcement(header, block, generation, slots, ack):
    reader = Reader(ack)
    if reader.take(GENERATION_SIZE) != generation:
        raise RelayError("ACK for a different generation")
    acknowledged = read_bitmap(reader, len(slots))
    reader.finish()
    selected = bytearray(bitmap_size(len(slots)))
    inline = []
    for tx in block[1:]:
        index = slots.get(hash256(tx))
        if index is None or not contains(acknowledged, index):
            inline.append(tx)
        else:
            insert(selected, index)
    return (header + generation + u32(len(block)) + encode_selection(selected)
            + encode_transactions([block[0], *inline])), len(inline)


def reconstruct(payload, generation, slots, retained):
    reader = Reader(payload)
    header = reader.take(80)
    if reader.take(GENERATION_SIZE) != generation:
        raise RelayError("inventory generation unavailable")
    expected = reader.count(MAX_TRANSACTIONS)
    if not expected:
        raise RelayError("empty block")
    positions = list(decode_selection(reader, slots, expected))
    inline = reader.transactions(expected)
    reader.finish()
    if not inline or len(inline) > expected:
        raise RelayError("invalid inline transactions")
    for position in positions:
        if position not in retained or len(inline) == expected:
            raise RelayError("missing or excess inventory position")
        inline.append(retained[position])
    return verify_reconstruction(header, inline[0], inline[1:], expected)


def inventory_offer(txids):
    txids = list(dict.fromkeys(txids))
    if any(len(txid) != 32 for txid in txids):
        raise RelayError("invalid inventory txid")
    if len(txids) > MAX_TRANSACTIONS:
        raise RelayError("inventory exceeds slot limit")
    generation = token_bytes(GENERATION_SIZE)
    slots = {txid: index for index, txid in enumerate(txids)}
    return generation, slots, generation + u32(len(slots)) + b"".join(slots)


def endpoints(header, block, mempool, args):
    def sender(sock):
        generation, slots, offer = inventory_offer(args.inventory)
        offer_bytes = send(sock, OFFER, offer)
        kind, ack = receive(sock)
        if kind != ACK:
            raise RelayError("expected inventory ACK")
        started = perf_counter()
        payload, inlined = make_announcement(header, block, generation, slots, ack)
        full_payload = header + encode_transactions(block)
        if len(payload) >= len(full_payload):
            return {
                "offer_bytes": offer_bytes,
                "announcement_bytes": send(sock, FULL_BLOCK, full_payload),
                "sender_ms": round(1000 * (perf_counter() - started), 2),
                "inline_transactions": len(block) - 1,
                "fallback_response_bytes": 0,
            }
        announcement_bytes = send(sock, ANNOUNCE, payload)
        elapsed = perf_counter() - started
        request = receive(sock)
        if request == (DONE, hash256(header)):
            fallback_bytes = 0
        else:
            fallback_bytes = serve_fallback(sock, header, block, request)
        return {
            "offer_bytes": offer_bytes,
            "announcement_bytes": announcement_bytes,
            "inline_transactions": inlined,
            "sender_ms": round(1000 * elapsed, 2),
            "fallback_response_bytes": fallback_bytes,
        }

    def receiver(sock):
        kind, offer = receive(sock)
        if kind != OFFER:
            raise RelayError("expected inventory offer")
        ack, retained, retained_bytes, count = acknowledge(offer, mempool, args.retain_bytes)
        ready = perf_counter()
        ack_bytes = send(sock, ACK, ack)
        kind, payload = receive(sock)
        started = perf_counter()
        if kind == FULL_BLOCK:
            reader = Reader(payload)
            full_header = reader.take(80)
            txs = reader.transactions()
            reader.finish()
            if not txs or verify_reconstruction(full_header, txs[0], txs[1:], len(txs)) != txs:
                raise RelayError("invalid full block")
            path = "full"
        elif kind == ANNOUNCE:
            try:
                accepted_generation = b"" if args.reset else ack[:GENERATION_SIZE]
                txs = reconstruct(payload, accepted_generation, count, retained)
            except RelayError:
                txs = receive_fallback(sock, payload[:80])
                path = "fallback"
            else:
                send(sock, DONE, hash256(payload[:80]))
                path = "inventory"
        else:
            raise RelayError("unexpected block message")
        elapsed = perf_counter()
        return {
            "block": txs,
            "ready_to_verified_ms": round(1000 * (elapsed - ready), 2),
            "path": path,
            "ack_bytes": ack_bytes,
            "retained_bytes": retained_bytes,
            "receiver_ms": round(1000 * (elapsed - started), 2),
        }

    return sender, receiver


def protocol(header, block, mempool, args):
    return run_loopback(*endpoints(header, block, mempool, args))


def setup_inventory(args, block):
    if args.fixture:
        data = json.loads(Path(args.fixture).read_text())
        # Use the same byte order as the txid displayed by BCH RPC.
        args.inventory = [bytes.fromhex(txid)[::-1] for txid in data["inventory"]]
        return
    txids = [hash256(tx) for tx in block[1 + args.unannounced:]]
    # Generate the sender's previous announcements separately from the receiver
    # mempool. Some announcements are for transactions the receiver has missed.
    # The fixture includes equal numbers of extra candidates on both peers.
    count = len(block) - 1
    extra = max(0, args.mempool - (count - args.missing))
    txids.extend(hash256(index.to_bytes(8, "little") + bytes(242))
                 for index in range(count, count + extra))
    args.inventory = sorted(txids)


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--transactions", type=int, default=10_000)
    parser.add_argument("--mempool", type=int, default=20_000)
    parser.add_argument("--missing", type=int, default=10)
    parser.add_argument("--fixture", help="JSON file with header, block and mempool")
    parser.add_argument("--retain-bytes", type=int, default=MAX_RETAINED_BYTES)
    parser.add_argument("--unannounced", type=int, default=0, help="synthetic block transactions absent from the offer")
    parser.add_argument("--reset", action="store_true", help="discard the acknowledged generation before the block")
    add_transport_arguments(parser)
    args = parser.parse_args()
    if not 0 <= args.retain_bytes <= MAX_RETAINED_BYTES:
        parser.error("--retain-bytes must be between zero and the retention limit")
    if not 0 <= args.unannounced <= args.transactions:
        parser.error("--unannounced must be between zero and the block size")
    return args


if __name__ == "__main__":
    run_and_print(endpoints, arguments(), setup_inventory)
