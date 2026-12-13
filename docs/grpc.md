# gRPC + Protobuf interface

A node built with `rpc=grpc` serves a typed API over gRPC: queries of the chain
and the mempool, the submission of transactions, and mining.
The schema is [`src/node/proto/kth/rpc/v1/node.proto`](../src/node/proto/kth/rpc/v1/node.proto)
(package `kth.rpc.v1`, service `NodeService`). It is a different frontend from
the [JSON-RPC server](json-rpc.md): the backend is chosen when the node is built,
and exactly one is compiled in. A node built with `rpc=grpc` therefore has no
JSON-RPC, nothing but the methods below: three reads, `SubmitTransaction`, the
counterpart of `sendrawtransaction`, the four mining methods, the
counterparts of `getblocktemplate`, `getblocktemplatelight`, `submitblock` and
`submitblocklight`, and `WatchMiningWork` for mining-work updates. It suits
indexers, explorers, clients that broadcast their own transactions, and miners
and pools.

## API (v1)

| Method | Request | Answer |
| --- | --- | --- |
| `GetChainInfo` | none | network, `block_height`, `best_block_hash`, `header_height` |
| `GetBlock` | `hash` (32 bytes) | `raw_block` (wire serialization), `height` |
| `GetTransaction` | `hash` (32 bytes) | `raw_transaction` (wire serialization), `confirmation` (absent for a mempool transaction) |
| `SubmitTransaction` | `raw_transaction` (wire serialization) | `hash` of the transaction, once the mempool holds it |
| `GetBlockTemplate` | none | `next_block` (a `BlockTemplate`), `transactions` (each in wire serialization, with its hash, `depends`, fee and SigChecks) |
| `GetBlockTemplateLight` | none | `next_block`, `job_id`, `merkle_branch` |
| `SubmitBlock` | `raw_block` (wire serialization) | `verdict`, `reason`, `hash` of the block |
| `SubmitBlockLight` | `raw_block` (the solved header and the coinbase), `job_id` | `verdict`, `reason`, `hash` of the block |
| `WatchMiningWork` | none | stream of `MiningWorkEvent` (`best_block_hash`, `block_height`, `change`: `INITIAL`, `TIP`, or `MEMPOOL`) |

Hashes are **raw 32 bytes in internal (wire) order**, which is the *reverse* of
the hex that explorers and bitcoind-style RPC display. Blocks and transactions
come back exactly as the consensus wire format, not as hex or JSON. A hash that
is not 32 bytes is `INVALID_ARGUMENT`; the server never reverses, pads or
truncates.

| Status | Meaning |
| --- | --- |
| `OK` | success |
| `INVALID_ARGUMENT` | malformed request (a hash that is not 32 bytes, bytes that are not one transaction or one block) |
| `NOT_FOUND` | the node does not have it (for `SubmitBlockLight`, the job) |
| `RESOURCE_EXHAUSTED` | at the in-flight limit (retry), or the request or the answer exceeds its size limit |
| `UNAUTHENTICATED` | missing or wrong credentials |
| `UNAVAILABLE` | node shutting down or its chain is not serving; for a template, the node cannot give work yet |
| `ABORTED` | the chain tip moved while the answer was assembled (retry) |
| `CANCELLED` | the client cancelled, or the server shut down |
| `INTERNAL` | unexpected chain failure; the message names the operation |

Not in v1: queries by height, address or script.

### Submitting a transaction

`SubmitTransaction` takes exactly one transaction in consensus wire
serialization (raw bytes, not hex), validates it and admits it to the mempool
through `block_chain::submit_transaction`, the entry of every transaction from
outside the node; from there it is relayed and mined. It answers `OK` with the
transaction's hash (32 bytes, internal order) once the mempool holds it, also
when it already did, so sending a transaction again is safe. Otherwise the
status is a verdict on the transaction, and on this method four codes mean:

| Status | The transaction |
| --- | --- |
| `INVALID_ARGUMENT` | is not one: the bytes do not decode, or something follows them |
| `NOT_FOUND` | spends an output this node does not know as unspent: it never existed, its transaction has not arrived, or it is already spent in a block |
| `ALREADY_EXISTS` | is already in a block of the active chain |
| `ABORTED` | spends an input that a different transaction in the mempool spends; the same bytes cannot succeed while that one is there |
| `FAILED_PRECONDITION` | is invalid, or against this node's policy; the message names the rule |

