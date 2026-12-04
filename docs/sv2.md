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
- On the same tip, a client also receives a template when fees rise: once the
  coinbase value available is at least `sv2.minimum_fee_gain_satoshis` (default
  1000) above that of its latest template, it gets a `NewTemplate` with
  `future_template = false`. The client mines it at once, under the
  `SetNewPrevHash` it already has, and earlier templates of the tip keep taking
  requests and solutions. If the header bits differ from that `SetNewPrevHash`,
  as under a test network's minimum-difficulty rule, the template is sent with
  `future_template = true` and a new `SetNewPrevHash` instead.
- Knuth looks for such a template only when a transaction has entered or left
  the mempool since it last fetched one for the client, and no sooner than
  `sv2.template_refresh_seconds` (default 10) after that fetch. A new tip is
  never held back: its template goes out at once and replaces any look still
  pending for the tip before it. Both settings must be positive, or the
  listener does not start. Looks read the same template cache as
  `getblocktemplate`, which follows the mempool at most every
  `chain.gbt_template_refresh_seconds` (default 5); keep
  `sv2.template_refresh_seconds` above that.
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
- When fees rise on the same tip, every open channel receives a replacement
  job, sent the same way. It follows the same rule and settings as a Template
  Distribution template with higher fees. Shares already in flight on the
  jobs it replaces are still taken, within the bound described below.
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

Malformed frames, invalid hash rates (NaN, infinity, negative values or negative
zero), and server-only messages close the connection. Job Declaration, custom
jobs, pool failover and Stratum V1 are separate features.
