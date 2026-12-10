# Graphene-style block relay experiment

This Python experiment exchanges a block over loopback TCP using a Bloom
filter and an invertible Bloom lookup table (IBLT). It uses no third-party
packages.

```sh
cd experiments/block-relay
python3 -m unittest -v
python3 relay.py --transactions 100000 --mempool 200000 --missing 100 --estimated-missing 100
python3 relay.py --transactions 100 --mempool 200 --missing 20 --rows 1 --force-sketch
```

The receiver advertises its mempool size. The sender builds a salted, 64-bit
fingerprint set for the block, sends a Bloom filter and a three-partition
IBLT, and includes the BCH header, transaction count and coinbase. The
receiver scans its mempool for candidates and subtracts them from the sketch.
Peeling the residue identifies false positives and missing fingerprints.
The receiver asks for all missing bodies in a single request, reconstructs the
block in CTOR order and checks the transaction count and Merkle root. When
reconciliation fails, it requests the full block. The sender can also send
the full block immediately when its sketch would be larger.

Use `--fixture` with JSON fields `header` (80 bytes, hex), `block` (coinbase
then CTOR-ordered raw transactions, hex) and `mempool` (receiver's raw
transactions, hex). Default synthetic bodies exercise reconstruction only.
The reported BIP152 figure is the size of its short IDs. Timing is local
Python replay. Sketch sizing depends on the configured estimate for missing
transactions, with slack for Bloom false positives. Different salts can
produce different reconciliation outcomes.

The framing follows the approach in the [Graphene
paper](https://web.cs.umass.edu/publication/docs/2019/UM-CS-2019-001.pdf).
It uses an experimental wire format. It does not interoperate with Bitcoin
Unlimited, negotiate with Knuth, publish to BCH peers, validate proof of work,
or run consensus checks.

## Replay a real Chipnet block

Save the hex result of `getblock HASH 0` to `block.hex`. The replay tool
checks the block framing, CTOR and Merkle root, then creates a fixture. It
can also request the same block from a native BCH P2P peer as BIP152 and
check the returned prefilled and missing transaction bodies. Use a recent
block so the peer can serve the compact format. `--missing` selects which
block transactions to omit from the fixture's receiver.

```sh
python3 chipnet_replay.py block.hex fixture.json --missing 4 --peer 127.0.0.1 --port 48333
python3 relay.py --fixture fixture.json
```

For two hosts, copy the experiment and the fixture to the sender and run
`python3 relay.py --fixture fixture.json --listen 54884 --repeat 20`. Forward
the sender's loopback port using SSH and run
`python3 relay.py --fixture fixture.json --connect 54884 --repeat 20` on
the receiver. `ready_to_verified_ms` starts with the receiver's request or
acknowledgment on the established connection. It includes reconstruction
and recovery when needed. The native probe reports wire request timings
and checks its response against the fixture, whose block was already
verified against the Merkle root. These timings do not measure native C++
validation or spontaneous tip propagation.

### First network replay

On 2026-12-10, Chipnet block 368329
(`00000000000012218ac846e862c82e4352e4b14279553bd57d2c85a1bcafe155`)
had 64 non-coinbase transactions. With four deliberately missing, 20
trials per protocol over an SSH tunnel to the same host gave:

| Path | Median | p95 | Block and repair bytes, both directions |
| --- | ---: | ---: | ---: |
| Native Knuth BIP152 | 120.83 ms | 130.60 ms | 2,952 |
| Shared inventory | 60.00 ms | 63.43 ms | 2,416 |
| Graphene | 120.13 ms | 121.97 ms | 3,809 |

The native total includes the 49-byte `getdata` request. The experimental
totals cover the block announcement and any missing-transaction exchange.
They exclude preparation frames. Shared inventory also exchanged a
2,065-byte offer and a 21-byte acknowledgment for this fixture.
This compares the request and repair paths for one small block with
deliberate misses. Native high-bandwidth announcements already skip the
`getdata` request, so the timings should not be read as a comparison of
unsolicited announcement latency.

## Native Knuth experiment

Build both native BCH nodes with the Conan option
`-o '&:experimental_block_relay=True'` (CMake
`-DKTH_WITH_EXPERIMENTAL_BLOCK_RELAY=ON`). The build option defaults to
`False`. Then enable `node.experimental_block_relay = true` on both nodes. The
setting defaults to false. The private `kthgraphene` and `kthgrepair`
protocol is negotiated over TCP on peers with a local high-bandwidth
compact block slot. Keep `node.compact_blocks_high_bandwidth` enabled.
Other peers keep their normal announcements.

A receiver provides its mempool size at negotiation. The sending node
uses it to budget for Bloom false positives, with additional cells for
estimated missing transactions. A sketch larger than the corresponding
short ID list is bypassed. Sketch reconstruction tests the header before
scanning the mempool, limits the number of transactions and sketch cells,
and requests missing bodies in one bounded repair message. If the sketch
fails, or repair times out, the node asks for a BIP152 compact block.
Ordinary block download is available if that request fails.

The native protocol uses salted SipHash fingerprints and its own wire
format. Run both nodes from this branch. The rebuilt block goes through
normal admission after the header and Merkle checks.
