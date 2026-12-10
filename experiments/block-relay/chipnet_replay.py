"""Build a relay fixture from a real Chipnet block and probe native BIP152."""

import argparse
import json
from pathlib import Path
import socket
import struct
import sys
from time import perf_counter

from wire import (
    MAX_FRAME_BYTES, MAX_TRANSACTIONS, Reader, RelayError, hash256,
    receive_exact, verify_reconstruction,
)

# Reuse the repository probe's Bitcoin wire framing and version payload.
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from p2p_probe import frame, varint, version_payload

CHIPNET = bytes.fromhex("e2b7daaf")
MSG_CMPCT_BLOCK = 4


def compact_size(reader, maximum=MAX_FRAME_BYTES):
    prefix = reader.take(1)[0]
    if prefix < 253:
        value = prefix
    else:
        width, minimum = {253: (2, 253), 254: (4, 65536), 255: (8, 1 << 32)}[prefix]
        value = int.from_bytes(reader.take(width), "little")
        if value < minimum:
            raise RelayError("noncanonical CompactSize")
    if value > maximum:
        raise RelayError("CompactSize exceeds limit")
    return value


def transaction(reader):
    start = reader.offset
    reader.take(4)
    for _ in range(compact_size(reader, MAX_TRANSACTIONS)):
        reader.take(36)
        reader.take(compact_size(reader))
        reader.take(4)
    for _ in range(compact_size(reader, MAX_TRANSACTIONS)):
        reader.take(8)
        reader.take(compact_size(reader))
    reader.take(4)
    return bytes(reader.data[start:reader.offset])


def parse_block(raw):
    reader = Reader(raw)
    header = bytes(reader.take(80))
    count = compact_size(reader, MAX_TRANSACTIONS)
    if count == 0:
        raise RelayError("block has no coinbase")
    block = [transaction(reader) for _ in range(count)]
    reader.finish()
    if verify_reconstruction(header, block[0], block[1:], count) != block:
        raise RelayError("block does not follow CTOR")
    return header, block


def receive_frame(sock):
    header = receive_exact(sock, 24)
    if header[:4] != CHIPNET:
        raise RelayError("unexpected network magic")
    size = int.from_bytes(header[16:20], "little")
    if size > MAX_FRAME_BYTES:
        raise RelayError("BCH frame exceeds experiment's size limit")
    payload = receive_exact(sock, size)
    if hash256(payload)[:4] != header[20:24]:
        raise RelayError("invalid BCH message checksum")
    return bytes(header[4:16]).rstrip(b"\x00"), payload


def wait_for(sock, *commands):
    while True:
        command, payload = receive_frame(sock)
        if command in commands:
            return command, payload
        if command == b"ping":
            sock.sendall(frame(CHIPNET, "pong", payload))


def compact_positions(payload, header, block):
    reader = Reader(payload)
    if reader.take(80) != header:
        raise RelayError("compact announcement returned a different block")
    reader.take(8)
    short_ids = compact_size(reader, len(block))
    reader.take(6 * short_ids)
    prefilled = compact_size(reader, len(block))
    if short_ids + prefilled != len(block):
        raise RelayError("native compact block has the wrong transaction count")
    provided = set()
    index = -1
    for _ in range(prefilled):
        index += 1 + compact_size(reader, len(block))
        if index >= len(block) or transaction(reader) != block[index]:
            raise RelayError("native announcement prefilled a wrong transaction")
        provided.add(index)
    reader.finish()
    return provided


def probe(host, port, header, block, unavailable):
    # IPv4 matches the repository version_payload helper.
    address = socket.gethostbyname(host)
    with socket.create_connection((address, port), timeout=15) as sock:
        sock.sendall(frame(CHIPNET, "version", version_payload(address, port)))
        seen = set()
        while len(seen) < 2:
            command, _ = wait_for(sock, b"version", b"verack")
            if command == b"version" and command not in seen:
                sock.sendall(frame(CHIPNET, "verack", b""))
            seen.add(command)
        sock.sendall(frame(CHIPNET, "sendcmpct", struct.pack("<BQ", 0, 1)))

        block_hash = hash256(header)
        started = perf_counter()
        request = bytes([1]) + struct.pack("<I", MSG_CMPCT_BLOCK) + block_hash
        sock.sendall(frame(CHIPNET, "getdata", request))
        command, payload = wait_for(sock, b"cmpctblock", b"block", b"notfound")
        elapsed = perf_counter() - started
        if command == b"notfound" or payload[:80] != header:
            raise RelayError("peer did not serve the requested Chipnet block")
        if command == b"block":
            if parse_block(payload)[1] != block:
                raise RelayError("peer returned different transaction bodies")
            return {"path": "full", "response_bytes": 24 + len(payload),
                    "request_ms": round(elapsed * 1000, 2)}

        provided = compact_positions(payload, header, block)
        missing = sorted(unavailable - provided)
        statistics = {"path": "bip152", "response_bytes": 24 + len(payload),
                      "request_ms": round(elapsed * 1000, 2), "missing": len(missing)}
        if not missing:
            return statistics

        previous = -1
        deltas = []
        for position in missing:
            deltas.append(varint(position - previous - 1))
            previous = position
        request = frame(CHIPNET, "getblocktxn", block_hash + varint(len(missing)) + b"".join(deltas))
        started = perf_counter()
        sock.sendall(request)
        kind, repair = wait_for(sock, b"blocktxn", b"block", b"notfound")
        if kind != b"blocktxn":
            raise RelayError("peer did not serve the requested BIP152 transactions")
        reader = Reader(repair)
        if reader.take(32) != block_hash or compact_size(reader, len(block)) != len(missing):
            raise RelayError("invalid blocktxn response")
        recovered = [transaction(reader) for _ in missing]
        reader.finish()
        if recovered != [block[position] for position in missing]:
            raise RelayError("BIP152 returned different transaction bodies")
        statistics.update(
            repair_request_bytes=len(request),
            repair_response_bytes=24 + len(repair),
            repair_ms=round((perf_counter() - started) * 1000, 2),
        )
        return statistics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("raw_block", type=Path, help="hex from getblock HASH 0")
    parser.add_argument("output", type=Path, help="local JSON relay fixture")
    parser.add_argument("--peer", help="optional native Knuth Chipnet P2P peer")
    parser.add_argument("--port", type=int, default=48333)
    parser.add_argument("--missing", type=int, default=0,
                        help="simulate missing transactions at evenly spaced positions")
    args = parser.parse_args()
    header, block = parse_block(bytes.fromhex(args.raw_block.read_text()))
    count = len(block) - 1
    if not 0 <= args.missing <= count:
        parser.error("--missing must fit in the block excluding coinbase")
    missing = {1 + i * count // args.missing for i in range(args.missing)}
    fixture = {
        "header": header.hex(),
        "block": [tx.hex() for tx in block],
        "inventory": [hash256(tx)[::-1].hex() for tx in block[1:]],
        "mempool": [tx.hex() for index, tx in enumerate(block[1:], 1) if index not in missing],
    }
    args.output.write_text(json.dumps(fixture) + "\n")
    result = {"hash": hash256(header)[::-1].hex(), "transactions": count, "missing": len(missing)}
    if args.peer:
        result["native"] = probe(args.peer, args.port, header, block, missing)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
