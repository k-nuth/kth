"""Common wire and BCH block helpers for the isolated relay experiment."""

from hashlib import sha256
from pathlib import Path
import json
import socket
import struct
import sys
from time import perf_counter
from concurrent.futures import ThreadPoolExecutor

MAX_TRANSACTIONS = 1_000_000
MAX_FRAME_BYTES = 64 * 1024 * 1024
FULL_BLOCK = 250
GET_FULL_BLOCK = 251


class RelayError(ValueError):
    """The announcement cannot be decoded or verified."""


def hash256(data):
    return sha256(sha256(data).digest()).digest()


def merkle_root(txids):
    if not txids:
        raise RelayError("empty block")
    level = list(txids)
    while len(level) > 1:
        if len(level) % 2:
            level.append(level[-1])
        level = [hash256(level[i] + level[i + 1]) for i in range(0, len(level), 2)]
    return level[0]


def canonical_order(txids):
    # CTOR compares txids as little-endian 256-bit integers.
    return sorted(txids, key=lambda digest: digest[::-1])


def verify_reconstruction(header, coinbase, transactions, expected_count):
    txids = {hash256(tx): tx for tx in transactions}
    coinbase_id = hash256(coinbase)
    if len(txids) != len(transactions) or coinbase_id in txids:
        raise RelayError("duplicate transaction")
    if len(txids) + 1 != expected_count:
        raise RelayError("wrong transaction count")
    ordered = canonical_order(txids)
    if merkle_root([coinbase_id, *ordered]) != header[36:68]:
        raise RelayError("Merkle root mismatch")
    return [coinbase, *(txids[txid] for txid in ordered)]


def u32(value):
    return struct.pack("<I", value)


def encode_transactions(transactions):
    return u32(len(transactions)) + b"".join(u32(len(tx)) + tx for tx in transactions)


class Reader:
    def __init__(self, data):
        self.data = memoryview(data)
        self.offset = 0

    @property
    def remaining(self):
        return len(self.data) - self.offset

    def take(self, size):
        if size < 0 or size > self.remaining:
            raise RelayError("truncated message")
        result = self.data[self.offset:self.offset + size]
        self.offset += size
        return result

    def u32(self):
        return int.from_bytes(self.take(4), "little")

    def count(self, limit, minimum_size=0):
        count = self.u32()
        if count > limit or count * minimum_size > self.remaining:
            raise RelayError("message count exceeds bounds")
        return count

    def transactions(self, limit=MAX_TRANSACTIONS):
        count = self.count(limit, 5)
        result = []
        for _ in range(count):
            size = self.u32()
            if size == 0:
                raise RelayError("empty transaction")
            result.append(bytes(self.take(size)))
        return result

    def finish(self):
        if self.remaining:
            raise RelayError("trailing bytes")


def receive_exact(sock, size):
    payload = bytearray(size)
    view = memoryview(payload)
    while view:
        count = sock.recv_into(view)
        if not count:
            raise RelayError("connection closed")
        view = view[count:]
    return payload


def send(sock, kind, payload=b""):
    if len(payload) + 1 > MAX_FRAME_BYTES:
        raise RelayError("frame exceeds size limit")
    sock.sendall(u32(len(payload) + 1) + bytes([kind]) + payload)
    return len(payload) + 5


def receive(sock):
    size = int.from_bytes(receive_exact(sock, 4), "little")
    if not 1 <= size <= MAX_FRAME_BYTES:
        raise RelayError("invalid frame length")
    body = receive_exact(sock, size)
    return body[0], memoryview(body)[1:]


def serve_fallback(sock, header, block, request):
    kind, requested_hash = request
    if kind != GET_FULL_BLOCK or requested_hash != hash256(header):
        raise RelayError("unexpected fallback request")
    return send(sock, FULL_BLOCK, header + encode_transactions(block))


def receive_fallback(sock, header):
    send(sock, GET_FULL_BLOCK, hash256(header))
    kind, payload = receive(sock)
    reader = Reader(payload)
    if kind != FULL_BLOCK or reader.take(80) != header:
        raise RelayError("fallback returned a different block")
    block = reader.transactions()
    reader.finish()
    if not block or verify_reconstruction(header, block[0], block[1:], len(block)) != block:
        raise RelayError("invalid fallback block")
    return block


