# Hybrid signatures

Hybrid signatures are an optional feature: the node has them when built with
the Conan option `hybrid_signatures=True`
([optional-features.md](optional-features.md)). They are a draft, CHIP-2026-06
"Post-Quantum and Hybrid Signatures", proposed for the upgrade of May 2028,
Peano.

The rules are in force from the date of Peano, `fork.peano_activation_time`, a
median time past in seconds. No network has that date by default, so a node
takes compound keys only where its operator sets it. A build without the
feature, or with the option `consensus`, refuses to start with the date set.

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