`UNAVAILABLE`, `CANCELLED`, `RESOURCE_EXHAUSTED` and `INTERNAL` say nothing
about the transaction. The decision is the one `sendrawtransaction` makes
(`kth/node/rpc/tx_submission.hpp`), so the two cannot disagree. As there, a
confirmed transaction is recognized through the UTXO set, which knows it only
while one of its outputs is unspent; after that it is `NOT_FOUND`. Cancelling
the call cancels a submission that is still waiting its turn; one that
validation has already taken runs to its end, and the transaction may be
admitted although nobody reads the answer.

### Mining

The four unary mining methods answer from the mining work every RPC backend shares
(`kth/node/rpc/mining_work.hpp`), so they cannot disagree with their JSON-RPC
counterparts.

`WatchMiningWork` is a server-streaming call for miners that want to be notified
whenever a template becomes stale. It immediately emits an `INITIAL` event with
the current connected tip hash and height, then watches the node's
`work_changes` doorbell without polling and emits `TIP` whenever the active tip
changes (taking precedence if both tip and mempool moved together) or `MEMPOOL`
whenever the mempool changes at the same tip. Spurious wake-ups with no state
movement are suppressed. While a block is being connected the stream sends
nothing: the mempool can change for a tip not published yet, so it waits for
the ring that ends the connection and then sends `TIP`. It ends with
`UNAVAILABLE` if the chain cannot serve work or when the server shuts down, or
`RESOURCE_EXHAUSTED` if `max_streams` is already reached (leaving
`max_in_flight` for unary calls untouched).

`GetBlockTemplate` is `getblocktemplate` in template mode, without
long polling: the template the chain's cache holds for the next block, with
the default coinbase reserve, and its transactions in the order they go after
the coinbase. `BlockTemplate` carries what the JSON object does except the
fields that never change (`capabilities`, `mutable`, `noncerange`,
`coinbaseaux`) and `longpollid`; its `target` is the expanded `bits` in
internal byte order, as a block's hash compares against it, and `progress` is
the block's progress under CHIP-2025-03 (`ticks`, `target_time`), absent from a
node built without it.

