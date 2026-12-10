"""Experimental Graphene-style block relay over a dedicated TCP stream."""

import argparse
from collections import deque
from hashlib import blake2b
from secrets import token_bytes
from struct import Struct
from time import perf_counter

from wire import (
    FULL_BLOCK, MAX_TRANSACTIONS, Reader, RelayError, add_transport_arguments, encode_transactions,
    hash256, receive, receive_fallback, run_and_print, run_loopback, send,
    serve_fallback, u32, verify_reconstruction,
)

READY = 0
HELLO = 1
ANNOUNCE = 2
GET_TRANSACTIONS = 3
TRANSACTIONS = 4
DONE = 5
NONCE_SIZE = 8
BLOOM_HASHES = 7
MAX_ROWS = MAX_TRANSACTIONS // 3
CELL = Struct("<iQQ")
ID = Struct("<Q")
HASH_PAIR = Struct("<QQ")
CELL_HASHES = Struct("<QQQQ")


def short_id(nonce, txid):
    digest = blake2b(txid, key=nonce, person=b"graphene-id", digest_size=8).digest()
    return ID.unpack(digest)[0]


def bloom_positions(identifier, bits):
    digest = blake2b(ID.pack(identifier), person=b"graphene-bloom", digest_size=16).digest()
    start, stride = HASH_PAIR.unpack(digest)
    return ((start + i * (stride | 1)) % bits for i in range(BLOOM_HASHES))


