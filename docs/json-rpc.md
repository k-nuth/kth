# JSON-RPC interface

Knuth exposes an optional JSON-RPC-over-HTTP interface, compatible in shape with
the Bitcoin Cash Node / Bitcoin Core RPC that mining and wallet tooling expects.

The JSON-RPC server and the C-API are two frontends over the same C++ core
(`kth::blockchain::block_chain`). **Every JSON-RPC method has a C-API
counterpart**; the [equivalence table](#method-equivalences) below is the source
of truth for that mapping.

## Building

The build selects exactly one RPC backend. JSON-RPC is compiled by default;
the listener remains **off at runtime by default**.

| Backend | Conan option | CMake option | Status |
| --- | --- | --- | --- |
| JSON-RPC | `-o '&:rpc=jsonrpc'` | `-DKTH_RPC_BACKEND=jsonrpc` | Implemented; default |
| None | `-o '&:rpc=none'` | `-DKTH_RPC_BACKEND=none` | No RPC listener or llhttp dependency |
| gRPC + Protobuf | `-o '&:rpc=grpc'` | `-DKTH_RPC_BACKEND=grpc` | Implemented; typed read-only API, see [grpc.md](grpc.md) |
| Cap'n Proto RPC | `-o '&:rpc=capnproto'` | `-DKTH_RPC_BACKEND=capnproto` | Implemented; typed read-only API, see [capnproto-rpc.md](capnproto-rpc.md) |

One backend per binary: selecting another one leaves JSON-RPC out, with every
method only it offers (mining, `sendrawtransaction`, `help`, ...).

The former Conan values `rpc=True` and `rpc=False` must be migrated to
`rpc=jsonrpc` and `rpc=none`. A CMake configuration without the Conan toolchain
and without `KTH_RPC_BACKEND` follows the legacy `KTH_WITH_RPC`: `ON` selects
`jsonrpc`; `OFF` or unset selects `none`, as before. A later `-DKTH_WITH_RPC=...`
that contradicts the selected backend fails the configuration instead of being
ignored. Emscripten forces `none`, whatever was asked.

`KTH_WITH_RPC` remains the derived C++ feature macro for the JSON-RPC backend;
the gRPC backend has its own `KTH_WITH_GRPC` and the Cap'n Proto one its own
`KTH_WITH_CAPNPROTO_RPC`, so no two share a guard. Neither falls back to
JSON-RPC: each reuses `rpc.enabled/bind/port/user/password` with its own
transport and serves no JSON.

The transport uses [llhttp](https://github.com/nodejs/llhttp) (the Node.js HTTP
parser, sans-io) fed by the node's existing standalone-asio coroutine loop, plus
[simdjson](https://github.com/simdjson/simdjson) for both request parsing and
response serialization. `llhttp` is only pulled in when `rpc=jsonrpc` is selected.

## Running

The server is also **off at runtime by default**. Enable it in the config file:

```ini
rpc.enabled  = true
rpc.bind     = 127.0.0.1   # localhost only by default
rpc.port     = 8332
rpc.user     = myuser      # HTTP Basic-Auth; empty => .cookie file
rpc.password = mypass
```

Starting a build without RPC support but with `rpc.enabled = true` logs a warning
and continues without the server. The warning identifies `rpc=jsonrpc` as the
required build selection.

### Authentication

HTTP Basic-Auth, bitcoind-style:

- If `rpc.user` / `rpc.password` are set, clients authenticate with those.
- Otherwise the server generates a random token and writes `__cookie__:<token>`
  to a `.cookie` file; clients read it (e.g. `curl --user $(cat .cookie)`).

Unauthenticated requests get `401 Unauthorized`. Only `POST` is accepted.

### Example

```bash
curl --user myuser:mypass -H 'content-type: application/json' \
     -d '{"jsonrpc":"2.0","id":1,"method":"getblockcount","params":[]}' \
     http://127.0.0.1:8332/
# => {"result":0,"error":null,"id":1}
```

Responses use the Bitcoin envelope `{"result":..., "error":..., "id":...}`. Error
codes follow Bitcoin Core (`-32700` parse error, `-32601` method not found, ...).

### Batches

A body that is a JSON array of request objects is a batch. Every member runs, in
order, and the reply is an array of their responses in the same order, each the
one the member would get on its own: an error stays in its member's response,
with its `id`, and the members after it still run. Clients such as Rostrum send
batches and match the responses to their requests by `id`. A member without a
string `method` gets `-32600` with its own `id`, as a single request does, and a
member that is not an object gets `-32600` `Invalid Request object` with a null
`id`. An empty array gets an empty array, and a body that is not valid JSON
gets a single `-32700` error, as a single request does.

```bash
curl --user myuser:mypass -H 'content-type: application/json' \
     -d '[{"id":1,"method":"getblockcount"},{"id":2,"method":"nosuchmethod"}]' \
     http://127.0.0.1:8332/
# => [{"result":0,"error":null,"id":1},{"result":null,"error":{"code":-32601,"message":"Method not found"},"id":2}]
```

## Method equivalences

Each row maps a JSON-RPC method to its C-API function and the underlying C++
`block_chain` method. New methods must be added here together with their C-API
counterpart.

| JSON-RPC method | C-API function | C++ (`block_chain`) |
|---|---|---|
| `getblockcount` | `kth_chain_sync_last_height` | `fetch_last_height().block` |
| `getbestblockhash` | `kth_chain_sync_block_hash` | `chain_view().tip_hash` |
| `getblockhash` (connected blocks only: a stored header past the connected tip is out of range) | `kth_chain_sync_block_hash` | `chain_view()` + `headers()` (the connected tip's ancestor) |
| `getdifficulty` | `kth_chain_sync_mining_info` | `fetch_mining_info().difficulty` |
| `getblockchaininfo` | `kth_chain_sync_mining_info` + `kth_chain_sync_block_hash` | `chain_view()` + `synchronization(view, header_tip)` + `headers()` + `prune_keep_blocks()` |
| `getnetworkhashps` | `kth_chain_sync_block_header_by_height` | `chain_view()` + `headers()` (chain work, timestamps) |
| `getchaintips` | — (the C-API does not expose the header index) | `chain_view()` + `headers()` |
| `getnetworkinfo` | `kth_network_settings` + `kth_blockchain_settings.byte_fee_satoshis` | `p2p_node::network_settings()` + `connection_count()` + `stopped()` |
| `uptime` | — (it describes this server's process) | — (`full_node`'s start, on the steady clock) |
| `getrawtransaction` | `kth_chain_sync_transaction` (+ `kth_chain_sync_block_by_hash`) | `fetch_transaction(hash)` (mempool), or `fetch_block(blockhash)` |
| `getblock` | `kth_chain_sync_block_by_hash` | `fetch_block(hash)` (flat-file block store) |
| `getblockheader` (a hash, or as a number the height of a connected block as `getblockhash` names it: a negative height or one past the connected tip is `-8`, and a hash the node does not have `-5`; `verbose=false`: raw 80-byte header hex; verbose: `confirmations`, -1 off the connected chain) | `kth_chain_sync_block_header_by_hash` | `fetch_block_header(hash)` + `chain_view()` (+ `headers()` for a height) |
| `sendrawtransaction` | `kth_chain_sync_organize_transaction` | `submit_transaction(tx)` |
| `testmempoolaccept` | — (`kth_chain_transaction_validate` does not apply the pool's first-seen rule) | `test_accept(tx)` |
| `validateaddress` | `kth_wallet_payment_address_parse_from` | `wallet::payment_address::parse_from(address, network)` |
| `getindexinfo` (always `{}`, with or without `index_name`) | — (there is no index to describe) | — |
| `decoderawtransaction` | `kth_chain_transaction_construct_from_data` | `transaction::from_data()` |
| `gettxout` | — (no C-API UTXO reader yet) | `get_utxo()` + `utxo_resolve()` + `mempool_ref().spender()` / `resolve()` |
| `getrawmempool` | `kth_chain_get_mempool_txids` | `get_mempool_txids()` |

| `getrawmempool` (`verbose=true`: entries keyed by txid) | `kth_chain_get_mempool_txids` (+ `kth_chain_get_mempool_entry`) | `get_mempool_txids()` (+ `get_mempool_entry()`) |
| `getmempoolinfo` | `kth_chain_get_mempool_info` (+ `kth_blockchain_settings.byte_fee_satoshis`) | `get_mempool_info()` + `mempool_minimum_fee()` + `chain_settings().byte_fee_satoshis` |
| `estimatefee` | `kth_blockchain_settings.byte_fee_satoshis` | `chain_settings().byte_fee_satoshis` |
| `getmempoolentry` | `kth_chain_get_mempool_entry` | `get_mempool_entry()` (+ depends/spentby) |
| `getmempoolancestors` | `kth_chain_get_mempool_ancestors` | `get_mempool_ancestors()` |
| `getmempooldescendants` | `kth_chain_get_mempool_descendants` | `get_mempool_descendants()` |
| `getblocktemplate` | `kth_chain_sync_mining_template` / `kth_chain_async_mining_template` | `fetch_mining_template()` (long polling: `chain_view()`, `mempool_ref().generation()`, `tip_changes()`, `mempool_ref().changes()`) |
| `getblocktemplate` (`"mode":"proposal"`, BIP23) | — (no C-API counterpart yet) | `test_block_proposal(block)` |
| `getblocktemplatelight` | `kth_chain_sync_mining_template` / `kth_chain_async_mining_template` | `fetch_mining_template()` |
| `getmininginfo` | `kth_chain_sync_mining_info` / `kth_chain_async_mining_info` | `fetch_mining_info()` |
| `submitblock` | `kth_chain_sync_submit_block` / `kth_chain_async_submit_block` | `submit_block(block)` |
| `submitblocklight` | `kth_chain_sync_submit_block` / `kth_chain_async_submit_block` | `submit_block(block)` |
| `help` | — (describes this server) | `dispatcher::methods()` |

Each async chain reader is exposed in both a blocking (`kth_chain_sync_*`) and a
callback (`kth_chain_async_*`) flavor.

_More methods land per phase: mining, mempool
(`getrawmempool`, `getmempoolentry`, ...), and blockchain/raw-tx (`getblock`,
`getrawtransaction`, `sendrawtransaction`, ...)._

## help

`help` returns the methods this server answers, one per line. `help "<method>"`
returns the method's name, or `help: unknown command: <method>` for a name it
does not answer; there is no per-method help text yet. Method names and JSON
help results are prepared during registration. Custom methods must be
registered before the built-ins, which install `help` last. An omitted parameter
or an empty string lists all methods. Parameters must be an array containing
at most one string; other types or extra arguments return invalid params.

## getindexinfo

`getindexinfo ["index_name"]` always returns `{}`, with or without a name: the
node keeps no transaction, coin statistics or block filter index (compact
filters are built from the block when asked for), so there is no index whose
`synced` and `best_block_height` to report. The name must be a string or null;
other types and extra arguments are rejected with `-32602`.

## estimatefee

`estimatefee` returns the fee per kB, in BCH, that the size part of the node's
transaction price asks for: `node.byte_fee_satoshis` per byte, rounded to whole
satoshis per kB (`0.00001` with the default `1`, BCHN's relay floor). An operator
who sets `node.sigop_fee_satoshis` (0 by default) adds a price per signature
operation, which a per-kB rate cannot carry, so a transaction pays that on top. The node has no fee estimator: the
target-blocks argument older clients send is accepted and does not change the
answer.

## decoderawtransaction

`decoderawtransaction "<hex>"` decodes a serialized transaction without looking
anything up: `txid`, `hash`, `version`, `size`, `locktime`, `vin` (for a coinbase
just `coinbase` and `sequence`) and `vout`. Each output has `value` in BCH, `n`,
`scriptPubKey` (`asm`, `hex`, `type`: `pubkeyhash`, `scripthash`, `pubkey`,
`multisig`, `nulldata` or `nonstandard`, and for a spendable kind `reqSigs` and
`addresses` as cashaddr under the node's network prefix) and, when it carries
CashTokens, `tokenData` (`category`, `amount` as a string, and `nft` with
`capability` and `commitment`). `scriptPubKey.hex` leaves out the token prefix.
`asm` is kth's own script notation, under the node's current script rules.

## getnetworkhashps

`getnetworkhashps [nblocks=120] [height=-1]` returns the hashes per second the
network did over the `nblocks` blocks ending at `height` on the connected chain:
the chain work those blocks add, divided by the time between the earliest and
the latest timestamp among them and the block before them. `nblocks` must be a positive 32-bit integer and the window stops at the genesis
block; a
`height` of -1, or past the connected tip, means the connected tip. It is `0`
when those timestamps span no time, or when the selected block is genesis.
Parameters must be an array with at most two integers (or null for defaults);
values outside the signed 32-bit range are rejected.

## getblockchaininfo

Returns `chain` (`main`, `test`, `test4`, `scale`, `chip` or `regtest`), `blocks`
(connected tip height), `headers`, `bestblockhash`,
`difficulty` (of the next required work), `mediantime` (median time past of the
connected tip), `verificationprogress`, `initialblockdownload`, `chainwork`,
`size_on_disk` and `warnings`. The tip fields come from one published chain
view, so they always describe the same tip.

- `verificationprogress` is the connected tip's share of the header chain by
  height, `1.0` once they meet.
- `initialblockdownload` is `true` until the node is synchronized: its connected
  tip has reached the header tip, and that tip is within
  `chain.notify_limit_hours` of now. These are the two conditions
  `getmininginfo` reports as `caughtup` and `fresh`.
- `chainwork` is the connected tip's cumulative work, as 64 hex digits. It is
  left out while the header index cannot name the tip.
- `size_on_disk` is the size of the block and undo files as they are on disk,
  including the space each file has preallocated for the blocks to come (block
  files grow in 128 MiB chunks). Only `blk`/`rev` files with numbered `.dat`
  names count, symlinked ones included. A file that cannot be read is skipped;
  it never turns the whole call into an error.
- `pruned` is `true` on a node that removes old block files
  (`db.prune_keep_blocks` is not zero) and `false` on one that keeps every
  block. A pruning node also reports `pruneheight`, the lowest height from which
  it holds every block up to the connected tip. It keeps a number of blocks, not
  a size on disk, so `automatic_pruning` and `prune_target_size` are not
  reported.

## getchaintips

`getchaintips` returns every chain tip the header index knows, highest first,
each with `height`, `hash`, `branchlen` (blocks from the connected chain to the
tip) and `status`: `active` for the connected tip, `valid-headers` for a branch
whose blocks the node all holds, and `headers-only` for one it does not. The
header index does not record whether a block failed validation, so `invalid`
and `valid-fork` are not reported.

## gettxout

`gettxout "<txid>" <n> [include_mempool=true]` returns the output if it is
unspent and `null` otherwise: `bestblock` (the connected tip it was read
against), `confirmations`, `value` in BCH, `scriptPubKey` and `tokenData` as
`decoderawtransaction` shows them, and `coinbase`. With `include_mempool`, an
output that a mempool transaction spends is `null`, and an output of a mempool
transaction is returned with `0` confirmations.

## testmempoolaccept

`testmempoolaccept ["<hex>"] [allowhighfees]` answers whether the mempool would
admit the transaction, without admitting it: it runs the checks
`sendrawtransaction` runs, through the same admission path, and the transaction
is neither pooled nor announced. The array holds exactly one transaction; any
other count is a `-8` error, and hex that does not decode to one transaction is
a `-22` error. `allowhighfees` is accepted and changes nothing, since the node
sets no maximum fee.

The answer is a one-element array with `txid` and `allowed`. An allowed
transaction also has `size`, `vsize` and `fees` (`base` and `effective-feerate`
per kB of `vsize`, in BCH). `vsize` is the size the mempool's fee rates are per:
the serialized size, or 50 bytes per signature check if that is more. A refused
one has `reject-reason`: `missing-inputs` when a prevout is neither unspent in
the chain nor an output of a pooled transaction, `18: txn-already-in-mempool`
and `18: txn-mempool-conflict` (BIP61 code 18, duplicate) when the pool already
holds it or already holds a spend of one of its prevouts, each with the node's
own message as `reject-details`, and otherwise the node's own reason.

The answer is for the pool as it was when the test ran, and a pool changes: a
transaction it allows can still be refused when it is submitted later.

## Mining: getblocktemplate

`getblocktemplate [template_request]` returns the next-block template with its
transactions in full, as BIP22 describes, for pools that build the coinbase and
submit the whole block: `capabilities`, `version`, `previousblockhash`,
`transactions` (each with `data`, `txid`, `hash`, `depends` when it spends an
earlier template transaction, and `fee` and `sigops`, the transaction's
sigchecks, from the captured selection), `coinbaseaux`, `coinbasevalue`,
`longpollid`, `target`, `mintime`, `mutable`, `noncerange`, `sigoplimit` (the
block's sigchecks limit), `sizelimit`, `curtime`, `bits` and `height`. It is the
same template `getblocktemplatelight` serves, so the two agree on the selection.
`capabilities` is `["proposal"]`: the node takes a block back in proposal mode
(below). Fees and sigchecks are captured with the selected transactions and
remain unchanged when a cached template is served after mempool changes.
`mode` is `"template"` (the default) or `"proposal"`; any other mode is a
`-32602` error.

### Proposal mode (BIP23)

`getblocktemplate [{"mode":"proposal","data":"<block hex>"}]` asks what the
node would make of a whole block if it were submitted now, without storing or
connecting it. Pools use it to check a block a miner built from its own
template, as in Stratum V2 Job Declaration. The block is judged as the next
block on the connected tip with every check `submitblock` applies except proof
of work: its header as header validation judges every header (bits as the next
work required, including a test network's minimum-difficulty rule for a block
stamped more than two of its intervals after its parent; checkpoints; the
version; a timestamp after the median time past and at most two hours ahead),
its merkle root, and its body against the UTXO set as of the tip (block size
against the adaptive limit, the coinbase's height and value, finality,
canonical order, every transaction's inputs, scripts, SigChecks and
CashTokens, and double spends within the block). The UTXO set is only read,
and nothing about the block is kept: proposed again, it is judged again.

The answer is BIP22's:

- `null`: valid as the next block, proof of work aside.
- `"duplicate"`, `"duplicate-invalid"` or `"duplicate-inconclusive"`: the node
  holds the block already, connected on the active chain, refused, or with no
  verdict (a header without its body, a side branch). It is not judged again.
- `"inconclusive-not-best-prevblk"`: the block is built on another block than
  the connected tip, so it is not judged. A block whose tip moved while it was
  judged, twice, gets the same answer: the verdict would describe no state.
- Otherwise the reason it is refused, as `submitblock` gives it: for example
  `"bad-cb-amount"`, `"bad-txnmrklroot"`, `"bad-diffbits"`, `"bad-cb-height"`,
  `"time-too-old"`, `"time-too-new"`, `"bad-version(0x00000001)"`, `"tx-ordering"`,
  `"bad-txns-inputs-missingorspent"` or `"bad-txns-premature-spend-of-coinbase"`.
  An input script that fails, or a SigChecks limit exceeded, is
  `"blk-bad-inputs"`, whatever the script error. A rule with no specific
  reason is `"rejected"`.

`data` must be a string (`-3`, "Missing data String key for proposal"). Data
that is not hex, does not decode as a block, or has bytes after the block is
`-22`, "Block decode failed". The rest of the request is not read: a proposal
does not long-poll. A node that is stopping answers `-28`, and one whose store
did not answer `-25`. The block is judged on the chain's thread pool, and a
block connected meanwhile does not wait for it.

### Long polling

`longpollid` names what the template was built on: the tip, and the mempool's
change counter when its transactions were selected. A request that sends it
back in its `template_request`, `[{"longpollid":"<id>"}]`, long-polls as BIP22
describes:

- If the tip has moved on, or the id is not one this node gave out, it is
  answered at once.
- Otherwise it is held. A new tip answers it as soon as the block is connected.
  A mempool change answers it only once it has been held for 60 seconds, since
  transactions arrive all the time: then at once if the mempool has changed
  since the template, or else at its next change.
- If the client closes the connection, or the node shuts down, the hold ends
  at once. A client that only closed its sending side still gets its template.

The answer is a fresh template with its own `longpollid`. Pools that wait for
new work this way, instead of asking for a template every few seconds, need it
to learn of a new block the moment it connects. Requests on other connections
are answered while one is held; requests pipelined behind it on the same
connection wait for it. `longpollid` must be a string; any other value is a
`-32602` error. `getblocktemplatelight` does not long-poll and has no
`longpollid`.

## getnetworkinfo

`getnetworkinfo` returns `version`, `subversion` (the user agent the node sends
its peers), `protocolversion`, `localservices` (16 hex digits) with
`localservicesnames`, `localrelay`, `networkactive`, `connections`, `relayfee`
and `warnings`. `version` is `kth::version` as one number:
`major * 1000000 + minor * 10000 + patch * 100`, so 1.5.2 is 1050200.
`networkactive` is false while the P2P node is not running. `relayfee` is the
size part of the node's transaction price, `node.byte_fee_satoshis` per byte, in
BCH per kB; a `node.sigop_fee_satoshis` set by the operator is charged on top
per signature operation. The method takes no arguments: anything other than omitted params or
an empty array is a `-32602` error.

## uptime

`uptime` returns the whole seconds since the node started, counted from when
`full_node` was built, before the database is opened and the network comes up.
It reads the steady clock, so changing the system clock does not change the
answer. The method takes no arguments: anything other than omitted params or an
empty array is a `-32602` error.

## getmempoolinfo

`getmempoolinfo` returns the mempool's `size`, `bytes` and `total_fee`
(satoshis), and in BCH per kB `mempoolminfee`, the lowest fee rate the mempool
accepts now, and `minrelaytxfee`, the relay floor. The floor is the size part
of the node's transaction price, `node.byte_fee_satoshis` per byte, rounded to
whole satoshis per kB (`0.00001` with the default `1`). The mempool asks more
only once it has been full: the rate it last evicted plus the increment,
decaying as blocks come. `mempoolminfee` is never below the floor. Electrum
servers such as Rostrum answer `blockchain.estimatefee` with it. `loaded`,
`usage`, `maxmempool`, `permitbaremultisig` and `maxdatacarriersize` are not
reported.

## Blocks and transactions

Both methods take their arguments as BCHN does.

`getblock "<hash>" [verbosity=1] [patterns=false]` reads the block from the flat-file block
store, through the header index; a side-branch block the node holds is returned
too. Verbosity `0` (or `false`) returns it as hex. `1` (or `true`) returns `hash`,
`confirmations` (-1 off the connected chain), `confirmations_ticks`, `size`,
`height`, `ticks`, `target_time`, `next_target_time`, `version`, `versionHex`,
`merkleroot`, `tx` (txids), `time`, `mediantime`, `nonce`, `bits`, `difficulty`,
`chainwork`, `nTx`, `previousblockhash` and `nextblockhash`. `2` lists each
transaction with its `decoderawtransaction` fields and `hex`. With `patterns`
true, each `scriptSig` and `scriptPubKey` there also has a `byteCodePattern`
object: the script with each run of data pushes replaced by its count
(`pattern`, `patternAsm`), the SHA-256 of that pattern (`fingerprint`), the
pushed data in order (`data`), and `error` for a script that ends in the middle
of a push. `fee` per transaction and `ablastate` are not reported.

`getrawtransaction "<txid>" [verbose=false] ["<blockhash>"]` answers for a
mempool transaction. Confirmed transactions are not indexed by txid (#491), so
for one of those pass the block hash as the third parameter:
`getrawtransaction "<txid>" false "<blockhash>"`. KTH currently has neither a
confirmed transaction index nor BCHN's slow UTXO-based lookup; confirmed reads
therefore require the block hash. An empty block hash is treated as omitted.
With `verbose` true (or 1) it returns the `decoderawtransaction` fields
with `hex`, and for a transaction read from a block also `blockhash`,
`confirmations`, `confirmations_ticks`, `time`, `blocktime` and
`in_active_chain`. For a block off the connected chain both confirmation fields
are 0, the times are left out and `in_active_chain` is false. A mempool
transaction omits both confirmation fields. Verbosity 2 (fees and prevouts) is
not implemented and is rejected, as is any higher value.

Tick depth includes the containing block's own target interval and follows the
selected branch schedule across activation. These fields measure scheduled
time, not elapsed wall-clock time.

A block or transaction the node does not have is error `-5`. `fetch_block` reads
the block through its header-index record on the chain's pool, so the RPC
executor is not held by disk I/O. The stored record must parse to the end, hash
to the requested block and match its merkle root; a damaged or unreadable
stored record is an internal error, including through `getrawtransaction` with
an explicit block hash. Wrong argument types, an out-of-range verbosity and
extra arguments are rejected with `-32602`.

## Mining: getblocktemplatelight

Returns the next-block template **without** the transaction list. The selected
transactions are cached server-side under `job_id`; a later `submitblocklight`
(pending) reconstructs the full block from the miner's solved header + coinbase
alone, so transactions never travel over the wire.

Response fields: `version`, `previousblockhash`, `height`, `coinbasevalue`
(subsidy + selected fees), `target`, `bits`, `mintime` (MTP + 1), `curtime`,
`sizelimit`, `sigchecklimit`, `noncerange`, `mutable`, `job_id`, and `merkle`.

`merkle` is the coinbase's merkle branch: the hashes, in display order like
`previousblockhash`, that the miner folds its coinbase txid with, one after the
other (`root = sha256d(root || hash)`, each hash in internal byte order), to get
the block's merkle root. It is empty when the template has no transactions.

Job cache config (mirrors bitcoind `-gbtcachesize` / `-gbtstoretime`):

```ini
rpc.gbt_cache_size = 10     # recent jobs kept
rpc.gbt_store_time = 3600   # seconds before a job expires
```

> The assembled template is cached in the core (`block_chain::fetch_mining_template`,
> shared by this RPC and the C-API): a new tip rebuilds immediately, while under
> mempool churn rebuilds are rate-limited to `chain.gbt_template_refresh_seconds`
> (default 5, bitcoind-style). `tools/rpc_bench.py` load-tests the miner-polling
> side; a faithful benchmark also simulates transactions and blocks arriving.

## Mining: getmininginfo

Returns a small mining snapshot: `blocks` (tip height), `difficulty` (of the next
required work, matching the template's `bits`), `pooledtx` (mempool size), `chain`
(the same short name as `getblockchaininfo`), and `warnings`. `networkhashps` is not reported yet — it needs a
historical hashrate estimate and is a follow-up.

## Mining: submitblock

`submitblock ["hexdata"]` submits a full serialized block: the header followed by
all transactions in wire format. An optional second argument (`"dummy"` or a
parameters object) is ignored. No template job or cached transactions are needed.
The node's admission owner submits it through the existing header, body and
contextual-validation pipeline. The call returns `null` only after connected
publication. A block that does not connect because its branch has insufficient
work, or whose validation verdict is not available, returns `"inconclusive"`.
Consensus failures return BCHN/BIP22 rejection reasons such as `"bad-cb-amount"`,
`"high-hash"`, `"bad-txnmrklroot"`, and `"time-too-old"`. Where admission supplies
only an aggregate error (for example, empty inputs or empty outputs share one
code), the RPC returns the BIP22 fallback `"rejected"`; it does not reconstruct
missing validation detail or expose KTH diagnostic text as a rejection reason.
A known valid block returns `"duplicate"`; a block
rejected by contextual validation returns `"duplicate-invalid"`, including after
a restart. A duplicate without a completed validation verdict returns
`"duplicate-inconclusive"`.

Missing or invalid parameters and more than two arguments produce `-32602`.
Bad hex, undecodable blocks, trailing bytes, and a missing first coinbase produce
`-22`. An unavailable admission pipeline returns `-28`; operational failures
return `-25` rather than being presented as consensus rejections.

## Mining: submitblocklight

After reconstruction, submission uses the same admission path and BIP22 response
mapping as `submitblock`, including `inconclusive`, all three duplicate outcomes,
and operational RPC errors.

`submitblocklight ["hexdata", "job_id"]` closes the light-template loop. `hexdata`
is the solved block carrying just the header and the coinbase; the node looks up
`job_id`, splices the cached selection after the coinbase, and submits the
reconstructed block to the chain. Returns the Bitcoin `submitblock` result: `null`
when accepted, otherwise a reject-reason string (e.g. `"duplicate block"`,
`"high-hash"`). Malformed input (missing args, bad hex, undecodable block, unknown
or expired `job_id`) is a JSON-RPC `-32602` error instead.
