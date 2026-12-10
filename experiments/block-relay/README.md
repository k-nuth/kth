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
