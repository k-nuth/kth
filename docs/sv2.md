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
  needs the transactions. A request for them gets `template-too-large`; a
  solution is taken as for any other template.
- `SubmitSolution` reconstructs the full block from the supplied header fields
  and coinbase plus the template's transactions, then submits it through the
  node's block validation and connection pipeline. The outcome is logged; the
  protocol defines no response. The templates of the tip just replaced still
  take solutions until the next tip: such a block competes at the same height
  as the new tip, and the chain decides which one it keeps. Solutions for
  unknown IDs, or for templates of an older tip, are logged and ignored.
- Discards messages of extensions it does not implement, as the specification
  requires.
- Closes the connection on a malformed frame, a message only a server sends, a
  message type the protocol does not define, or a client payload over 1 MiB.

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
  Client frames are limited to 1 MiB, and job and duplicate histories are
  bounded. After 1024 accepted shares on one job, that channel receives fresh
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
- Extensions Negotiation (extension 0x0001) is answered only as the first
  message after `SetupConnection.Success`; a later `RequestExtensions` is
  discarded like other extension messages. A request that includes
  Worker-Specific Hashrate Tracking (0x0002) or merge-mining disclosure
  (0x4D4D) gets `RequestExtensions.Success` listing those of the two it asked
  for, in its order. Any other request gets `RequestExtensions.Error` naming
  the requested extensions as unsupported and requiring none.
