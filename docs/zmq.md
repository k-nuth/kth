# ZeroMQ notifications

Knuth can publish a ZeroMQ message for each new tip and each transaction, as
BCHN does with its `-zmqpub` options. A pool learns of a new block without
polling, and an indexer such as Fulcrum learns of new transactions as they
come.

ZeroMQ is an [optional feature](optional-features.md): it needs a build with
the Conan option `zmq`, off by default.

```
conan install . -o zmq=True ...
```

A build without it refuses to start with any `zmq.pub` address set, and names
the setting. The option has no effect on WebAssembly builds. The node does not
link libzmq: it speaks the publishing side of ZMTP 3.0 itself, over asio.

## Settings

Each topic is published only when it has an address:

| Setting | BCHN | Publishes |
|---|---|---|
| `zmq.pubhashblock` | `-zmqpubhashblock` | The hash of each new tip |
| `zmq.pubrawblock` | `-zmqpubrawblock` | Each new tip block, serialized |
| `zmq.pubhashtx` | `-zmqpubhashtx` | The hash of each transaction the mempool admits, and of each transaction of a block that joins or leaves the chain |
| `zmq.pubrawtx` | `-zmqpubrawtx` | The same transactions, serialized |
| `zmq.pub<topic>hwm` | Bitcoin Core `-zmqpub<topic>hwm` | The messages queued for one subscriber before the next ones are dropped for it. Default 1000, the libzmq default |

```ini
zmq.pubhashblock = tcp://127.0.0.1:28332
zmq.pubrawtx     = tcp://127.0.0.1:28332
```

The same settings are `--zmq.pubhashblock` and so on, on the command line.

An address is `tcp://` followed by a host and a port. The host is `*` (every
interface), an IPv4 address, or an IPv6 address in brackets
(`tcp://[::1]:28332`). The port is a number from 0 to 65535; with 0 the system
picks a free one, and the log line that names the address gives it. Host names,
interface names and transports other than TCP (`ipc://`, `inproc://`) are
refused.

Several topics may share an address: they are published on one listener, and
their `hwm` settings must be equal, since one listener has one queue length.

Every setting is checked before the chain opens. An address that does not parse,
an `hwm` of 0 (no limit at all in libzmq), or two topics on one address with
different `hwm` values stop the node with a message that names the setting. So
does an address the node cannot listen on.

BCHN also has `-zmqpubhashds` and `-zmqpubrawds` for double-spend proofs. Knuth
has no double-spend proofs, so it has no such settings.

## Messages

Each message has three frames: the topic, the body and a sequence number.

| Topic | Body |
|---|---|
| `hashblock` | The 32-byte block hash, in the byte order JSON-RPC shows it |
| `rawblock` | The block, serialized |
| `hashtx` | The 32-byte transaction id, in the byte order JSON-RPC shows it |
| `rawtx` | The transaction, serialized |

The sequence number is 4 bytes, little endian. Each topic counts its own,
from 0, and moves on each message whether or not anyone receives it, as in
BCHN. A subscriber that sees a gap missed messages: they were dropped at its
`hwm`, or the node could not read a block for `rawblock`.

## When

- **A new tip.** Once the node is in sync, each new tip is published:
  `hashblock`, then `rawblock`. The publisher reads the tip when the chain tells
  it that its work changed; when two blocks connect before it reads, it
  publishes the second. During initial block download nothing is published, as
  in BCHN. The node counts as in sync the first time `getblockchaininfo` would
  give `initialblockdownload` false, and stays so.
- **A block that joins or leaves the chain.** Before the new tip, with
  `hashtx` or `rawtx` set, each transaction of each block that left the chain,
  from the old tip down, and then of each block that joined it, from the fork
  up. A transaction admitted to the mempool is published again with its block.
- **A transaction the mempool admits.** At once, in or out of sync.

This is the order of BCHN's validation interface: `BlockDisconnected`,
`BlockConnected`, then `UpdatedBlockTip`.

