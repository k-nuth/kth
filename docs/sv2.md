# Stratum V2

Knuth can serve block templates to Stratum V2 clients (a Job Declarator or a
pool) over the Template Distribution Protocol. It can also serve solo miners
over the Mining Protocol on the same listener. Neither needs a build with
JSON-RPC.

Stratum V2 is an [optional feature](optional-features.md): it needs a build
with the Conan option `sv2`, off by default.

```
conan install . -o sv2=True ...
```

A build without it refuses to start with `sv2.enabled = true` or
`sv2.noise = true`.

## Running

In a build with the option the provider is still off by default. Enable it in
the config file:

```ini
sv2.enabled = true
sv2.bind    = 127.0.0.1   # localhost only by default
sv2.port    = 8442
```

The same settings are `--sv2.enabled`, `--sv2.bind` and `--sv2.port` on the
command line.

By default the listener speaks plaintext SV2 frames, with no encryption and no
authentication, as it did before Noise was added. Keep a plaintext listener on
localhost or another trusted interface.

## Noise

With `sv2.noise = true` every connection completes the
`Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256` handshake (sv2-spec 4) before
`SetupConnection`, and both the six-byte frame header and every payload are
then encrypted and authenticated. Pools and Job Declarators that reach their
Template Provider over a network need it.

```ini
sv2.enabled = true
sv2.noise   = true
```

There is no plaintext fallback. The first 64 bytes a client sends are always
taken as its handshake key, so a plaintext client never gets an SV2 message:
one that sends fewer than 64 bytes gets no answer and is closed at the setup
deadline below, or when it closes its side; one that sends 64 bytes or more
gets the provider's 234-byte handshake answer, and is closed when the bytes
after them fail as an encrypted frame, or at the setup deadline.

Noise is off by default, so a node that served plaintext clients keeps serving
them after an upgrade. Turning it on is a step for the operator anyway: every
client has to be given the authority public key below. A build without the
option refuses `sv2.noise = true`, as it refuses `sv2.enabled = true`.

