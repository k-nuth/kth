# Cap'n Proto RPC

A typed node API over [Cap'n Proto RPC](https://capnproto.org/rpc.html):
real capnp RPC (promises, capabilities, cancellation) over capnp serialization,
not capnp bytes inside a custom protocol. It is one of the build-time RPC
backends (see [json-rpc.md](json-rpc.md)); exactly one is compiled in. A node built with `rpc=capnproto` therefore has no JSON-RPC, nothing but the calls
below: three reads, `submitTransaction`, the counterpart of
`sendrawtransaction`, the four single-shot mining calls, the counterparts of
`getblocktemplate`, `getblocktemplatelight`, `submitblock` and
`submitblocklight`, and `createNewBlock` returning a stateful `MiningTemplate`
capability (`getTransactions`, `waitNext`, `submitSolution`). It suits indexers,
explorers, clients that broadcast their own transactions, and miners and pools.

## Building

```
conan install . -o '&:rpc=capnproto' ...        # Conan
cmake ... -DKTH_RPC_BACKEND=capnproto ...       # CMake
```

* `capnproto/1.5.0` (recipe revision pinned in `conanfile.py` and `conan.lock`)
  is a host requirement for the runtime and a `tool_requires` for the schema
  compiler (`capnp`, `capnpc-c++`). The generator therefore runs on the build
  machine when cross compiling; `CapnProtoMacros.cmake` takes it from `PATH`
  when `CMAKE_CROSSCOMPILING` is set. TLS and gzip are disabled (`with_openssl`,
  `with_zlib`), which also keeps the package's `openssl <4` range out of a graph
  that pins openssl 4.x.
* `KTH_WITH_RPC` still means "JSON-RPC compiled in"; this backend defines
  `KTH_WITH_CAPNPROTO_RPC`. `jsonrpc`, `none` and the reserved `grpc` are unchanged.
* The schema is `src/node/schema/kth/rpc/v1/chain.capnp`, namespace
  `kth::rpc::v1`. It is installed to `share/kth/schema/kth/rpc/v1/`, and the
  generated `kth/rpc/v1/chain.capnp.h` to `include/`. The Conan `node`
  component requires `capnproto::capnp-rpc`.
* Not built for WebAssembly.

## Running

```
rpc.enabled  = true
rpc.bind     = 127.0.0.1     # loopback only, see below
rpc.port     = 8332
rpc.user     = alice
rpc.password = secret
```

The same settings as JSON-RPC, same defaults (off at runtime).

**Authentication.** The bootstrap capability is a `Gateway` with a single
method, `login(user, password)`, which returns the `Chain` capability. Nothing
can be read or submitted before it. Credentials are `rpc.user`/`rpc.password`; if both are
empty a `__cookie__` token is generated and used as the password for user
`__cookie__`. It is written when `run()` starts, to `./.cookie` (`server_options::cookie_path`):
a private temporary file is created exclusively next to it (mode 0600 at
creation, no symlink following), written, fsynced and closed with every step
checked, then renamed over `.cookie`, which replaces a pre-existing file or
symlink instead of writing through it; the temporary file is removed on failure.
If any step fails the server logs the error and does **not** listen. On Windows
the file inherits the directory ACL (the mode bits are not enforceable there). Configured credentials
are never ignored. Wrong passwords are compared in constant time; three failures
or no login within 10 s close the connection.

**Loopback only.** There is no TLS in this backend and passwords cross the socket
in the clear, so the server refuses (logs an error and does not listen) any
non-loopback `rpc.bind`. Remote clients should tunnel (SSH, stunnel...).

## API (v1)

| Call | Returns |
| --- | --- |
| `getChainInfo()` | `blockHeight` (connected tip), `headerHeight`, `bestBlockHash` |
| `getBlock(hash)` | `hash`, `height`, `wire` (the block as relayed on the P2P network) |
| `getTransaction(hash)` | `hash`, `wire`, `location` = `mempool` or `confirmed{blockHeight,index}` |
| `submitTransaction(wire)` | `hash` of the transaction, once the mempool holds it |
| `getBlockTemplate()` | `nextBlock` (a `BlockTemplate`), `transactions` (each with its `wire`, `hash`, `depends`, `fee` and `sigchecks`) |
| `getBlockTemplateLight()` | `nextBlock`, `jobId`, `merkleBranch` |
| `submitBlock` (wire) | `hash` of the block, `verdict`, `reason` |
| `submitBlockLight(wire, jobId)` | `hash` of the block, `verdict`, `reason` |
| `createNewBlock()` | `NewBlock` (`nextBlock`, `merkleBranch`, and `MiningTemplate` capability) |

### MiningTemplate

`createNewBlock()` returns a `MiningTemplate` capability holding the template's
transaction list on the node instead of serializing it eagerly on creation:

| Call | Returns |
| --- | --- |
| `getTransactions()` | list of `TemplateTransaction` (same order and `max_payload_bytes` bound as `getBlockTemplate`) |
| `waitNext(options)` | `next` (a new `NewBlock`), or `timedOut` if `timeoutMs` elapsed first |
| `submitSolution(version, timestamp, nonce, coinbase)` | `hash` of the block, `verdict`, `reason` (reassembled from the template and submitted as `submitBlock` does) |

* **Hash byte order.** A hash is exactly 32 raw bytes in the node's internal
  order, i.e. the order inside serialized headers and transactions. That is the
  *reverse* of the hex that explorers and `getblockhash` print. A displayed hash
  must be hex-decoded and reversed (the example does this). No hex anywhere.
* **Errors are data.** Each result is `union { ok; error }` with a typed
  `ErrorCode`: `invalidArgument` (e.g. a hash that is not 32 bytes),
  `notFound`, `resourceExhausted` (overload or oversized result),
  `unavailable` (stopping, cancelled), `unauthenticated`, `internal`, and the
  four verdicts of `submitTransaction` below. Cap'n Proto
  exceptions (`DISCONNECTED`, ...) only report transport problems: a closed
  connection, a message above the size limit.
* `submitTransaction` takes exactly one transaction in its peer-to-peer wire
  serialization (raw bytes, not hex), validates it and admits it to the mempool
  through `block_chain::submit_transaction`, the entry of every transaction
  from outside the node; from there it is relayed and mined. It answers `ok`
  with the transaction's hash once the mempool holds it, also when it already
  did, so sending a transaction again is safe. Otherwise the error says why:

  | `ErrorCode` | The transaction |
  | --- | --- |
  | `invalidArgument` | is not one: the bytes do not decode, or something follows them |
  | `missingInputs` | spends an output this node does not know as unspent: it never existed, its transaction has not arrived, or it is already spent in a block |
  | `alreadyInChain` | is already in a block of the active chain |
  | `mempoolConflict` | spends an input that a different transaction in the mempool spends |
  | `rejected` | is invalid, or against this node's policy; `message` names the rule |

  `unavailable` (the node is stopping, or the call was cancelled),
  `resourceExhausted` and `internal` say nothing about the transaction. The
  decision is the one `sendrawtransaction` makes
  (`kth/node/rpc/tx_submission.hpp`), so the two cannot disagree. As there, a
  confirmed transaction is recognized through the UTXO set, which knows it
  only while one of its outputs is unspent; after that it is `missingInputs`.
  Dropping the call cancels a submission that is still waiting its turn; one
  that validation has already taken runs to its end, and the transaction may
  be admitted although nobody reads the answer.
* The four mining calls answer from the mining work every RPC backend shares
  (`kth/node/rpc/mining_work.hpp`), so they cannot disagree with their JSON-RPC
  counterparts. `getBlockTemplate` is `getblocktemplate` in template mode,
  without long polling: the template the chain's cache holds for the next
  block, with the default coinbase reserve, and its transactions in the order
  they go after the coinbase. `BlockTemplate` carries what the JSON object does
  except the fields that never change and `longpollid`; its `target` is the
  expanded `bits` in internal byte order, and `progress` is the block's
  progress under CHIP-2025-03, `none` from a node built without it. A template
  the node cannot give yet (it is behind its headers, its tip is stale, or a
  reorganization is under way) is `unavailable`.

  `getBlockTemplateLight` is the same template without its transactions, which
  the node keeps under `jobId` (the most recent `rpc.gbt_cache_size` jobs, each
  for `rpc.gbt_store_time` seconds); `merkleBranch` is what the coinbase's hash
  is folded with to reach the block's merkle root. `submitBlockLight` takes the
  solved header and the coinbase, serialized as a block that holds only its
  coinbase, adds the job's transactions after the coinbase and judges the block
  as `submitBlock` does; a job the node does not have is `notFound`.

  `submitBlock` takes exactly one block in its wire serialization, its coinbase
  first, and admits it through `block_chain::submit_block`. A judged block is
  answered `ok`, also when it is refused, as BIP22 answers it with a result:

  | `verdict` | `reason` | The block |
  | --- | --- | --- |
  | `accepted` | empty | was valid and new, and the node took it |
  | `duplicate` | `duplicate` | was already known and valid |
  | `duplicateInvalid` | `duplicate-invalid` | was already known and invalid |
  | `duplicateInconclusive` | `duplicate-inconclusive` | was already known and not judged |
  | `inconclusive` | `inconclusive` | was kept without a verdict: it does not extend the most-work chain |
  | `rejected` | BIP22's reason (`high-hash`, `bad-txnmrklroot`, ..., `rejected`) | was refused |

  Bytes that are not one block whose first transaction is a coinbase are
  `invalidArgument`; `unavailable` (the node is stopping) and `internal` (it
  could not judge the block) say nothing about the block. The bytes are
  decoded on the owner strand, as a transaction's are.

  `createNewBlock()` and the `MiningTemplate` capability mirror Bitcoin Core's
  `Mining.createNewBlock` / `BlockTemplate` pattern and Libbitcoin's split
  subscribe + coinbase submission (`submitSolution` takes the solved header's
  `version`, `timestamp`, `nonce` and serialized `coinbase` transaction and folds
  the stored template transactions via `coinbase_merkle_root`).
  `waitNext(WaitNextOptions)` parks without polling on the node's `work_changes`
  doorbell using a separate waiter admission pool (`max_waiters`) so parked
  miners never starve `submitSolution()` or reads. A new tip wakes `waitNext`
  immediately regardless of `minMempoolWaitMs` or `feeThreshold`; once
  `minMempoolWaitMs` (default `60000` ms) has elapsed, a mempool change wakes
  `waitNext` when the newly selected template gains at least `feeThreshold`
  satoshis (`0` wakes on any mempool movement; `UInt64` max ignores mempool
  changes). While a block is being connected no template can be built, so
  `waitNext` keeps waiting for the ring that ends the connection instead of
  failing. Dropping all client references to a `MiningTemplate`, cancelling a
  call, or closing the connection releases the node-side template entry via the
  owner strand.
* `getBlock` serves only validated blocks of the active chain at or below the
  connected tip, from the flat-file block store (`fetch_blocks_raw`). The read is
  blocking disk I/O, so it runs on the chain's own worker pool while the owner
  strand is suspended awaiting it (the await owns the frame, so cancellation
  cannot free state under the running read). After the read the bytes' header
  hash must equal the requested hash and that height must still be on the active
  chain, otherwise `notFound`: a reorganization during the read cannot return a
  different block. A stopping chain gives `unavailable`. The chain's
  by-hash block/transaction fetches are currently stubs returning `not_found`
  (the LMDB stores were removed), so `getBlock` resolves hash -> height via the
  header index instead.
  The genesis block is in the flat-file store like any other block (the chain
  writes it at the first start that does not find it), so `getBlock(genesis)`
  answers it at height 0.
* `getTransaction` answers from the mempool today. It already calls
  `fetch_transaction` first, which reports `notFound` until a transaction index
  exists (issue #491), so confirmed lookups start working without an API change.
  `fetch_transaction` yields `(transaction, index, height)` (as the C API uses
  it); `to_transaction_data` maps that, with a unit test on a synthetic tuple.
  The real confirmed path itself is unexercised because the chain stub never
  returns a confirmed transaction.

## Limits

All bounded, none queue without limit (`capnp_rpc::limits`, defaults in parentheses):

| Limit | Behavior when exceeded |
| --- | --- |
| logged-in connections (16) | the login is answered `resourceExhausted` and the connection closed |
| connections not logged in yet (4) | the new connection is closed; logged-in clients are never kept out by them |
| calls in flight, total (16) and per connection (4) | the call is answered `resourceExhausted` at once, nothing is queued |
| parked `waitNext` waiters, total (16) and per connection (2) | `waitNext` is answered `resourceExhausted` without affecting `max_in_flight` |
| held `MiningTemplate` capabilities, total (32) and per connection (8) | `createNewBlock` / `waitNext` is answered `resourceExhausted` until an existing capability is dropped |
| block bodies being read (2) | the `getBlock` is answered `resourceExhausted`; other calls go on |
| answers written and not yet read by their clients, total (96 MiB) | further calls are answered `resourceExhausted` until clients read |
| incoming message (32 MiB + 16 KiB, 256 MB + 16 KiB on scalenet) | the connection is closed (Cap'n Proto's own traversal limit) |
| block, transaction or full template payload (48 MiB) | `resourceExhausted`; clients must accept at least this size (`ReaderOptions`) |
| login (10 s, 3 failures) | the connection is closed |

The incoming message limit is the largest message a peer may send the node
(`get_max_payload_size`: 32 MiB, 256 MB on scalenet), and so the largest block
one can relay, plus 16 KiB for the call around it, so that any block a peer
could relay can be submitted with `submitBlock`. The node sets it from its
network; `limits` defaults to the 32 MiB one. Cap'n Proto fixes it per
connection when the connection is accepted, so it also applies before login:
the four connections not logged in yet can make the node buffer up to that
much each. While its call runs, a submitted transaction or block is held as the
received message, as the copy handed to the owner strand and as the decoded
one, for at most 16 calls in flight. The payload of a full template is the sum
of its transactions' serializations.

Memory for answers is bounded by those limits together: at most two block bodies
are read at once (each held twice while its answer is built, as the read and as
the outgoing message), and once answers waiting for slow clients pass the queued
bound nothing more is answered until they drain. Block bodies are read on the
chain's priority pool, which validation shares; the read bound keeps RPC from
taking it over. `fetch_blocks_raw` reads a whole block before the payload limit
is checked, so a block larger than the limit is allocated transiently and then
refused. No performance claims are made; none were measured.

## Architecture and why it is safe

Cap'n Proto's RPC is built on KJ, whose promises, capabilities and streams belong
to the thread that runs their event loop. The node's state belongs to asio
strands. The two runtimes are not mixed:

```
 client ─TCP─▶ KJ thread (owned std::thread)        asio owner strand (node executor)
               accept, capnp RPC, login,            table of running operations,
               admission, message limits            the only caller of `reader`
                  │  request_msg / cancel_msg           ▲
                  └──────── bounded concurrent_channel ─┘   (try_send, never waits)
                  ▲  reply (plain value)
                  └── kj CrossThreadPromiseFulfiller, one per call (fulfill() is thread-safe)
```

What crosses the seam, and nothing else (`bridge.hpp`):

* the bounded mailbox, KJ thread → strand, `try_send` only;
* one cross-thread fulfiller per call, strand → KJ thread;
* a `std::stop_source`: `stop()` requests it from any thread, and the KJ thread's
  `stop_callback` fulfills its loop's stop promise;
* the KJ thread's exit, posted to the strand (a post cannot fail, so the owner
  learns of it even with a full mailbox);
* `in_flight`, the one shared count: a slot is taken on the KJ thread, where
  admission is decided before anything is sent, and given back on the strand
  when the operation it covers has ended; a message round trip either way would
  let admission run ahead of the work it bounds.

* **KJ thread** (`kj_service.cpp`): never touches chain state or any asio object
  except `try_send` on the mailbox. It validates hashes, enforces connection,
  login, queued-answer and in-flight limits, and turns a call into a
  `request_msg` carrying a cross-thread fulfiller (and, for a submission, a
  copy of the bytes, made once the call is admitted). A connection's repeated
  logins hand out the same `Chain` capability. The call's server-side promise waits on that, so the
  KJ loop never blocks.
* **Owner strand** (`server.cpp`): the only place that calls the typed `reader`
  (which in production calls `block_chain`, reading only its published chain
  view, header index and `fetch_*` queries, which are safe from any thread, and
  submitting through `submit_transaction`, which takes its own turn in the
  chain's admission). A submission is decoded here, not on the KJ thread.
  It bounds the block bodies read at once. Each operation is a coroutine with
  its own cancellation signal, tracked in a table. Requests are admitted by the
  KJ thread before they are sent, so the table and the mailbox are bounded.
* **Cancellation** is routed to each operation's owner: when a call's promise is
  dropped (client cancel, connection close, transport shutdown) a guard posts a
  `cancel_msg`; the owner emits that operation's cancellation signal. An
  operation cancelled before it starts never calls the reader. What a handler
  cannot interrupt finishes and its result is discarded; its admission slot is
  held until then, so overload accounting stays honest.
* **Shutdown**: `stop()` (valid before `run()`; then `run()` starts nothing)
  makes the owner cancel every operation and requests the stop source, which
  ends the KJ loop. The KJ thread destroys all connections (clients see
  `DISCONNECTED`), posts its exit to the strand and returns. The owner keeps draining the
  mailbox until every operation has finished and the KJ thread has exited, then
  joins it; that join waits only for thread teardown. Nothing is detached. The
  destructor also stops and joins, so abandoning `run()` cannot leave a thread.
* P2P executor threads are never blocked: the owner strand only awaits; the KJ
  thread has its own loop and does not poll or wait on node executors.
* Requests and results cross the boundary as plain values (`data_chunk`, hashes), moved, never
  shared. Cap'n Proto messages are built on the KJ thread only.

Cost of the design: one extra thread, one extra copy of each payload into the
capnp message, and a documented foreign runtime (KJ) in the process. A KJ/asio
adapter would avoid the thread but make KJ objects share the node executor's
threads, which KJ does not support.

## Example

`src/node/examples/capnp_chain_client.cpp` (target `kth_capnp_chain_client`,
built with the node tests):

```
kth_capnp_chain_client 8332 alice secret chain-info
kth_capnp_chain_client 8332 alice secret block <displayed-hex-hash>
```

## Tests

`src/node/test/capnp_rpc.cpp` runs generated clients against the real server over
loopback: typed success, malformed hashes, handler failures and missing objects,
payload limit, login/lockout/timeouts, request-size limit, bounded admission
(total, per connection, connections), cancellation by dropped call and by closed
connection, stop-before-run, shutdown with running work, non-loopback refusal,
and the real `chain_reader` over a genesis chain. `submitTransaction` is covered
at both levels: with injected handlers (the bytes reach the handler unchanged,
every error code, the largest transaction against the request limit, admission
and cancellation), and with the real `chain_reader` over a regtest chain with a
matured coinbase (admitted, sent twice, undecodable, missing inputs, mempool
conflict, rejected, already in a block). The mining calls are covered with
injected handlers (every field of both templates, the bytes and the job reaching
the handler unchanged, every verdict, the errors, and a full template against
the payload limit at the limit and one byte below it), and, in
`src/node/test/local_block_admission.cpp`, with the real `chain_reader` over a
running regtest node (the blocks and answers of the `submitblock` case there,
and templates the node gives mined and submitted, whole and light). Handlers
are injected through the `capnp_rpc::reader` interface.
