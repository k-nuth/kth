# Optional features

Some features are not part of the Bitcoin Cash protocol that every node speaks:
a node works on the network without them, and other implementations may or may
not have them. Each of those is built only when asked for.

## The rule

An optional feature has:

- **A Conan option** named after the feature, **off by default**. It sets the CMake
  option `KTH_WITH_<FEATURE>` and the compile definition of the same name.
- **Its sources behind that option.** With the option off, nothing of the
  feature is compiled, and its headers refuse to be included.
- **Its tests in an executable of their own**, built only with the option on.
- **One workflow** that builds with the option on and runs those tests, and no
  others. The main workflows build with every optional feature off.

One option covers a whole feature: what is already in the tree and what later
pull requests add to it.

## Features

| Option | Feature | Tests | Workflow |
|---|---|---|---|
| `neutrino` | Compact block filters for light wallets (Neutrino, BIP157/158): the Golomb-coded set, the regular filter of a block, the script filter of a block with its entry tree, the six filter messages (`getcfilters`, `cfilter`, `getcfheaders`, `cfheaders`, `getcfcheckpt`, `cfcheckpt`), the four messages of the script filter tree (`getcfrange`, `cfrange`, `getcfproof`, `cfproof`), and serving the regular filter to peers ([compact-filters.md](compact-filters.md)) | `kth_domain_neutrino_test`, `kth_node_neutrino_test` | `neutrino.yml` |
| `socks5` | Outbound connections through a SOCKS5 proxy, for a node behind Tor: `net.proxy` and `net.proxy_randomize` ([outbound-tor.md](outbound-tor.md)). A build without it refuses to start with `net.proxy` set, and never connects directly in its place | `kth_network_socks5_test`, `kth_node_socks5_test` | `socks5.yml` |
| `i2p` | BCH peers over I2P through the SAM 3.1 bridge of a router, outbound and inbound: `net.i2psam`, `net.i2p_accept_incoming` and `net.i2p_private_key_file` ([i2p.md](i2p.md)). A build without it refuses to start with `net.i2psam` set. Every build keeps and relays the I2P and Tor v3 addresses seeds announce | `kth_network_i2p_test`, `kth_node_i2p_test` | `i2p.yml` |
| `bloom_filters` | Serving wallets that load a bloom filter (BIP37): `filterload`, `filteradd`, `filterclear`, `merkleblock` answers and filtered announcements, under `node.bloom_filters` ([bloom-filters.md](bloom-filters.md)). A build without it never sets the bloom filter service bit and refuses to start with `node.bloom_filters = true` | `kth_node_bloom_filters_test` | `bloom-filters.yml` |
| `sv2` | Stratum V2 for pools and miners: the frame header, the protocol's data types, the Template Distribution messages and the connection that reads and writes them (sv2-spec 03 and 07), the Template Provider that serves templates to a pool or a Job Declarator, under `sv2.enabled`, its Noise transport with the HKDF and ChaCha20-Poly1305 it needs (sv2-spec 04), under `sv2.noise`, and the Mining Protocol with standard and extended channels for solo miners on the same listener (sv2-spec 05), under `sv2.mining.enabled` ([sv2.md](sv2.md)). A build without it refuses to start with `sv2.enabled` or `sv2.noise` set | `kth_infrastructure_sv2_test`, `kth_node_sv2_test` | `sv2.yml` |
| `hybrid_signatures` | Signatures of two schemes at once, secp256k1 and the post-quantum SLH-DSA-SHA2-128s (CHIP-2026-06 "Post-Quantum and Hybrid Signatures", a draft proposed for the upgrade of May 2028, Peano): the registry of signature schemes, the layout of a compound public key and of its signature, the generation of an SLH-DSA-SHA2-128s key pair, signing and the verification of a signature (NIST FIPS 205), also in the C API (`kth/capi/slhdsa.h`), and `OP_CHECKSIG`, `OP_CHECKDATASIG` and the bit-field `OP_CHECKMULTISIG` (with their `VERIFY` forms) taking a compound key under the script flag `bch_hybrid_signatures`. The flag is set from the date of Peano, `fork.peano_activation_time`, which no network has by default. A build without it refuses to start with that date set. With the option `consensus` the scripts are validated by the consensus library, which carries the reference implementation of the CHIP ([hybrid-signatures.md](hybrid-signatures.md)) | `kth_infrastructure_hybrid_signatures_test`, `kth_domain_hybrid_signatures_test`, `kth_capi_hybrid_signatures_test`, `kth_blockchain_hybrid_signatures_test` (with the option `consensus`) | `hybrid-signatures.yml` |

`neutrino` needs `currency=BCH`: the regular filter it builds is the one of
Bitcoin Cash, which is not the basic filter of BIP158. `hybrid_signatures`
needs it too: the proposal is one of Bitcoin Cash.

## Building with a feature on

```
conan install conanfile.py --version 0.0.0 -of build --build=missing \
    -o tests=True -o neutrino=True
cmake --preset conan-release -DGLOBAL_BUILD=ON -DENABLE_TEST=ON
cmake --build --preset conan-release --target kth_domain_neutrino_test kth_node_neutrino_test
```