def bloom_filter(identifiers):
    data = bytearray(max(1, (10 * len(identifiers) + 7) // 8))
    for identifier in identifiers:
        for index in bloom_positions(identifier, len(data) * 8):
            data[index // 8] |= 1 << (index % 8)
    return data


def bloom_contains(data, identifier):
    return all(data[index // 8] & (1 << (index % 8))
               for index in bloom_positions(identifier, len(data) * 8))


def cell_positions(identifier, rows):
    digest = blake2b(ID.pack(identifier), person=b"graphene-iblt", digest_size=32).digest()
    a, b, c, check = CELL_HASHES.unpack(digest)
    return (a % rows, rows + b % rows, 2 * rows + c % rows), check


def update(cells, rows, identifier, direction):
    positions, check = cell_positions(identifier, rows)
    for position in positions:
        count, key_xor, check_xor = cells[position]
        cells[position] = count + direction, key_xor ^ identifier, check_xor ^ check
    return positions


def peel(cells, rows):
    pending = deque(position for position, (count, _, _) in enumerate(cells)
                    if abs(count) == 1)
    added = set()
    removed = set()
    while pending:
        position = pending.popleft()
        count, identifier, check = cells[position]
        if abs(count) != 1:
            continue
        indexes, expected_check = cell_positions(identifier, rows)
        if expected_check != check or position not in indexes:
            continue
        if identifier in added or identifier in removed or len(added) + len(removed) >= len(cells):
            raise RelayError("inconsistent IBLT")
        (added if count == 1 else removed).add(identifier)
        updated = update(cells, rows, identifier, -count)
        pending.extend(i for i in updated if abs(cells[i][0]) == 1)
    if any(cell != (0, 0, 0) for cell in cells):
        raise RelayError("insufficient IBLT capacity")
    return added, removed


def make_sketch(header, block, receiver_size, estimated_missing, rows_override):
    nonce = token_bytes(NONCE_SIZE)
    by_id = {short_id(nonce, hash256(tx)): tx for tx in block[1:]}
    if len(by_id) != len(block) - 1:
        raise RelayError("short ID collision in block")
    bloom = bloom_filter(by_id)
    # The ten-bit, seven-hash Bloom filter has about a 0.8% false-positive
    # rate. Budget twice the estimated symmetric difference, plus slack.
    extra = max(0, receiver_size - len(by_id) + estimated_missing)
    estimate = estimated_missing + (extra + 99) // 100
    rows = rows_override or min(MAX_ROWS, max(8, (2 * estimate + 26) // 3))
    cells = [(0, 0, 0)] * (3 * rows)
    for identifier in by_id:
        update(cells, rows, identifier, 1)
    encoded = b"".join(CELL.pack(*cell) for cell in cells)
    payload = (header + nonce + u32(len(block)) + encode_transactions([block[0]])
               + u32(len(bloom)) + bloom + u32(rows) + encoded)
    return payload, nonce, by_id


def decode_sketch(payload, mempool):
    reader = Reader(payload)
    header = reader.take(80)
    nonce = bytes(reader.take(NONCE_SIZE))
    expected = reader.count(MAX_TRANSACTIONS)
    coinbases = reader.transactions(1)
    if expected == 0 or len(coinbases) != 1:
        raise RelayError("invalid coinbase count")
    bloom_size = reader.count(max(1, (10 * (expected - 1) + 7) // 8), 1)
    if bloom_size != max(1, (10 * (expected - 1) + 7) // 8):
        raise RelayError("unexpected Bloom filter size")
    bloom = reader.take(bloom_size)
    rows = reader.count(MAX_ROWS, 3 * CELL.size)
    if not rows:
        raise RelayError("empty IBLT")
    cells = list(CELL.iter_unpack(reader.take(rows * 3 * CELL.size)))
    reader.finish()
    if any(not 0 <= count < expected for count, _, _ in cells):
        raise RelayError("invalid IBLT count")
    candidates = {}
    for txid, tx in mempool.items():
        identifier = short_id(nonce, txid)
        if bloom_contains(bloom, identifier):
            if identifier in candidates:
                raise RelayError("short ID collision in candidates")
            candidates[identifier] = tx
            update(cells, rows, identifier, -1)
    missing, extras = peel(cells, rows)
    if not extras <= candidates.keys() or missing & candidates.keys():
        raise RelayError("inconsistent IBLT difference")
    for identifier in extras:
        del candidates[identifier]
    if len(candidates) + len(missing) + 1 != expected:
        raise RelayError("reconciled count disagrees with announcement")
    return header, nonce, coinbases[0], expected, list(candidates.values()), sorted(missing)


def get_missing(sock, header, nonce, missing):
    if not missing:
        return [], 0
    sent = send(sock, GET_TRANSACTIONS,
                hash256(header) + u32(len(missing)) + b"".join(ID.pack(i) for i in missing))
    kind, response = receive(sock)
    reader = Reader(response)
    if kind != TRANSACTIONS or reader.take(32) != hash256(header):
        raise RelayError("unexpected repair response")
    recovered = reader.transactions(len(missing))
    reader.finish()
    if [short_id(nonce, hash256(tx)) for tx in recovered] != missing:
        raise RelayError("repair returned the wrong transactions")
    return recovered, sent


def provide_missing(sock, header, payload, by_id):
    reader = Reader(payload)
    if reader.take(32) != hash256(header):
        raise RelayError("repair requested a different block")
    count = reader.count(len(by_id), ID.size)
    identifiers = [value for (value,) in ID.iter_unpack(reader.take(count * ID.size))]
    reader.finish()
    if not identifiers or identifiers != sorted(set(identifiers)) or not by_id.keys() >= set(identifiers):
        raise RelayError("invalid missing ID list")
    return send(sock, TRANSACTIONS,
                hash256(header) + encode_transactions([by_id[i] for i in identifiers]))


def endpoints(header, block, mempool, args):
    def sender(sock):
        # Complete stream setup before starting the timed request.
        send(sock, READY)
        kind, payload = receive(sock)
        reader = Reader(payload)
        if kind != HELLO:
            raise RelayError("expected mempool size hint")
        receiver_size = reader.count(MAX_TRANSACTIONS)
        reader.finish()
        started = perf_counter()
        full_payload = header + encode_transactions(block)
        try:
            sketch, _nonce, by_id = make_sketch(
                header, block, receiver_size, args.estimated_missing, args.rows)
        except RelayError:
            sketch = full_payload
        if not args.force_sketch and len(sketch) >= len(full_payload):
            return {
                "announcement_bytes": send(sock, FULL_BLOCK, full_payload),
                "sender_ms": round(1000 * (perf_counter() - started), 2),
                "repair_response_bytes": 0,
            }
        if sketch is full_payload:
            raise RelayError("unable to encode forced sketch")
        announcement_bytes = send(sock, ANNOUNCE, sketch)
        elapsed = perf_counter() - started
        request = receive(sock)
        repair = 0
        if request[0] == GET_TRANSACTIONS:
            repair = provide_missing(sock, header, request[1], by_id)
            request = receive(sock)
        if request != (DONE, hash256(header)):
            repair += serve_fallback(sock, header, block, request)
        return {
            "announcement_bytes": announcement_bytes,
            "sender_ms": round(1000 * elapsed, 2),
            "repair_response_bytes": repair,
        }

    def receiver(sock):
        if receive(sock) != (READY, b""):
            raise RelayError("expected ready indication")
        ready = perf_counter()
        hint_bytes = send(sock, HELLO, u32(len(mempool)))
        kind, payload = receive(sock)
        started = perf_counter()
        request_bytes = 0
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
                block_header, nonce, coinbase, expected, known, missing = decode_sketch(payload, mempool)
                recovered, request_bytes = get_missing(sock, block_header, nonce, missing)
                txs = verify_reconstruction(block_header, coinbase, known + recovered, expected)
            except RelayError:
                txs = receive_fallback(sock, payload[:80])
                path = "fallback"
            else:
                send(sock, DONE, hash256(block_header))
                path = "repair" if missing else "graphene"
        else:
            raise RelayError("unexpected block message")
        elapsed = perf_counter()
        return {
            "block": txs,
            "ready_to_verified_ms": round(1000 * (elapsed - ready), 2),
            "path": path,
            "hint_bytes": hint_bytes,
            "repair_request_bytes": request_bytes,
            "receiver_ms": round(1000 * (elapsed - started), 2),
        }

    return sender, receiver


def protocol(header, block, mempool, args):
    return run_loopback(*endpoints(header, block, mempool, args))


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--transactions", type=int, default=10_000)
    parser.add_argument("--mempool", type=int, default=20_000)
    parser.add_argument("--missing", type=int, default=10)
    parser.add_argument("--estimated-missing", type=int, default=16)
    parser.add_argument("--rows", type=int, default=0, help="override rows per IBLT partition")
    parser.add_argument("--force-sketch", action="store_true", help="send the sketch even if larger than the block")
    parser.add_argument("--fixture", help="JSON file with header, block and mempool")
    add_transport_arguments(parser)
    args = parser.parse_args()
    if not 0 <= args.rows <= MAX_ROWS or not 0 <= args.estimated_missing <= MAX_TRANSACTIONS:
        parser.error("IBLT budget out of range")
    return args


if __name__ == "__main__":
    run_and_print(endpoints, arguments())