- Merge-mining disclosure (0x4D4D) is a Bitcoin Cash extension, outside the
  SV2 registry, that P2Pool on Bitcoin Cash requires on every connection with
  mining channels. After a job whose coinbase output 0 commits a CashTokens
  merge-mining root, a server sends the leaves of that root, and after a share
  that wins a token, the proof of the win
  ([format](https://github.com/CyberAshven/pickaxe-miner/blob/master/docs/merge-mining.md)).
  This server commits no such root, so a granted connection gets no message
  beyond those of the Mining Protocol.
- `SubmitSharesExtended` may end with TLV fields (specification section
  3.4.3). Without the 0x0002 grant they are ignored, as section 1.3 of that
  extension requires. Once granted, the `user_identity` field (extension
  0x0002, field 0x01) names the worker behind that share; other fields are
  ignored, and a share without the field is still accepted. A field over 32
  bytes refuses the share with `user-identity-too-long`. Either way, bytes that
  are not whole TLV fields, such as a header cut short or a length past the end
  of the payload, close the connection. The node keeps no per-worker
  statistics: the name only goes upstream with pool shares, as described under
  Job Declaration. `SubmitSharesStandard` never carries fields.

Mining errors are printable strings (SV2 section 3.5 allows implementation
specific codes):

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
| | `user-identity-too-long` | The share's Worker-Specific Hashrate Tracking name exceeds 32 bytes. |

Malformed frames, invalid hash rates (NaN, infinity, negative values or negative
zero), and server-only messages close the connection. Downstream custom jobs
and Stratum V1 are separate features.

## Job Declaration

Job Declaration is off by default (`sv2.jd.enabled=false`). Enabling it requires
the listener, Mining Protocol and its valid solo payout address, and at least
one configured upstream. Each upstream has Mining and JDS addresses, pinned
Noise authority keys, a user identity and a mode. The single-pool
`sv2.jd.mode` defaults to `coinbase-only`, which sends the pool a merkle path
instead of the transaction list, so no SV2 message limit bounds the template;
each `sv2.jd.upstream` entry names its mode. Invalid enabled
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

Those single-pool settings remain supported as a one-entry priority list. To
configure several pools, use `sv2.jd.upstream` instead. Each quoted entry has
exactly six nonempty fields, in this order, and may add a seventh, `own`, for
an upstream the operator runs (see worker-specific hashrate tracking below):

```text
mining-address|mining-authority-key|jds-address|jds-authority-key|user-identity|mode[|own]
```

For example, replace the key placeholders with the pools' public keys:

```ini
sv2.jd.upstream = "pool.example:3333|<pool-key>|jds.example:3334|<jds-key>|account.worker|full-template"
sv2.jd.upstream = "backup.example:4444|<backup-key>|backup-jds.example:4445|<backup-jds-key>|backup.worker|coinbase-only"
```

The first entry typed has the highest priority; entries are never sorted by
address. A quoted array of entries is also accepted. On the command line,
repeat `--sv2.jd.upstream` in priority order; an explicit command-line list
replaces the file's list. A list cannot be combined with any of the seven
legacy single-pool settings, `sv2.jd.own_upstream` included. A list identity
cannot contain `|`; the legacy identity setting still accepts it. No explicit
solo entry is needed: the local solo payout is always the final fallback.

Addresses are `host:port` or `[IPv6]:port`, with an explicit port from 1 to
65535. DNS labels are at most 63 bytes and the whole hostname at most 253;
URLs, paths, credentials and whitespace are refused. Identities are 1 to 255
UTF-8 bytes. Authority keys use the same Base58Check encoding described above.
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
connection. `coinbase-only` leaves that flag clear. For each new template the
node asks the JDS for `AllocateMiningJobToken` and builds the coinbase from
the allocation's `coinbase_tx_outputs`. Those outputs arrive with zero value;
the whole coinbase revenue is then placed in the first output, which is the
pool payout. `full-template` sends `DeclareMiningJob` with the coinbase prefix
and suffix and the transaction list, answers `ProvideMissingTransactions` with
the raw transactions, and uses the new token from `DeclareMiningJob.Success`.
`coinbase-only` does not send `DeclareMiningJob` and uses the allocated token.
Either mode then sends `SetCustomMiningJob` on the mining connection.

Declarations wake when the listener's mining work changes and on upstream
replies; a new declaration waits for a new connected tip. Only an outstanding
response arms a deadline; an idle client does not poll the chain.

Bitcoin Cash differs from the parts of the specification written for Bitcoin.
There is no segregated witness, so the declared "wtxid" list carries ordinary
transaction ids in the template's CTOR order. The coinbase has no witness and
no witness commitment. BIP34 stays in the coinbase script. `excess_data` is
empty because there is no witness reserved value to carry.

Downstream miners keep mining that same template through the Mining Protocol
server. Until a pool coinbase is ready, and again after fallback, they are
paid `sv2.mining.address`. With JD enabled, extended channels open with a fixed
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

### Worker-specific hashrate tracking

Downstream worker names go only to an upstream the operator runs. Section 4.2
of Worker-Specific Hashrate Tracking (extension 0x0002) notes that per-worker
names tell a pool how a farm is organized, so a stranger's pool never receives
them. An upstream counts as the operator's own when its entry ends with
`|own`, when `sv2.jd.own_upstream=true` is set for the single-pool settings
(default false), or when its configured Mining host is on this machine:
`localhost`, `::1` or any `127.x.x.x`. Only that host string is checked; other
names are not resolved, and a LAN address is not the operator's own unless
marked. There is no setting to stop a same-machine upstream from receiving the
names. A pool cannot make any other upstream send them: that upstream never
requests the extension, and when its pool answers that it requires one, the
entry is disabled until restart, like a missing required feature.

For an upstream the operator runs, after `SetupConnection.Success` on the
Mining connection, and before the channel request, the node sends
`RequestExtensions` (extension 0x0001) asking for 0x0002. Other upstreams open
the channel straight after setup, as before, and their pool sees one combined
channel. The Job Declaration connection does not negotiate extensions. Every
pair negotiates for itself, including a probe and a pair connecting again
after a followed `Reconnect`. The answer counts toward
`sv2.jd.max_latency_milliseconds` like any setup reply.

`RequestExtensions.Success` that lists 0x0002 turns the extension on for that
connection. Each forwarded `SubmitSharesExtended` then ends with the TLV field
0x0002|0x01 naming the worker that found the share: the name a downstream
proxy sent with it, otherwise the downstream channel's `user_identity`. The
pool can then track each worker's hash rate inside the one extended channel.
The field holds at most 32 bytes of UTF-8 and is never padded. A longer name
is cut to 32 bytes between code points, and a name that is not valid UTF-8 is
cut before its first invalid byte. The frame keeps extension type 0
(section 3.4.1). The extension's own example bytes, like those in section
3.4.3, print the field's type and length big-endian; Knuth follows the
specification's little-endian rule for every integer (section 3.1) and the
reference implementation's codec.

A success that does not list 0x0002, or `RequestExtensions.Error` with an
empty required list, leaves the extension off and shares are sent as before.
A required extension this node does not implement disables the entry until
restart, like a missing required feature. No answer within
`sv2.jd.response_timeout_seconds` is not a refusal. No other message may follow
an unanswered request on that connection, so the pair is closed and connects
again at once, without a retry hold, and the new pair opens its channel
without asking. The pair after any later failure asks again.

### Failover and recovery

Only one upstream supplies the payout at a time. Knuth first connects the
highest-priority eligible entry. A failed attempt immediately gives way to
the next eligible entry; solo work continues while that entry connects and
declares the local template. If every entry is unavailable, miners keep the
solo payout while retry deadlines expire.

Connection failures, dropped connections, token or message response timeouts,
`DeclareMiningJob.Error` and `SetCustomMiningJob.Error` demote an entry for its
retry delay. The delay doubles on repeated failures, from
`sv2.jd.retry_initial_seconds` to `sv2.jd.retry_max_seconds`. A successful
setup alone does not reset that history: the entry must remain healthy through
the recovery hold. A Noise authentication failure flags the entry and holds it
for at least `sv2.jd.authority_hold_seconds`: an answer signed by another
authority, a certificate outside its validity window, or a frame that fails
its tag. A server that accepts the connection and then stays silent or closes
before answering the handshake has shown nothing either way, and gets the
ordinary retry delay. A refused
`SetupConnection` or missing required feature disables that entry until node
restart. Under specification section 6.2, refusing a valid share for an
accepted job on the current tip flags the pool as dishonest and applies the
same long hold. Refusals for older tips contribute to stale and reject rates.

While a lower-priority entry is active, Knuth probes higher-priority entries
in order, with at most one probe at a time. A probe keeps its Mining and JDS
connections through the recovery hold and declares local work independently.
It must accept a local custom job and remain healthy for
`sv2.jd.recovery_hold_seconds` before it can replace the active entry. A
switch from one pool to another happens only when a new connected tip starts
the next local job, so the active pool's job is worked to its end. When every
entry had failed and the node is on solo work, the recovered entry takes over
as soon as its hold has passed. Probe attempts are spaced by
`sv2.jd.probe_interval_seconds`. There are at most two upstream pairs open:
the active pair and one probe pair.

Only the active pair reports the downstream hash rate, since only its pool is
sent shares. A probe opens its channel with a `nominal_hash_rate` of zero and
sends no `UpdateChannel` while it probes. When it takes over at a job
boundary, it sends a nonzero current sum in `UpdateChannel` at once. A pair
started as the active one, including one connecting again after a followed
`Reconnect`, opens its channel with the current sum.

A pool can move either connection to another of its servers with `Reconnect`
(specification sections 3.3 and 3.6.5), for example before maintenance. Knuth
closes that entry's pair and connects it again with the new address, keeping
the entry's place in the list and its retry history; the other connection
returns to its own address. An empty host or a zero port keeps the present
one. The new server must present a certificate signed by the same configured
authority key, so a `Reconnect` cannot move the work to another pool: a
mismatch is an authentication failure like any other. A `Reconnect` before
the pair has had a local job accepted is followed only after the entry's retry
hold, so a server that redirects every new connection cannot keep Knuth
reconnecting without a pause. The new addresses last until that entry fails;
its retry then uses the configured addresses. A malformed `Reconnect`, or one
naming an address the configuration would refuse, demotes the entry for its
retry delay.

`ChannelEndpointChanged` (section 3.6.4) is how a proxy in front of the pool
says it moved the extended channel to another endpoint. The channel and its
work stay as they are. Extension state resets, so shares go without the
worker field and the node sends `RequestExtensions` again. Only the answer to
that latest request can turn the field back on; a refusal leaves it off and
mining continues. A pair that opened its channel without asking does not ask
then either. One naming another channel, or arriving before the channel is
open, ends the attempt like any other misaddressed message.

Response latency above `sv2.jd.max_latency_milliseconds` also demotes an
entry. Share health uses a rolling window of `sv2.jd.health_window` results;
once that window is full, a stale or reject percentage strictly above its
threshold demotes the entry. A refusal of a valid current-tip share is flagged
immediately, without waiting for a full window.

| Setting (`sv2.jd.` prefix) | Default | Accepted range |
|---|---|---|
| `retry_initial_seconds` | 5 | 1 to 3600, no greater than `retry_max_seconds` |
| `retry_max_seconds` | 300 | 1 to 3600 |
| `authority_hold_seconds` | 3600 | 60 to 86400, at least `retry_max_seconds` |
| `recovery_hold_seconds` | 60 | 1 to 3600 |
| `probe_interval_seconds` | 10 | 1 to 600 |
| `max_latency_milliseconds` | 5000 | 1 to 600000 |
| `max_stale_percent` | 20 | 1 to 100 |
| `max_reject_percent` | 10 | 1 to 100 |
| `health_window` | 20 | 1 to 1024 |

The existing `[sv2 jd]` log reports each entry by its one-based position in
the configured list: connecting, probing, ready, recovered or demoted, with
the last error and retry hold on failure. Authentication holds,
disabled-until-restart entries and dishonest pools are distinguished. Payout
fallback and an all-unavailable list are logged as solo. No new RPC method is
required for this status. Setup and extended-channel refusals include the
upstream's error code in that log, bounded in length and restricted to
printable ASCII.

Both connections run independently of the listener, the template build and
downstream miners. A slow or silent upstream cannot hold those up: solo jobs
are served while a token or declaration is outstanding, and a network-target
share is connected without waiting for the pool or the JDS to accept it.
Resolution, connection, handshake, partial-frame assembly, writes, setup, the
extended channel and each declaration step have deadlines using
`sv2.jd.response_timeout_seconds`, which must be from 1 to 600 seconds with JD
enabled. A healthy idle
connection has no outstanding response deadline. OS DNS resolution
cancellation still needs validation on Linux; numeric IP addresses avoid the
resolver's OS lookup. Received payloads are at most 1 MiB. Sent messages may
fill a whole SV2 frame, whose U24 length allows 2^24 - 1 bytes. In
`full-template`, a template of more than 65,535 transactions (the SEQ0_64K
list in `DeclareMiningJob`), or a `ProvideMissingTransactions.Success` larger
than one frame, is not declared: that template is mined solo and the log says
why. `coinbase-only` has neither limit. The output queue holds at most eight
frames. Shares that arrive before the custom
job id is known are retained up to 32 and then dropped. An output queue that
refuses a declaration, a share or a hash rate update ends the attempt and
advances failover while solo work continues. Switching pools changes the payout
and upstream share routing; it does not replace the node's transaction
selection or stop its downstream listener.
