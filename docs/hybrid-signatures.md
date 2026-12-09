# Hybrid signatures

Hybrid signatures are an optional feature: the node has them when built with
the Conan option `hybrid_signatures=True`
([optional-features.md](optional-features.md)). They are a draft, CHIP-2026-06
"Post-Quantum and Hybrid Signatures", proposed for the upgrade of May 2028,
Peano.

The rules are in force from the date of Peano, `fork.peano_activation_time`, a
median time past in seconds. No network has that date by default, so a node
takes compound keys only where its operator sets it. A build without the
feature refuses to start with the date set. With the option `consensus` the
scripts are validated by the consensus library, which carries the reference
implementation of the CHIP.

## Following a network that tries the proposal

A proposal is tried on a temporary network: an existing test network up to
some block, with a wire identifier of its own from there on so that its nodes
do not talk to those of the test network. A node follows one with three
things: the network it was made from, its identifier and its date.

PQ-Tempnet is chipnet up to block 359765:

```ini
network = chipnet
net.identifier = 2933569506
fork.peano_activation_time = 1794744000

# The built-in seeds are chipnet's, whose nodes answer to another identifier:
# name the peers and connect to no others.
net.peer = peer.example.org:58333
net.outbound_connections = 0
```

`net.identifier` is the identifier `0xaedab7e2` in decimal. `net.peer` takes a
node of that network; repeat it for more than one.

The identifier alone is not enough. Without the date the rules are off, and
the node rejects the first block that spends with a compound key, 359766, and
stays at 359765.

The network of a node is the one it is configured with, whatever identifier
and port it is then given: the genesis block, the checkpoints and the limits
are chipnet's here.

## Verifying on a GPU

A signature of the second scheme of a compound key, SLH-DSA-SHA2-128s, takes
about 2,200 compressions of SHA-256 to verify: some 90 microseconds on one
core with the SHA extensions. A build with the feature and the CUDA runtime
(`hybrid_signatures=True` and `secp256k1_gpu=cuda` or `secp256k1_gpu=metal`) has a library function
that verifies them a batch at a time on the GPU,
`secp256k1_turbo::gpu_slhdsa128s::verify`: 3.3 million a second on an
RTX 5070 Ti, 356,000 on the GPU of an Apple M6.

A node built that way and with `signature_verification=secp256k1_turbo` uses
it when it validates a block: each validation thread collects the signatures
of its transactions and verifies them together when it is done with them. A
collection of fewer than 64 (256 with Metal) goes to the CPU, where one core is
faster than a launch of the device; `KTH_SECP256K1_TURBO_GPU_SLHDSA_MIN_BATCH` in the
environment sets another number, and `off` keeps every one on the CPU. So
does a node with no device, or whose device fails. A transaction that is not
in a block yet is verified on the CPU, as before.

`kth_infrastructure_bench_slhdsa_gpu` measures both on the machine it runs
on. The kernel, the numbers and how they were taken are in the
[README of the library](../src/secp256k1-turbo/README.md#slh-dsa-on-the-gpu).