`GetBlockTemplateLight` is the same template without its transactions. The
node keeps them under `job_id` (the most recent `rpc.gbt_cache_size` jobs, each
for `rpc.gbt_store_time` seconds, in a cache of its own: a job given out by
another backend's server is not known here), and `merkle_branch` is what the
coinbase's hash is folded with to reach the block's merkle root.
`SubmitBlockLight` takes the solved header and the coinbase, serialized as a
block that holds only its coinbase, adds the job's transactions after the
coinbase and judges the block as `SubmitBlock` does. A job the node does not
have, because it never gave it out or it expired, is `NOT_FOUND`.

`SubmitBlock` takes exactly one block in wire serialization, its coinbase
first, and admits it through `block_chain::submit_block`, the way a block from
a peer is admitted. A judged block is answered `OK`, also when it is refused,
as BIP22 answers it with a result: `verdict` says what came of it and `reason`
is the string `submitblock` answers.

| `verdict` | `reason` | The block |
| --- | --- | --- |
| `BLOCK_VERDICT_ACCEPTED` | empty | was valid and new, and the node took it |
| `BLOCK_VERDICT_DUPLICATE` | `duplicate` | was already known and valid |
| `BLOCK_VERDICT_DUPLICATE_INVALID` | `duplicate-invalid` | was already known and invalid |
| `BLOCK_VERDICT_DUPLICATE_INCONCLUSIVE` | `duplicate-inconclusive` | was already known and not judged |
| `BLOCK_VERDICT_INCONCLUSIVE` | `inconclusive` | was kept without a verdict: it does not extend the most-work chain |
| `BLOCK_VERDICT_REJECTED` | BIP22's reason (`high-hash`, `bad-txnmrklroot`, ..., `rejected`) | was refused |

Bytes that are not one block whose first transaction is a coinbase are
`INVALID_ARGUMENT`. `UNAVAILABLE` (the node is stopping) and `INTERNAL` (it
could not judge the block) say nothing about the block. Admission is not
interrupted by a cancelled call, as for a transaction.

### How blocks are found

`block_chain::fetch_block(hash)` is a stub on this chain (it always reports not
found: block storage moved to flat files, issue #491), so `GetBlock` does not use
it. It resolves the block the way the chain serves bodies: hash → height →
`fetch_blocks_raw(height, height)`, the **active chain's** flat-file body, read on
the chain's priority pool. The bytes must hash to the requested hash (a block on a
side branch or without a stored body is `NOT_FOUND`), and the active chain must
still hold that hash after the read (otherwise `ABORTED`, retry). The stored wire
bytes are returned as they are. The size of a body is only known once read, so
the response limit is enforced after the read, not before the allocation.

`GetTransaction` still calls `fetch_transaction`, whose confirmed branch is a stub
too, so only **mempool** transactions are found until a by-hash transaction index
exists; the `NOT_FOUND` message says so. `GetChainInfo` reads the chain's
published view, so the height and hash it reports always belong together.

## Building

```sh
conan install . -o '&:rpc=grpc' -o '&:consensus=False' -s compiler.cppstd=23 ...
```

| Dependency | Pin | Notes |
| --- | --- | --- |
| `grpc` | `1.84.0` (recipe revision pinned) | host, and `tool_requires` for `grpc_cpp_plugin` |
| `protobuf` | `6.33.5` (revision pinned) | host, and `tool_requires` for `protoc` |
| `asio-grpc` | `3.7.0` (revision pinned) | header-only; `backend=asio`, i.e. the node's standalone asio |

Other backends do not pull any of this in. `protoc` and `grpc_cpp_plugin` come from
the *build* context, so cross-builds run native generators; CMake finds them on
`PATH` (set by Conan's build environment) or via `-DKTH_PROTOC=` /
`-DKTH_GRPC_CPP_PLUGIN=`. The schema is installed to `share/kth/proto/` and the
generated `kth/rpc/v1/node.pb.h` and `node.grpc.pb.h` to `include/`.

CI: the `rpc=grpc` entry of `.github/workflows/rpc-backends.yml` builds the
backend (with `consensus=False`), runs the gRPC suites, and `conan create`s the
package so `test_package` compiles a consumer against the installed generated
headers.

Known build constraints, with their reasons:

* **`rpc=grpc` with `consensus=True` is refused.** `grpc/1.84.0` requires
  `openssl <4` and does not compile against the `openssl/4.1.0` consensus pins
  (`grpc_tls_crl_provider.cc`: `X509_CRL_get_issuer` now returns a const pointer).
  The recipe fails with that explanation rather than repin OpenSSL.
* `asio-grpc` asks for `asio/[>=1.17 <2]`, which never matches the
  `1.38.3-kth.3` fork pre-release, so the recipe requires the fork with
  `force=True` for this backend only.

## Running

The existing settings apply; the backend is the compiled-in one:

```ini
rpc.enabled  = true          # off by default
rpc.bind     = 127.0.0.1     # loopback IP literal only
rpc.port     = 8332         # JSON-RPC's default; one backend per build, so no clash
rpc.user     = alice
rpc.password = secret
```

Authentication is HTTP-Basic-shaped call metadata:
`authorization: Basic base64(user:password)`. With no user/password configured the
node generates a token and writes `__cookie__:<token>` to `./.cookie`. The file
is created exclusively as a private temporary (owner read/write only, set and
verified before the secret is written), written and synced with every step
checked, then atomically renamed over `.cookie`; a symlink already there is
replaced, never written through. If any step fails the node does not start gRPC
(`start()` fails) rather than serve with a credential it could not store
privately. On Windows the mode bits do not exist; the file inherits its
directory's ACL.

The transport is **plaintext**, so it refuses to start on a non-loopback
`rpc.bind` (and on a missing credential, a taken port, or `rpc.enabled=true`
with an unusable address): an explicit start error, never a silent fallback or an
unauthenticated listener. Exposing it beyond the host needs TLS, which this
backend does not have yet; put it behind an authenticated tunnel meanwhile.

Try it with the smoke client built alongside the node:

```sh
kth-grpc-smoke-client --target 127.0.0.1:8332 --cookie .cookie
kth-grpc-smoke-client --user alice --password secret --block <displayed hash hex>
```

## Limits

| Limit | Default | Behaviour past it |
| --- | --- | --- |
| calls in flight | 16 | next call is refused at once with `RESOURCE_EXHAUSTED` (no queue) |
| open `WatchMiningWork` streams | 16 | next stream is refused at once with `RESOURCE_EXHAUSTED` (kept apart from `max_in_flight`) |
| `GetBlock` bodies being read | 2 | next `GetBlock` is refused with `RESOURCE_EXHAUSTED`; other calls go on |
| request message | 32 MiB + 4 KiB (256 MB + 4 KiB on scalenet) | `RESOURCE_EXHAUSTED` |
| response message | 64 MiB | `RESOURCE_EXHAUSTED` naming the limit (a larger block is not truncated) |
| shutdown grace | 1 s | running calls are then cancelled |

These come from `transport_options`; the node uses the defaults, except the
request limit, which it sets from its network. The request limit is the largest
message a peer may send the node (`get_max_payload_size`), and so the largest
block one can relay, plus 4 KiB for the message around it, so that any block a
peer could relay can be submitted with `SubmitBlock`; gRPC checks credentials
only once a call's message has been received, so it bounds what any local
client can make the node buffer per call. There is no
connection cap or per-call deadline: a client that reads slowly holds one of the
in-flight slots, never a P2P or executor thread. Block bodies are read on the
chain's priority pool, which validation shares, so only two are read at once
whatever the in-flight limit: worst-case body memory is about two blocks, each
held twice while its answer is built. No performance claims are made; nothing
has been benchmarked.

## Architecture

* **`transport`** (`grpc_rpc/transport.hpp`) is the only code that touches gRPC
  and asio-grpc, behind a pimpl. It takes typed `std::function` handlers that
  return `asio::awaitable<expected<Response, status>>`; it knows nothing of the
  chain. That makes it testable with a real generated client on loopback.
* **Threads.** gRPC's own threads are internal. The transport adds two it owns
  and joins: the transport's thread, running the `agrpc::GrpcContext` (where
  handlers start and resume), and, once asked to stop, one that performs the
  blocking `grpc::Server::Shutdown`, started by the transport's thread.
* **No locks.** `stop()` is a `std::stop_source` request, from any thread; its
  callback posts the shutdown to the transport's thread. Admission and its count,
  and the count of block reads, belong to the transport's thread alone.
  `start()`, `join()` and `port()` are the owner's. Nothing blocks a node
  executor thread.
* **Chain access.** A handler validates its request on the transport thread (a
  hash's length, or that the bytes of a submission decode to one transaction or
  one block), then
  `co_spawn`s the chain call onto the chain's executor (`block_chain::executor()`,
  which is the chain's priority pool, not a strand) and awaits it. The reader
  uses only what the chain makes safe from any thread: the published chain view,
  the header index and the `fetch_*` queries; a submission goes through
  `submit_transaction`, which takes its own turn in the chain's admission, and a
  block through `submit_block`. The chain executor never waits on gRPC. Large
  blocks and full templates are serialized on the transport thread.
* **Bounded admission.** Calls are counted on the transport's thread before any
  work starts; past `max_in_flight` they are refused. That bound also caps the work queued
  on the chain executor, so no extra queue exists to overflow.
* **Cancellation and ownership.** Each handler races the call's own end
  (`wait_for_done`), so a client cancel or a shutdown past the grace period
  cancels the handler and the chain hop it awaits. Every hop is owned by the
  handler awaiting it; the registration coroutines complete only after all
  handlers do; nothing is detached.
* **Shutdown order** (`full_node`): `stop()` signals (also when only the network
  was stopped: `run()` stops the gRPC server when its core tasks end); `join()`
  runs on the owner's wind-down thread, never an executor thread, after `run()`
  completes, and joins the gRPC server **first** (its calls still need the network executor and the chain),
  then the network pool, then stops and closes the chain. Stopping before starting
  makes `start()` fail, and a transport that never started joins immediately.