def run_loopback(sender, receiver):
    with socket.socket() as listener, ThreadPoolExecutor(max_workers=1) as pool:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(30)

        def serve():
            conn, _address = listener.accept()
            with conn:
                conn.settimeout(30)
                conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                return sender(conn)

        future = pool.submit(serve)
        with socket.create_connection(listener.getsockname(), timeout=30) as conn:
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            received = receiver(conn)
        return future.result(), received


def synthetic_fixture(count, mempool_size, missing, tx_bytes=250):
    if not 1 <= count < MAX_TRANSACTIONS or not 0 <= missing <= count:
        raise ValueError("invalid block size or miss count")
    if not count - missing <= mempool_size <= MAX_TRANSACTIONS or not 8 <= tx_bytes <= 1_000:
        raise ValueError("invalid mempool size or synthetic transaction size")

    def transaction(index):
        return index.to_bytes(8, "little") + bytes(tx_bytes - 8)

    # Opaque deterministic bodies for propagation tests only.
    coinbase = b"synthetic coinbase"
    transactions = {}
    mempool = {}
    for index in range(count + mempool_size - (count - missing)):
        tx = transaction(index)
        txid = hash256(tx)
        if index < count:
            transactions[txid] = tx
        if index >= missing:
            mempool[txid] = tx

    ordered = canonical_order(transactions)
    root = merkle_root([hash256(coinbase), *ordered])
    header = bytes(36) + root + bytes(12)
    return header, [coinbase, *(transactions[txid] for txid in ordered)], mempool


def fixture_from_file(filename):
    data = json.loads(Path(filename).read_text())
    header = bytes.fromhex(data["header"])
    block = [bytes.fromhex(tx) for tx in data["block"]]
    if len(header) != 80 or not block or len(block) > MAX_TRANSACTIONS:
        raise RelayError("invalid block fixture")
    if verify_reconstruction(header, block[0], block[1:], len(block)) != block:
        raise RelayError("block fixture must be in canonical BCH order")
    mempool = {}
    for encoded in data["mempool"]:
        tx = bytes.fromhex(encoded)
        mempool[hash256(tx)] = tx
    if len(mempool) > MAX_TRANSACTIONS:
        raise RelayError("mempool exceeds limit")
    return header, block, mempool


def run_and_print(endpoints, args, setup=None):
    if args.fixture:
        header, block, mempool = fixture_from_file(args.fixture)
    else:
        header, block, mempool = synthetic_fixture(args.transactions, args.mempool, args.missing)
    if setup is not None:
        setup(args, block)
    send_block, receive_block = endpoints(header, block, mempool, args)
    if args.listen:
        with socket.socket() as listener:
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            listener.bind(("127.0.0.1", args.listen))
            listener.listen(1)
            print(f"Listening on 127.0.0.1:{args.listen}", file=sys.stderr, flush=True)
            listener.settimeout(30)
            for _ in range(args.repeat):
                sock, _ = listener.accept()
                with sock:
                    sock.settimeout(30)
                    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    print(json.dumps(send_block(sock), indent=2), flush=True)
        return
    for _ in range(args.repeat):
        started = perf_counter()
        if args.connect:
            with socket.create_connection(("127.0.0.1", args.connect), timeout=30) as sock:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                receiver = receive_block(sock)
            sender = {}
        else:
            sender, receiver = run_loopback(send_block, receive_block)
        if receiver.pop("block") != block:
            raise RelayError("relay reconstructed a different block")
        print(json.dumps({
            "transactions": len(block) - 1,
            "bip152_short_id_bytes": 6 * (len(block) - 1),
            "session_ms": round(1000 * (perf_counter() - started), 2),
            **sender,
            **receiver,
        }, indent=2), flush=True)


def add_transport_arguments(parser):
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--listen", type=int, metavar="PORT", help="send on a loopback TCP port")
    mode.add_argument("--connect", type=int, metavar="PORT", help="receive on a loopback TCP port")
    parser.add_argument("--repeat", type=int, default=1, choices=range(1, 101), metavar="N")
