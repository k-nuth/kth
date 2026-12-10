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