## Subscribing

Any ZeroMQ SUB or XSUB socket can subscribe. With pyzmq:

```python
import zmq

socket = zmq.Context().socket(zmq.SUB)
socket.setsockopt(zmq.SUBSCRIBE, b"hashblock")
socket.setsockopt(zmq.SUBSCRIBE, b"rawtx")
socket.connect("tcp://127.0.0.1:28332")
while True:
    topic, body, sequence = socket.recv_multipart()
    print(topic.decode(), int.from_bytes(sequence, "little"), body.hex())
```

A subscription is a prefix of the topic: `hash` receives `hashblock` and
`hashtx`, and an empty one receives every topic published on that address.
Subscribing twice to a prefix holds it once, and one cancel removes it, as in
libzmq.

## Protocol

The node is a ZMTP 3.0 PUB socket with the NULL mechanism, which has no
authentication and no encryption. Keep the addresses on localhost or another
trusted interface, as with BCHN.

- It accepts peers that announce `Socket-Type` SUB or XSUB, of ZMTP 3.0 or
  3.1. Any other peer gets an ERROR command and is closed.
- It reads subscriptions as messages (`0x01` or `0x00` and the prefix) and as
  the SUBSCRIBE and CANCEL commands of ZMTP 3.1, and answers PING with PONG. It
  ignores messages that are not subscriptions.
- It announces version 3.0, so libzmq peers send subscriptions as messages.
- A peer has 30 seconds to complete the handshake, libzmq's
  `ZMQ_HANDSHAKE_IVL` default.

## Limits

- Each subscriber has its own queue of `hwm` messages. A message that does not
  fit is dropped for that subscriber only, and the node logs it once per
  connection and counts the drops when it ends. A slow or stalled subscriber
  never holds back the node or the other subscribers.
- Each address serves 64 connections at once, as the JSON-RPC server and the
  Template Provider do. More wait in the listen backlog until one ends.
- A command from a peer longer than 64 KiB ends the handshake, and after it is
  skipped. The node holds no more than that for one peer.
- Accepted connections use TCP keepalive, as Bitcoin Core sets
  `ZMQ_TCP_KEEPALIVE`.
- Mempool transactions reach the publisher through the chain's transaction
  subscription, which queues 64. A burst that outruns the publisher loses
  transactions there, before they have a sequence number, so no gap shows it.

## getzmqnotifications

A build with the option `zmq` and the JSON-RPC server (`rpc=jsonrpc`, the
default) has the JSON-RPC method `getzmqnotifications`. It returns one entry per
topic with an address, in the order `hashblock`, `hashtx`, `rawblock`, `rawtx`:

```json
[
  {"type": "pubhashblock", "address": "tcp://127.0.0.1:28332", "hwm": 1000},
  {"type": "pubrawtx", "address": "tcp://127.0.0.1:28332", "hwm": 1000}
]
```

With no address set it returns `[]`. It takes no arguments: anything other than
omitted params or an empty array is a `-32602` error. A build without the
option has no such method (`-32601`), as BCHN built without ZeroMQ. gRPC and
Cap'n Proto builds have no equivalent.

## Differences from BCHN

- No transactions of a block are published during initial block download.
  BCHN publishes them; Knuth would have to read each block back from its store
  while it syncs.
- Transactions of a block that left the chain are not published again when
  they come back to the mempool, since Knuth does not take them back.
- No `hashds` and `rawds`.
- `getzmqnotifications` adds the `hwm` of each entry, as Bitcoin Core does, and
  answers arguments with `-32602` where BCHN answers with its help text.
- Addresses are stricter: TCP only, no host or interface names, IPv6 in
  brackets. BCHN passes them on to libzmq.
- When the node cannot read a block for `rawblock`, it skips that message and
  its sequence number. BCHN stops publishing `rawblock` from then on.
- A subscription held twice is held once, as libzmq does, where the ZMTP 3.1
  specification counts them.
