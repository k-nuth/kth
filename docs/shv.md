# Simplified Header Verification

[CHIP-2026-02](https://gitlab.com/0353F40E/mmr) proposes a compact
commitment to a sequence of Bitcoin Cash block hashes. A light client keeps a
Merkle Mountain Range (MMR) accumulator and verifies historical headers with
inclusion proofs. The accumulator does not replace header linkage, proof of
work, or the decision to trust an initial checkpoint. SHV requires no consensus
change.

## MMR primitives

The implementation lives in `src/domain`, under `math`, alongside pure domain
primitives. It depends on hashes and containers, with no chain, database or
network dependency. The blockchain layer supplies the connected block hashes
and maintains the index through block connection and disconnection.

A leaf is a block hash. A parent is double-SHA256 of the left hash followed by
the right hash, with no prefixes or height encoding. Peaks are ordered from
largest to smallest mountain. Bagging the peaks duplicates the smaller subtree
until its height matches the next larger peak, then merges them. The result is
the same as Bitcoin's Merkle root over the same hashes, including Electrum's
`cp_height` commitment. The empty root is the all-zero hash.

The server MMR stores only internal nodes, in creation order: exactly
`n - popcount(n)` hashes for `n` leaves. Block hashes remain external. Callers
provide the preceding leaf when appending to an odd-sized MMR, the final leaf
when querying an odd-sized commitment, and the leaf-level sibling when making
a proof. These hashes must come from the same leaf sequence as the stored
nodes; the MMR cannot authenticate externally supplied leaves on its own.
It can query historical prefixes, generate proofs to a peak or to the root,
and remove leaves from the end by truncating the internal nodes. Removing
leaves permits later chain reorganization handling without rebuilding the
whole index.

The client accumulator keeps only the leaf count and `popcount(n)` peaks. It
can extend its state, verify inclusion proofs and bootstrap from a proof to
the root for the final leaf. Bootstrap checks the supplied trusted root before
returning a state. A client that retains only peaks cannot recover removed
peaks by itself; rewinding it requires a previous trusted state or a proof
authenticated against a trusted commitment.

All sizes are leaf counts, and all leaf indices start at zero. A commitment
at block height `h` contains `h + 1` leaves, including genesis. In particular,
Electrum's `cp_height` becomes `cp_height + 1` when passed as a commitment size.

## Hash order and proof validation

The API takes `kth::hash_digest` values in internal byte order, as produced by
hashing a raw header. Displayed block hashes and Electrum JSON branches have
their bytes reversed. Convert display hex with `kth::decode_hash`; use
`kth::encode_hash` to display an internal hash. Raw header bytes are not reversed.

Bitcoin's duplication rule allows different leaf counts to produce the same
root (CVE-2012-2459). Root proof verification and bootstrap reject a sibling
equal to the current hash when that sibling is on the left, throughout the
proof path, and reject a right-side sibling that does not equal the current
hash at an odd-width padding step along the right edge. Legitimate right-side
padding duplicates remain valid. Proofs must also have the exact length for
their declared size and an in-range leaf index. A root authenticates membership
relative to its trust assumptions; it does not independently validate the
header chain.

Proofs to a peak are checked against trusted accumulator peaks and their known
mountain sizes. They allow duplicate leaves within that trusted structure.
Their sibling count must match the containing mountain's height.

The tests include the canonical [CHIP-2026-02](https://gitlab.com/0353F40E/mmr/-/tags/v1.1.0)
`v1.1.0` vectors (`test_vectors/mmr_test_vectors.json`), covering Bitcoin Merkle
roots, early block hashes, `cp_height` 999 bootstrap/proof vectors, P2P
`getshv`/`shv` wire vectors, right-edge padding cases, and duplicate subtree
attacks.

## Enabling the chain index

Start Knuth with `--node.mmr_index=true`, or set `node.mmr_index = true` in
the configuration file. The default is false. Startup reconstructs the MMR
from the header index in height order, from genesis through the connected
UTXO tip. Downloading headers or storing block bodies does not advance it.
Connected blocks extend the index; disconnecting blocks truncates it before
the replacement chain is published. Roots and proofs are unavailable during
a chain transition.

With the index enabled, Knuth advertises `NODE_SHV` (`1 << 9`) in the version
handshake. With it disabled, Knuth clears that service bit and ignores
`getshv` messages.

## P2P requests and replies

The `getshv` and `shv` payloads implement CHIP-2026-02 v1.1.0: one `shv`
answers one `getshv` against a single connected-chain snapshot, with one
status-tagged entry per request in the request's order; a validly framed batch
exceeding 100 requests receives a 20-point misbehavior penalty and one empty
`shv`; and heights are encoded as canonical Bitcoin `CompactSize` integers.
Heights start at zero; a commitment at height `h` includes `h + 1` block
hashes.

`getshv` begins with a CompactSize request count, followed by these fields
for each request:

| Field | Encoding |
|---|---|
| `type` | One byte: bit 0 selects root (1) or peak (0); bit 1 selects hash (1) or height (0) |
| `commitment_height` | CompactSize |
| `block_hash` or `block_height` | 32-byte internal-order block hash when bit 1 is set; otherwise the height as a CompactSize |

Bits 2 through 7 are reserved and must be zero. Bit 1 still determines the
block selector encoding when reserved bits are set, so a batch with unknown
flags parses cleanly and reports status 4 for that entry. A `getshv` with no
requests receives an `shv` with no entries. Malformed or truncated payloads,
and `getshv` messages arriving while a chain transition withholds the index,
receive no reply.

`shv` begins with a CompactSize entry count. Every entry begins with a common
prefix (`type` echoed from the request, a 1-byte `status`, and
`commitment_height` echoed as CompactSize), followed by the status-specific
fields evaluated in precedence order:

| Status | Precedence | Extra fields | Meaning |
|---|---|---|---|
| 4, reserved type | 1st | none | A reserved bit (`0xfc`) is set in `type` |
| 3, commitment above tip | 2nd | none | `commitment_height` exceeds the connected tip |
| 2, above commitment | 3rd (by height) / 5th (by hash) | `block_height` (CompactSize), `commitment_hash` (32 bytes) | `block_height` (or the resolved hash height) exceeds `commitment_height` |
| 1, not found | 4th (by hash only) | `commitment_hash` (32 bytes) | Hash is unknown or not on the active connected chain |
| 0, found | 6th | `block_height` (CompactSize), `commitment_hash` (32 bytes), `header` (80 bytes), `proof` (CompactSize count `<= 64` + 32-byte hashes), `target` (32 bytes) | Inclusion proof from leaf upward to the root or containing peak |

`commitment_hash` is the active-chain block hash at `commitment_height`,
enabling a light client to distinguish a chain fork from an invalid proof at a
shared commitment block. A status above 4 or a proof length above 64 is
rejected during deserialization.

For example, a proof-to-peak request for block 5 committed at height 10 is
`01 00 0a 05`. Change the type byte to `01` for a proof to the root. A client
hashes the returned header and verifies the branch with
`mmr_accumulator::verify_proof_to_peak` or `verify_proof_to_root` against its
trusted accumulator. A returned target alone does not establish trust.

## RPC

With RPC compiled and enabled,
`getshv ["root"|"peak", commitment_height, block_height_or_hash]` accepts
either a non-negative block height or a 64-character hex block hash and returns
`branch`, raw `header` hex, `blockheight`, `root` (or `peak`), and
`commitmenthash`. JSON hash strings use display order; wire hashes use internal
order. Verbose `getblock` and verbose `getblockheader` include `shvroot` for
blocks on the active connected chain (omitted for side-branch or ahead-of-tip
blocks). See [JSON-RPC](json-rpc.md#header-inclusion-proofs-getshv) for
arguments and errors.
