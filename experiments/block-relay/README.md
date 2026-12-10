# Shared-inventory block relay experiment

This Python experiment exchanges a block over a loopback TCP connection using
one acknowledged inventory generation. It uses no third-party packages.

```sh
cd experiments/block-relay
python3 -m unittest -v
python3 relay.py --transactions 100000 --mempool 200000 --missing 100
python3 relay.py --transactions 100 --mempool 200 --missing 10 --reset
```

At setup, the sender offers a generation and an ordered inventory of full
txids. The receiver acknowledges the subset for which it has transaction
bytes and can pin them within its retention budget. The generation lasts
for the test session. The announcement carries the 80-byte BCH header, the
generation, a transaction count, a bitmap or gap list selecting acknowledged
positions, and the coinbase plus any unacknowledged block transactions. The
recipient reconstructs in CTOR order and checks the transaction count and
Merkle root. A lost generation triggers full-block recovery. The sender
chooses a full block if the inventory announcement would be larger.

The offer is deliberately accounted for separately. The experiment sends
all of its txids in one setup message. A live implementation would derive
these positions from transaction announcements already on the connection
and amortize its acknowledgments across blocks. This experiment measures
neither that amortization nor the behavior of live mempools.

Use `--fixture` with JSON fields `header` (80 bytes, hex), `block` (coinbase
then CTOR-ordered raw transactions, hex), `inventory` (sender's preceding txids
in RPC/display hex byte order), and `mempool` (receiver's raw transactions,
hex). Default synthetic bodies exercise reconstruction only. The reported
BIP152 figure is the size of its short IDs. Timing is local Python replay.

The framing is experimental. It does not negotiate with Knuth, publish
to BCH peers, validate proof of work or run consensus checks. The experiment
compares serialized data and checks reconstruction before integrating with
the node.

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
setting defaults to false. The private `kthinvrelay` protocol is negotiated
over TCP on peers with a local high-bandwidth compact block slot. Keep
`node.compact_blocks_high_bandwidth` enabled. Other peers keep their normal
announcements.

The sender transmits transaction announcements as incremental,
generation-scoped offers for negotiated peers, in batches of at most 5,000
transaction IDs on the existing announcement schedule. The recipient uses
the same transaction relay as for an ordinary `inv` to fetch missing bodies.
It acknowledges slots as it pins the transaction bodies, including those
admitted after the offer. Pinning is bounded to 32 MiB of serialized
transactions per peer. The window can hold up to 200,000 slots. The native format chooses between a bitmap and
CompactSize-encoded gaps. It includes bodies outside the acknowledged set
when the complete announcement is at most 16 KiB larger than its
coinbase-only BIP152 equivalent. This fixed experimental margin bounds the
cost of sending a transaction the receiver may already have from another
peer. At rollover, a late block referencing a released generation falls
back to BIP152.

This native protocol is distinct from the original Python replay. It uses
the node's existing wire transaction serialization and sends the rebuilt
block through the usual admission path after checking the header and Merkle
root. Both versions in an experiment should run the same branch.

### Preannounced mining templates

Set `node.experimental_template_relay = true` on both nodes, using the same
experimental Conan build and high-bandwidth compact slots. It also enables
shared-inventory fallback. The setting is off by default. It shares the
selection from getblocktemplate, getblocktemplatelight and the Stratum V2
Template Provider with peers that negotiate template relay.

The offer identifies the parent and the transaction selection without the
coinbase. It reuses acknowledged inventory slots and lists full IDs for
transactions outside that inventory. The recipient prepares the CTOR order
and the coinbase's Merkle branch. It acknowledges only a complete selection.
It retains one incoming template per connection, bounded to 32 MiB of
serialized transactions. If a body is missing, ordinary transaction relay
continues independently.

For a connected block that matches an acknowledged selection, the sender
relays the header, coinbase and template ID. The receiver checks the header
and folds the coinbase into the prepared Merkle branch before submitting the
full block for the node's normal validation. A changed selection or an
unacknowledged offer uses shared inventory or BIP152. Peers with the original
inventory feature can still negotiate that feature on its own.