A connection has 30 seconds to complete the handshake, `SetupConnection` and its
first `CoinbaseOutputConstraints`. Noise does not authenticate the client, so a
client that completes the handshake and then stays silent is closed at the same
deadline as one that never sends its constraints. A Mining connection sends no
constraints: its setup is complete with `SetupConnection.Success`, and
[Mining Protocol](#mining-protocol) says how long it then has to open a channel.

### Keys

On the first start with Noise and no `sv2.certificate_file`, Knuth creates two
raw 32-byte secp256k1 secret keys with owner-only permissions (`0600`) in its
data directory (`db.directory`):

- `sv2_static_key`, the provider's static key;
- `sv2_authority_key`, the authority's key, which signs the provider's
  certificates.

They are kept with the chain, so a node started from another directory keeps
its identity. Other paths can be given with `sv2.static_key_file` and
`sv2.authority_key_file`; a relative path is taken from the data directory, and
its parent directory must exist. A key is written to a temporary file beside
it, `<key>.tmp.<process id>.<random>`, flushed to disk and only then given its
name, so a write that fails or is interrupted never leaves a short key behind.
A start that is killed before it removes the temporary file leaves it, with the
whole key in it; the next start removes it, unless the process that wrote it
still runs.

An existing key file must hold exactly one valid secret key, be a regular file,
belong to the node's user and have no group or other permissions. The file
itself must not be a symbolic link; the directories on its path may be. A file
that does not pass is refused and never replaced. Back up both keys: a new
authority key changes what every client has to pin.

Startup logs `Noise authority public key: <key>`. Give that key to the Job
Declarator or pool over a trusted channel and configure it as the client's
authority public key. It is the sv2-spec 4.7 encoding: Base58Check of `01 00`
followed by the 32-byte BIP340 x-only authority public key. SV2 clients that
take a URL carry the key in its path, for example:

```text
stratum2+tcp://your-node:8442/<authority-public-key>
```

`sv2.authority_public_key` may also be set beside the authority key file. The
node then never creates an authority key: the file must already hold the
secret key of that public key, and the node refuses to start without it or
with another key in it.

### Certificates

With the authority key on the node, Knuth signs a certificate for its static
key at start-up. Each certificate starts one hour before the node's clock, so a
client whose clock is a little behind still takes it, and ends
`sv2.certificate_validity_seconds` (default 2592000, 30 days) after it. The
first handshake once less than half of `sv2.certificate_validity_seconds` is
left before that end signs a new one, so every handshake shows a certificate
with at least half a lifetime ahead and a node that runs for months keeps
working.

### Certificates signed offline

To keep the authority key off the node, give it a certificate signed elsewhere
and the authority public key instead:

```ini
sv2.certificate_file     = provider.cert   # provider.cert in the data directory
sv2.authority_public_key = <authority-public-key>
```

A relative `sv2.certificate_file` is taken from the data directory, as the key
files are. Knuth then never opens or creates an authority key file. The
certificate file must be a regular file, and not a symbolic link itself, holding
exactly the 74 bytes of `SIGNATURE_NOISE_MESSAGE` (sv2-spec 4.5.2): the version
as a little-endian U16 (zero), `valid_from` and `not_valid_after` as U32, then a
64-byte BIP340 signature by the authority of the SHA-256 of the first ten bytes
followed by the provider's 32-byte x-only static public key. BIP340 is not the
Schnorr scheme of BCH transactions.

The steps:

1. Start the node with these settings. With no certificate there yet, or a file
   there that cannot be read as one, it creates the static key and stops with
   an error that gives its public key in hex: that is the key to sign.
2. Where the authority key is kept, sign that key with the same binary:

   ```text
   kth --sv2-sign-certificate <static public key> \
       --sv2.authority_key_file /secure/sv2_authority_key \
       --sv2.certificate_file /secure/provider.cert
   ```

   It reads the authority's secret key, writes the certificate and exits; it
   opens no database. The certificate is valid from an hour before that
   machine's clock for `sv2.certificate_validity_seconds`. It never replaces an
   existing file, and relative paths are taken from `db.directory` as on the
   node.
3. Copy the certificate to `sv2.certificate_file` on the node and start it.

Once a certificate is there, a missing static key file is not created again,
since a new key could not match it. On every start the signature, the version,
the validity window and the static key are checked before the chain starts,
and the log gives the static public key and the end of the certificate. Each
handshake then checks only the validity window. Once less than half of the
window is left, or at start-up when it already is, the log warns and names the
static key to sign again. When the certificate ends while the node runs, every
handshake is refused, and the log says so once; put a renewed one in place and
restart before then.

### Start-up checks

With `sv2.enabled` and `sv2.noise`, the node does not start when its keys or
its certificate cannot be used. What needs no file is refused when the
configuration is read, before anything starts: a malformed
`sv2.authority_public_key`, `sv2.certificate_file` without it, or a lifetime
of zero for the certificates the node signs. The keys and the certificate are
read before the chain starts, so a node that cannot use them refuses before it
opens its database: a malformed or unreadable key file, one others can read, a
pinned authority key whose file is missing or holds another key, or an
invalid, expired or mismatched certificate. The log gives the reason.

Key files need POSIX owner-only permissions. A build for Windows refuses
`sv2.noise`; plaintext still works there.

## Template flow

- Answers `SetupConnection` for the Template Distribution Protocol, version 2,
  with `SetupConnection.Success`. Unsupported protocols, a version range without
  2, or a Template Distribution feature flag get `SetupConnection.Error` and
  the connection is closed.
  No Template Distribution flags are defined yet.
- After `SetupConnection.Success`, and before `CoinbaseOutputConstraints`, a
  client sends `RequestExtensions` (extension 0x0001). BCH large templates,
  described below, is the only extension implemented on Template Distribution.
  This node sends transaction data, so by default it requires `0x4C54`
  (CHIP-2026-12, Serving Bitcoin Cash rule 1). A request without it is
  answered with `RequestExtensions.Error` listing every requested extension as
  unsupported and `0x4C54` as required, and the connection closes.
  `CoinbaseOutputConstraints` with no `RequestExtensions` before it gets the
  same error with request id 0. No template is sent on such a connection.
- `sv2.backward_compatible` (default false) serves such a client while clients
  catch up (CHIP-2026-12 Backward Compatibility). The request without `0x4C54`
  is then answered with `RequestExtensions.Error` listing every requested
  extension as unsupported and none as required, and the connection continues
  as standard SV2. The node logs a warning for each such connection: templates
  of more than 65,535 transactions, replies larger than 16,777,215 bytes and
  coinbase fields of more than 65,535 bytes fail there, with
  `template-too-large` for transaction data.
- A malformed request, or one after `CoinbaseOutputConstraints`, closes the
  connection.
- The client sends `CoinbaseOutputConstraints` right after setup. Each constraints
  message gets a `NewTemplate` for the current tip, followed by `SetNewPrevHash`
  naming that template. Template IDs strictly increase within each connection.
- When the node connects a new tip, ready clients receive a `NewTemplate` with
  `future_template = true`, then `SetNewPrevHash`, without making another request.
  Templates use the same transaction selection as Knuth's mining RPCs.
- Selection reserves room for the client's additional coinbase outputs, a
  100-byte coinbase scriptSig, the fixed coinbase fields, and block overhead.
  The wire field `coinbase_output_max_additional_sigops` reserves part of BCH's
  block SigChecks budget. BCH uses SigChecks rather than Bitcoin's sigops limit.
- The coinbase prefix starts with the BIP34 height push and is at most 8 bytes.
  The client can spend the subsidy plus selected transaction fees. Knuth adds no
  mandatory coinbase outputs; BCH has no SegWit witness commitment.
- `RequestTransactionData.Success` contains the template's transactions in block
  order, excluding the coinbase, with empty `excess_data`. Each connection keeps
  a bounded set of recent templates. Once a new tip arrives, requests for the
  templates of earlier tips get `stale-template-id`; unknown IDs get
  `template-id-not-found`.
- A BCH block can hold more than `RequestTransactionData.Success` carries: one
  frame is under 16 MiB, and its list at most 65,535 transactions. Such a
  template is still sent, since a client that mines on the merkle path never
  needs the transactions. Without BCH large templates, a request for them gets
  `template-too-large`; a solution is taken as for any other template.
- `SubmitSolution` reconstructs the full block from the supplied header fields
  and coinbase plus the template's transactions, then submits it through the
  node's block validation and connection pipeline. The outcome is logged; the
  protocol defines no response. The templates of the tip just replaced still
  take solutions until the next tip: such a block competes at the same height
  as the new tip, and the chain decides which one it keeps. Solutions for
  unknown IDs, or for templates of an older tip, are logged and ignored.
- Discards messages of extensions it does not implement, as the specification
  requires. A frame of BCH large templates (`0x4C54`) on a connection that was
  not granted it, or of `0x5052` or `0x4D4D`, which Template Distribution never
  grants, closes the connection instead (CHIP-2026-12 handshake rule 5).
- Closes the connection on a malformed frame, a message only a server sends, a
  message type the protocol does not define, or a client payload over 1 MiB.
  Once BCH large templates is granted, payloads up to the whole `U24` length of
  16,777,215 bytes are read, plus the Noise tag on an encrypted connection.
  A text field (`STR0_255`, such as the vendor or device id of
  `SetupConnection`) holds printable ASCII only, bytes `0x20` to `0x7E`
  (specification section 3.1). Any other byte makes the frame malformed, and
  the node never sends one.

BCH large templates (`large_templates_extension`, `0x4C54`), the extension Job
Declaration uses below, also lift the limits of `RequestTransactionData.Success`
on Template Distribution. The goal is that only the block size limit bounds a
template: there is no transaction-count or frame limit, and each transaction
is sent once per connection. A `RequestExtensions` that lists `0x4C54` is
answered with `RequestExtensions.Success` listing only `0x4C54`. With the
extension on:

- `TemplateLimits` (`0x09`: template id, `block_size_limit`, `max_tx_size`
  and `max_coinbase_size` as `U64`, then `min_tx_size` as `U32`, 36 bytes)
  follows each template's `SetNewPrevHash`, before any of its transaction
  data. They are the bounds of that template's height: its size limit, the
  consensus transaction limit of 1,000,000 bytes for both transaction sizes,
  and 65 bytes as the smallest transaction from the 2023 upgrade (Descartes),
  100 before it.
- Each template's transactions follow its `NewTemplate`, `SetNewPrevHash` and
  `TemplateLimits` without a request, before the next `NewTemplate`. The first push on the
  connection is full: `RequestTransactionData.Transactions` pages (`0x03`:
  template id, then `SEQ0_64K[B0_16M]`) followed by the core
  `RequestTransactionData.Success` with the last transactions and empty
  `excess_data`. The template's list is every page in order, then the
  Success list.
- A later push is a delta against the base, the last template whose push
  finished, on any tip. It starts with `RequestTransactionData.Kept` (`0x04`:
  template id, base template id, then a `B0_16M` bitmap). Bit i, least
  significant first, is set when the base's i-th transaction is also in the
  new template; the bitmap is exactly ceil(base count / 8) bytes and its unused
  high bits are zero. Pages and the Success then carry only the added
  transactions. The template's list is the kept and added transactions sorted
  by transaction id (CTOR, BCH's block order). The client checks the list it
  rebuilt against the template's `merkle_path`.
- A page holds at most 65,535 transactions in a frame of at most 1 MiB. A
  Bitcoin Cash transaction is at most 1,000,000 bytes, so every page holds at
  least one. Pages are built one at a time as the socket drains, never a whole
  template per connection. Each connection has its own loop, so a slow client
  holds up only itself: its messages are still read between pages, and a new
  template abandons a push it has not finished. Nothing more is sent for that
  template, and the next push is full.
- `RequestTransactionData` is answered after any push under way, with the
  whole list in pages and the core Success, or with `stale-template-id` or
  `template-id-not-found`. It never gets `template-too-large`, does not change
  the base, and the client's next message is read once the answer is sent.
- A transaction is sent again only in such an answer, in the full push after
  an abandoned one, or when it comes back after leaving a template. A base
  whose bitmap would not fit one frame, over 134 million transactions, is
  followed by a full push.
- A winning coinbase over 65,535 bytes, too long for `SubmitSolution`, comes
  as `SubmitSolution.CoinbaseTx` pieces (`0x08`: template id, then a non-empty
  `B0_16M`) before the `SubmitSolution` of that template, whose `coinbase_tx`
  holds the rest, possibly nothing. The coinbase is every piece in order, then
  that rest. A connection holds pieces for at most 4 template ids at once and
  at most 17 pieces for one, max(16, ceil(1,000,000 / 65,535) + 1). An empty
  piece, a fifth template id, an 18th piece, a coinbase over 1,000,000 bytes
  (checked before it grows), or a piece after the `SubmitSolution` of its
  template closes the connection.
- A client that half-closes still receives the push under way. Any other
  message of the extension from a client, or one with the channel bit, closes
  the connection.

## Mining Protocol

Mining is off by default. Enable it with `sv2.mining.enabled=true` and set
`sv2.mining.address` to a full CashAddr, including the prefix for the node's
network: `bitcoincash` on mainnet, `bchreg` on regtest, or `bchtest` on the test
networks. A missing address, wrong prefix, invalid checksum, unsupported address
type or disabled listener prevents startup. P2PKH, P2SH and P2SH32 destinations
are supported, including their token-aware address forms. The address receives
the full subsidy and transaction fees; `user_identity` is only a miner label.

For example, on a regtest node, replace the address placeholder with your
wallet's complete regtest CashAddr:

```ini
sv2.enabled        = true
sv2.bind           = 127.0.0.1
sv2.port           = 8442
sv2.noise          = true
sv2.mining.enabled = true
sv2.mining.address = <your-bchreg-cashaddr>
```

Configure the miner with `stratum2+tcp://127.0.0.1:8442/<authority-public-key>`
and the authority key printed by Knuth, as described above. It uses the same
Noise handshake, keys, setup deadline and frame protection as Template
Distribution; without `sv2.noise` its frames are plaintext too.

- Mining `SetupConnection` uses protocol 0, version 2. Standard jobs and version
  rolling requirements are supported. Work selection and unknown flags are
  refused. Success flags are zero: the server accepts both channel types and
  permits version rolling.
- A Mining connection that opens no channel within
  `sv2.mining.open_channel_timeout_seconds` (default 60) of its
  `SetupConnection.Success` is closed for inactivity, and the closure is logged
  (SV2 section 5.3.2). A refused open does not count. Only the wait for the
  first channel is limited: a connection whose channels all close later stays
  open. Template Distribution connections have no channels and no such deadline.
- Standard channels receive `NewMiningJob` with a merkle root computed by the
  node. Extended channels receive `NewExtendedMiningJob` with coinbase prefix
  and suffix, the merkle branch, a unique extranonce prefix and 12 to 32 bytes
  of miner-controlled extranonce space. Requests for more than 32 are refused.
  Each channel has its own group ID; closing that ID closes its channel too.
- The first job is a future job, followed by Mining Protocol `SetNewPrevHash`
  to activate it. Every open channel receives fresh work when a tip connects.
  Jobs from the previous tip are refused, including before replacement work
  is available during a chain transition.
- Jobs use the same `fetch_mining_template` transaction selection as Template
  Distribution. The engine accepts a list of coinbase outputs; this server
  supplies one payout output. BCH coinbases start with the BIP34 height push,
  have no SegWit fields or witness commitment, and cannot create CashTokens.
  Selected transactions retain their CashTokens outputs in ordinary BCH
  serialization. A job generation value in the coinbase keeps replacement work
  on the same tip distinct.
- The initial target aims for one share per 20 seconds at `nominal_hash_rate`,
  capped by the miner's `max_target`. A zero rate uses that maximum, which lets
  regtest miners request easy shares. `UpdateChannel` can change the rate or
  maximum; `SetTarget` announces the changed target. Every job is sent as a
  future job, so the new target applies at once to the job being mined as well
  as to later ones (SV2 section 5.3.21). There is no grace period: once a
  harder target is sent, shares that meet only the previous one are refused.
- Shares must name the right channel type and active job, use exactly the
  negotiated extranonce size, and hash at or below the channel's current
  target. Version rolling is limited to bits 5 through 28. The timestamp must
  be at least the job's `ntime_start` and at most 7200 seconds above it (local
  policy).
  Successful shares are acknowledged individually. A hash meeting the network
  target is submitted through the same validation, connection and relay path
  as Template Distribution's `SubmitSolution`. That includes a hash that
  misses a share target harder than the network's, which a device maximum can
  set: the share itself is still refused as `difficulty-too-low`.
- Each connection allows 32 open channels and 1024 channel-open requests.
  Client frames are limited to 1 MiB, or the whole U24 payload once BCH large
  templates are granted, and job and duplicate histories are bounded. After
  1024 accepted shares on one job, that channel receives fresh
  work with a different coinbase, without waiting for the next tip. A slow
  connection has its own bounded input queue; found blocks are submitted
  before waiting for the miner to read their acknowledgements.
- Only a new tip makes jobs stale. Work replaced on the same tip can still
  find a block, so each channel keeps its three newest jobs of the tip, and a
  share on any of them is checked against that job's own coinbase and merkle
  data and the channel's current target. Each job has its own duplicate
  history of 1024 shares; a share that meets the network target is accepted
  and submitted even once that history is full. A share on an older job of
  the tip gets `stale-share`.

- `RequestExtensions` (extension `0x0001`) is answered at once when it comes
  after setup and before the first channel; later, or malformed, it closes the
  connection. BCH large templates (`0x4C54`) is the one extension granted, and
  none is required; a request without it gets `RequestExtensions.Error` with
  every id it asked for. With `0x4C54` granted, an Extended Channel job whose
  coinbase suffix is above 65,535 bytes is sent as
  `NewExtendedMiningJob.CoinbaseSuffix` (`0xCC54` `0x07`) chunks, each filling
  a frame, then `NewExtendedMiningJob` with the rest. Without it that job is
  withheld and the channel keeps its previous one. Standard Channels receive
  only the merkle root either way.
- A frame of `0x4C54`, `0x5052` or `0x4D4D` from a client closes the
  connection (CHIP-2026-12 handshake rule 5). This server takes no custom
  jobs, so `0x4C54` `0x06` is never valid here, granted or not.

Mining errors are printable strings. Core Stratum V2 leaves the list of codes
to each implementation (section 3.5). CHIP-2026-12 (Stratum V2 for Bitcoin
Cash, Error Codes) defines four for Bitcoin Cash connections, and this node
uses them as written: `unsupported-feature-flags` on `SetupConnection.Error`,
and `stale-template-id`, `template-id-not-found` and `template-too-large` on
`RequestTransactionData.Error`, described above. The other codes are those of
this node:

| Message | Code | Meaning |
|---|---|---|
| `SetupConnection.Error` | `protocol-version-mismatch` | The range excludes version 2. |
| | `unsupported-feature-flags` | The error flags identify unsupported requirements. |
| | `unsupported-protocol` | Mining is disabled or the protocol is unsupported. |
| `OpenMiningChannel.Error` | `duplicate-request-id` | The request ID has already been used. |
| | `too-many-channels` | The connection's channel limit was reached. |
| | `min-extranonce-size-too-large` | The requested extranonce cannot fit. |
| | `requires-standard-jobs` | This connection requested standard jobs only. |
| `UpdateChannel.Error` | `invalid-channel-id` | No such channel is open. |
| `SubmitShares.Error` | `invalid-channel-id` | No such channel is open. |
| | `invalid-channel-type` | The submission type does not match the channel. |
| | `invalid-job-id` | The job is unknown or no longer retained. |
| | `stale-share` | The job is from an earlier tip, or past the three newest of this one. |
| | `invalid-extranonce-size` | The extranonce length differs from the negotiated size. |
| | `invalid-ntime` | The timestamp is outside the job's bounds. |
| | `invalid-version` | The miner changed bits outside the rolling mask. |
| | `difficulty-too-low` | The header hash exceeds the channel's current share target. A hash that meets the network target is still submitted as a block. |
| | `duplicate-share` | This proof of work was already accepted. |
| | `share-limit` | This job's share history is full; fresh work replaces it. A block is still taken. |

Malformed frames, invalid hash rates (NaN, infinity, negative values or negative
zero), and server-only messages close the connection. Custom jobs, pool
failover and Stratum V1 are separate features.

## Job Declaration

Job Declaration is off by default (`sv2.jd.enabled=false`). Enabling it requires
the listener, Mining Protocol and its valid solo payout address, both upstream
addresses and pinned Noise authority keys and a user identity. `sv2.jd.mode`
defaults to `coinbase-only`, which sends the pool a merkle path instead of the
transaction list, so no SV2 message limit bounds the template. Invalid enabled
settings stop startup before the chain or listener starts.
Dormant JD settings are ignored when JD is disabled. The solo fallback pays
`sv2.mining.address`.

For example, to negotiate full-template mode with a pool and its JDS:

```ini
sv2.enabled                        = true
sv2.mining.enabled                 = true
sv2.mining.address                 = <your-network-cashaddr>
sv2.jd.enabled                     = true
sv2.jd.mining_address              = pool.example:3333
sv2.jd.mining_authority_public_key = <pool-noise-authority-key>
sv2.jd.jds_address                 = jds.example:3334
sv2.jd.jds_authority_public_key     = <jds-noise-authority-key>
sv2.jd.user_identity               = account.worker
sv2.jd.mode                        = full-template
sv2.jd.response_timeout_seconds    = 10
```

Addresses are `host:port` or `[IPv6]:port`, with an explicit port from 1 to
65535. DNS labels are at most 63 bytes and the whole hostname at most 253;
URLs, paths, credentials and whitespace are refused. Identities are 1 to 255
printable ASCII bytes, `0x20` to `0x7E`, as every `STR0_255` must be.
Authority keys use the same Base58Check encoding described above.
Each upstream always uses Noise, including when the local listener explicitly
uses plaintext. A different signing authority, a certificate outside its
validity window or an unauthenticated frame ends that attempt.

Both upstream `SetupConnection` messages identify the node (specification
section 3.6.1): `vendor` is `Knuth` followed by the node's version, for example
`Knuth 1.5.2`, and `hardware_version` is `Knuth Bitcoin Cash full node`.
`firmware` and `device_id` are empty.

The Mining connection requests work selection and version rolling, then opens
one extended channel with the configured identity. It requests eight extranonce
bytes: four for local channel allocation and four reserved for downstream
miners to roll. Grants of eight bytes, including behind a four-byte pool prefix,
and larger grants are accepted when the prefix plus extranonce fits 32 bytes.
A fixed-version upstream is refused.
The node retains its own transaction selection; jobs supplied by the pool do
not replace local work.

Every downstream channel mines on that one upstream channel, so its
`nominal_hash_rate` is the sum of the `nominal_hash_rate` of every open
downstream channel, standard and extended, over all Mining Protocol connections
(specification sections 5.3.2 and 5.3.9). The pool may set the channel's target
from it. The channel request carries the sum when it is sent, which is zero
while no miner is connected; a change while the request is outstanding is sent
once the channel opens. Whenever the sum changes, because a channel opens, a
miner sends `UpdateChannel`, or a channel or its whole connection closes, the
node sends `UpdateChannel` with the new sum and the channel's opening
`max_target`, so an update never asks the pool for a harder target. Updates go
out at most once a second, as section 5.3.7 allows; changes within that second
are sent together as the latest sum. A sum beyond the F32 range is sent as the
largest finite F32 value. An `UpdateChannel.Error` naming this channel is logged
and mining continues: the pool keeps the channel as it was, and the refused sum
is not sent again. One naming another channel, including the group channel, or
a malformed one ends the attempt like any other invalid upstream message.

`full-template` sets `DECLARE_TX_DATA` (specification section 6.2) on the JD
connection. `coinbase-only` leaves that flag clear. After `SetupConnection.Success`
on the first Job Declaration connection, and before any other Job Declaration
message, the node sends `RequestExtensions` (extension 0x0001) asking for
Requested Payout Outputs and BCH large templates. Coinbase-only uses large
templates for coinbase chunks (`0x0A`, `0x5052` `0x07`), not for the transaction
list. The Mining connection asks for `0x4C54` before it opens the channel, so a
coinbase above 65,535 bytes can be sent as `0x06`. A pool that does not answer
by the response deadline gets the channel opened without `0x4C54`. The whole
coinbase, prefix and extranonce included, is at most `max_tx_size` (1,000,000
bytes). The Mining Server of the node grants `0x4C54` to miners that ask for
it and sends them such a suffix as `0x07` chunks. An extended channel of a
miner without it whose coinbase suffix is above 65,535 bytes gets no new job
and keeps its previous one.

`full-template` requires BCH large templates (CHIP-2026-12 Serving Bitcoin
Cash rules 3 and 4). A JDS that answers without `0x4C54`, refuses it, or does
not answer within `sv2.jd.response_timeout_seconds` ends the attempt with an
error that names `0x4C54`, and the node mines solo. It opens no Job
Declaration connection without the extension in that mode.
The identifier is `requested_payout_outputs_extension` (`0x5052`), an
experimental identifier that is not in the SV2 extension registry. sv2-spec
PR #249 proposed the extension as `0x0004` and was closed; changing the
constant is the whole switch if it is ever registered. The extension, its
messages and its error codes are those of CHIP-2026-12 (Stratum V2 for
Bitcoin Cash, Requested Payout Outputs). The node reads the codes the CHIP
defines (`invalid-mining-job-token`, `stale-payout-outputs`,
`invalid-request`, `payout-outputs-too-large`, `payout-outputs-unavailable`,
`unknown-anchor` and `verify-rate-limited`) as described below, and treats
any other code on a payout reply as a refusal. `stale-chain-tip` and
`template-unavailable` below are not payout codes: they come on
`DeclareMiningJob.Error` and `SetCustomMiningJob.Error`, whose codes SV2
leaves to each pool.

BCH large templates (`large_templates_extension`, `0x4C54`) lift the two
transaction-list limits standard Job Declaration has. Those limits fit Bitcoin
blocks; the adaptive block size limit of Bitcoin Cash (ABLA) admits more. With
the extension on:

- A template of more than 65,535 transactions is declared in pages.
  `DeclareMiningJob.Transactions` (`0x01`: request id, then `SEQ0_64K[U256]`)
  carries the first ids in pages of 65,535 before the `DeclareMiningJob` with
  the same request id, and `DeclareMiningJob` carries the last 1 to 65,535.
  A template that fits one list sends a standard `DeclareMiningJob` alone.
- `ProvideMissingTransactions.Positions` (`0x02`: request id, then
  `SEQ0_64K[U32]`) names positions in the whole declared list, pages first.
  It is answered with the core `ProvideMissingTransactions.Success`.
- When the named transactions do not fit one frame, the reply carries the
  longest prefix that does, and the JDS asks again for the rest. A Bitcoin
  Cash transaction is at most 1,000,000 bytes, so every reply carries at
  least one.
- Coinbase chunks received (`0x0A`, `0x5052` `0x07`) are held to the CHIP
  bounds: at most 17 chunks, `max(16, ceil(1,000,000 / 65,535) + 1)`, and at
  most 1,000,000 bytes, the consensus coinbase size, with the tail of the
  ending message counted. The size is checked before the bytes are kept, and a
  chunk or tail past either bound ends the attempt.

A frame of `0x4C54`, `0x5052` or `0x4D4D` that the upstream did not grant on
that connection closes it (CHIP-2026-12 handshake rule 5), before the grant as
after it; other extension ids stay ignored. Coinbase-only asks for `0x4C54` as
well, and still sends no transaction list.

`RequestExtensions.Success` that includes the identifier turns the extension
on for every later declaration. `RequestExtensions.Error` with an empty
required list, or a success that omits the identifier, leaves it off on that
same connection. In `coinbase-only`, no answer within
`sv2.jd.response_timeout_seconds` is not a refusal and does not fall back to
solo: that Job Declaration socket is closed and one new connection completes
`SetupConnection` without sending `RequestExtensions`. The pool connection
stays up, and declarations use the base coinbase. In `full-template` the same
silence ends the attempt, as above. A required extension this node does not
implement closes the attempt and falls back to solo.

A JDS that takes only full-template declarations refuses a coinbase-only
`SetupConnection` with `SetupConnection.Error`, code
`unsupported-feature-flags` and flag `DECLARE_TX_DATA` (CHIP-2026-12 Refusal
and Fallback). That socket is closed and never set up a second time. One new
connection sets up with `DECLARE_TX_DATA`, asks for the extensions again, and
declares full templates from then on, so it needs `0x4C54` as any
full-template connection does. The pool connection stays up. Any other setup
refusal, or one on that new connection, falls back to solo.

On the Mining connection, a pool with `0x4C54` granted may send a coinbase
suffix above 65,535 bytes as `NewExtendedMiningJob.CoinbaseSuffix` (`0xCC54`
`0x07`) chunks before the job. Work selection never mines pool jobs, so only
their size is kept: a sequence of more than 17 chunks, an empty chunk, one for
another channel, or a job whose whole coinbase passes 1,000,000 bytes closes
the connection. `SetNewPrevHash`, or chunks of another job, drop an unfinished
sequence.

With the extension off, each new template asks the JDS for
`AllocateMiningJobToken` and builds the coinbase from the allocation's
`coinbase_tx_outputs`. Those outputs arrive with zero value; the whole coinbase
revenue is then placed in the first output, which is the pool payout.

With the extension on, the same token is allocated first. The length of its
`coinbase_tx_outputs` is only a reservation. Before `DeclareMiningJob`
(full-template) or `SetCustomMiningJob` (coinbase-only) the node sends
`RequestPayoutOutputs` with that token, `available_payout_value` equal to the
template's `coinbase_tx_value_remaining`, the template height, previous hash
and nbits, and what the pool needs to write the coinbase tag of the job:
- `coinbase_script_head`, the coinbase scriptSig bytes before the tag: the
  BIP34 height push, then the declaration's generation as one four-byte data
  push. It is at most 11 bytes, within the extension's 23.
- `operator_name`, empty: the node has no setting that names its operator.
- `node_subversion`, the node's BIP 14 user agent, the `subversion` of
  `getnetworkinfo`, for example `/Knuth:1.5.2/`.

At most one such request is in flight.

`RequestPayoutOutputs.Success` ends with `coinbase_prefix`, the coinbase
scriptSig bytes before the extranonce: the head the node sent, then the tag the
pool wrote. The job declares exactly these bytes, and its scriptSig is
`coinbase_prefix` followed by the extranonce, with or without the flag below.
A `coinbase_prefix` that does not start with the head the node sent, or a
scriptSig past 100 bytes, falls back to solo.

`RequestPayoutOutputs.Success` with `EXACT_OUTPUTS` set (flag bit 0; every
other bit must be clear) makes the coinbase outputs exactly the returned
outputs, in that order, and no others. The coinbase uses the returned version,
input sequence and lock time. Without the flag, the returned version, sequence
and lock time must be zero and are ignored. The coinbase then uses version 1,
sequence `0xffffffff` and lock time 0, and it includes every returned output.
In both cases those outputs already sum to the template revenue, so the node
does not move that revenue into the first output. The serialized outputs must
fit the token's reservation and must not carry token data. A malformed success
falls back to solo rather than retrying.

`PayoutOutputsStale` means tokens allocated before the notice are stale. With
a request in flight, the reply already owed is consumed, then the node
allocates a new token and requests again. `stale-payout-outputs` on a token
from before that notice is the same race. A notice on every reply cannot
allocate forever: eight new tokens in a row are allowed, then the declaration
waits as on any answer that says to try later, keeps the installed job, and is
declared again with the next template. Staleness alone never falls back to
solo or fails over to another pool.

With a job installed, the notice means the pool's payouts have moved under
that job, and a pool counts shares on a job only for as long as it keeps it.
The node declares the tip again, at most once every 4 seconds however many
notices arrive, and the installed job stays in use until the new one is
accepted.

`stale-payout-outputs` for a token allocated after the latest notice means
the pool's own node is on another block than this one: the request names a
height, previous hash and nbits that the pool's template does not have. It
happens at every new block, to whichever of the two nodes hears of it last,
and ends when that one catches up. It is not a fallback. Both connections
stay open, downstream work pays `sv2.mining.address` meanwhile, and the node
declares the tip again after 1 second, then 2, doubling up to 30 while the
pool keeps answering that way, and from 1 second again on the next tip. Every
request takes one of the pool's tokens, so a pool that stays behind sees two
requests a minute. Any other `RequestPayoutOutputs.Error`, or no answer
within `sv2.jd.response_timeout_seconds`, falls back to solo.

A declared or custom job can meet the same difference one step later.
`DeclareMiningJob.Error` or `SetCustomMiningJob.Error` with `stale-chain-tip`
(the job's parent is not the pool's chain tip), with `template-unavailable`
(the pool could not check the job at that moment) or, when payout outputs
were requested, with `stale-payout-outputs`, ends the attempt the same way:
no fallback, and the tip is declared again after the wait. Every other code
on those two messages is a refusal.

`sv2.jd.verify_address` and `sv2.jd.verify_authority_public_key`, set
together or not at all, name a second node of the pool, one that did not
issue the tokens, pinned like the other two. With them set, the node opens a
third connection: a Coinbase-Only Job Declaration `SetupConnection` (no
`DECLARE_TX_DATA`), then `RequestExtensions` for Requested Payout Outputs,
which that node must grant, and BCH large templates, which it may. Declarations
start once the pool, the JDS and the verify node are all ready.

Every `RequestPayoutOutputs.Success` that passes the checks above then goes
to the verify node before anything is declared. `VerifyPayoutOutputs` carries
the fields of the request, with the configured identity as `user_identifier`
after the token, and only one is in flight at a time. The job is declared
only when `VerifyPayoutOutputs.Success` equals the answer of the pool byte for
byte: flags, version, input sequence, lock time, outputs and
`coinbase_prefix`. Until then downstream miners keep the work they had, and a
different answer falls back to solo. `VerifyPayoutOutputs.Error` with
`verify-rate-limited`, `unknown-anchor` or `stale-payout-outputs` ends the
attempt like a stale answer above: no fallback, and the tip is declared again
after the same waits. Any other code, a malformed reply, no answer within
`sv2.jd.response_timeout_seconds` or a closed verify connection falls back to
solo. A `PayoutOutputsStale` from the JDS during verification is handled as
for a request in flight.

With `0x4C54` granted on the verify connection, outputs above 65,535 bytes
may come first as `PayoutOutputs.Chunk` (`0x5052` `0x07`), as from the pool,
and are rebuilt before the comparison. The same bounds apply: 17 chunks and
1,000,000 bytes with the tail counted, and a chunk that is empty, names
another request or comes after the answer ends the attempt. The grant of the
JDS does not count for this connection: without its own, a chunk from the
verify node falls back to solo, and its frames stay within 1 MiB.

Either way, `full-template` then sends `DeclareMiningJob` with the coinbase
prefix and suffix and the transaction list, answers `ProvideMissingTransactions`
with the raw transactions, and uses the new token from
`DeclareMiningJob.Success`. `coinbase-only` does not send `DeclareMiningJob`
and uses the token already allocated. Either mode then sends
`SetCustomMiningJob` on the mining connection.

Declarations wake when the listener's mining work changes and on upstream
replies; a new declaration waits for a new connected tip, or for one of the
waits above to declare the same tip again. Only an outstanding
response arms a deadline; an idle client does not poll the chain.

Bitcoin Cash differs from the parts of the specification written for Bitcoin.
There is no segregated witness, so the declared "wtxid" list carries ordinary
transaction ids in the template's CTOR order. The coinbase has no witness and
no witness commitment. BIP34 stays in the coinbase script. `excess_data` is
empty because there is no witness reserved value to carry.

Downstream miners keep mining that same template through the Mining Protocol
server. Until a pool coinbase is ready, and again after fallback, they are
paid `sv2.mining.address`. When the extension supplies the outputs, the pool
coinbase those miners receive is that returned coinbase, including a split of
the revenue. With JD enabled, extended channels open with a fixed
four-byte rollable reserve. When the pool coinbase is installed, each accepted
channel nests inside the upstream extranonce and receives `SetExtranoncePrefix`
before the next job. A downstream request for more than four rollable bytes is
refused with `min-extranonce-size-too-large`, even before the upstream channel
exists. Standard channels need no rollable bytes and also receive pool jobs.
Any upstream space beyond the downstream roll is used for local allocation,
so every accepted channel fits the grant. With JD disabled, the Mining Protocol
sizes described above are unchanged. The scriptSig generation and the
extranonce prefix return to the solo channel's own values on fallback; the
template's transactions do not change.

Pool and solo payout changes wake connected miners when they are published.
The listener does not poll for those changes, and stopping it joins every
connection even while the upstreams are quiet or Job Declaration is disabled.

A share that meets the upstream channel's target is forwarded as
`SubmitSharesExtended` with the custom job id and the extranonce bytes after
the pool's prefix, using exactly the granted extranonce size. A share that does
not meet that target is not forwarded.
The target is the last one the pool sets before `SetCustomMiningJob.Success`,
including a `SetTarget` that crosses `SetCustomMiningJob`. A `SetTarget` after
the Success does not retarget the accepted job (specification section 5.3.21).
A share that meets the network target is submitted locally
through the same block-connection path as solo mining. In `full-template`,
after `DeclareMiningJob.Success`, that solution is also `PushSolution` to the
JDS (specification section 6.4.9), but only when the block was mined on the
declaration the JDS holds now. A block on a replaced declaration's coinbase,
still valid on the same tip, is connected locally, logged and not pushed.
`coinbase-only` has no declared job for `PushSolution` to name, so the block
is connected locally and not pushed.

Fallback follows specification section 6.2. The node returns downstream work
to the solo payout, and logs why, when the JDS does not answer
`AllocateMiningJobToken` or `RequestPayoutOutputs` within
`sv2.jd.response_timeout_seconds`, the JDS sends `DeclareMiningJob.Error` or
any `RequestPayoutOutputs.Error` other than `stale-payout-outputs`, the pool
refuses `SetCustomMiningJob`, the pool refuses a share on an accepted job, or
either connection drops. `stale-share` for a share on the accepted job is not
such a refusal by itself: the pool has dropped that job, the share is lost,
and the node declares the tip again. Nine such answers in a row, with no share
accepted in between, are a refusal. Negotiation silence closes only the Job Declaration
socket and opens one connection that does not negotiate. It is not one of
these fallbacks when that connection comes up. The next job after the pool
coinbase was in use pays `sv2.mining.address`. A
payout refusal that arrives before that coinbase was published does not emit
another downstream job; miners already on the solo payout keep it. Setup and
extended-channel refusals include the upstream's error code in the fallback
log, bounded in length and restricted to printable ASCII. The only reconnect
is that one Job Declaration connection. This node does not try another pool.

Both connections run independently of the listener, the template build and
downstream miners. A slow or silent upstream cannot hold those up: solo jobs
are served while a token, a payout-output request or a declaration is
outstanding, and a network-target share is connected without waiting for the
pool or the JDS to accept it.
Resolution, connection, handshake, partial-frame assembly, writes, setup, the
extended channel and each declaration step have deadlines using
`sv2.jd.response_timeout_seconds`, which must be from 1 to 600 seconds with JD
enabled. A healthy idle
connection has no outstanding response deadline. OS DNS resolution
cancellation still needs validation on Linux; numeric IP addresses avoid the
resolver's OS lookup. Received payloads are at most 1 MiB until the upstream
grants `0x4C54`; from then on a frame may carry the whole U24 payload, 2^24 - 1
bytes. Sent messages may
fill a whole SV2 frame, whose U24 length allows 2^24 - 1 bytes.
`full-template` runs only with BCH large templates, so a template of more than
65,535 transactions is declared in pages and a reply larger than one frame is
sent in parts, as above. `coinbase-only` has neither limit. The output queue holds at most eight
frames. Shares that arrive before the custom
job id is known are retained up to 32 and then dropped. An output queue that
refuses a declaration, a share or a hash rate update ends the attempt and
continues solo. No reconnect or alternate pool is tried for that failure. The
only reconnect is the Job Declaration connection opened when
`RequestExtensions` goes unanswered.
