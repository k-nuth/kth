# P2P over I2P

kth connects to and accepts BCH peers through the SAM 3.1 bridge of an I2P router.

I2P is an optional feature: the node has it when built with the Conan option
`i2p=True` ([optional-features.md](optional-features.md)). A build without it
refuses to start with `net.i2psam` set; `net.i2p_accept_incoming` and
`net.i2p_private_key_file` apply only with `net.i2psam`, so they have no effect
there. Every build keeps the I2P and Tor v3 addresses seeds announce and
relays them in `addrv2`; only a build with the feature dials I2P peers or
accepts them.

With i2pd, enable the bridge in `i2pd.conf`:

```ini
[sam]
enabled = true
address = 127.0.0.1
port = 7656
```

Start i2pd, then configure kth:

```ini
net.i2psam = 127.0.0.1:7656
net.i2p_accept_incoming = true
# Repeat with the addresses of BCH peers on the same BCH network.
# net.peer = <52 lowercase base32 characters>.b32.i2p:0
```

Java I2P also works with its SAM application bridge enabled. The bridge address
must be a numeric IP and nonzero port; IPv6 uses brackets, for example
`[::1]:7656`. An empty `net.i2psam` (the default) disables I2P. The router can
start later: kth creates its session in the background and creates it again,
with backoff, whenever the router loses it. Configured I2P peers are dialled
again once the session is up. Each exchange with the bridge that creates the
session, opens an accept or opens a stream has a deadline of at least 90
seconds, or `net.connect_timeout_seconds` when larger, because I2P tunnel
construction can take a minute. Waiting for an I2P peer to connect has no
deadline.

A failure of one stream (for example `I2P_ERROR` or `CANT_REACH_PEER`) ends
that stream only. The session is created again only when the bridge reports
that it no longer has it (`INVALID_ID`), or closes its control connection.

`net.i2p_accept_incoming` defaults to `true`. On the first successful connection
to the router, kth generates an Ed25519 destination and, once the router has
taken it, saves its private key in `i2p_private_key` in the directory of the
peer database (`peers.dat`, configured with `net.hosts_file`). Set
`net.i2p_private_key_file` to choose another path. The key is written to a
temporary file next to it first, and only a complete key reaches the
configured path; a temporary file left by an interrupted run is removed at the
next start. The file has owner read/write permissions only. On Windows a file
takes the access rights of its directory instead, so keep the key in a
directory that only the account of the node can read. Keep the key private and back
it up to preserve your address. An unreadable or malformed key file prevents
the I2P session from starting; kth does not replace it.

The log reports `[sam] I2P address: <address>.b32.i2p` once the session is ready.
Share that address with other BCH operators as `net.peer = <address>.b32.i2p:0`.
When incoming connections are enabled, kth gives that address to its I2P peers
that asked for `addrv2`, as each session starts and once a day after, and an
inbound I2P peer finds it first in the reply to `getaddr`. TCP peers are not
given it, and I2P peers are not given the IP address of the node, so the node itself
never ties the two together. Setting `net.inbound_port = 0` disables the TCP
listener while allowing I2P accepts. Setting `net.i2p_accept_incoming = false`
uses an in-memory transient destination and does not read or write the private
key file or give an I2P address. That transient address lasts for the SAM
session and changes when it is created again.

SAM 3.1 has no ports. Use port 0 for I2P peers; a nonzero I2P port is not dialled.
IP and onion peer records require a nonzero port. Legacy `addr` messages contain
only IP addresses. Bans, misbehavior scores and duplicate checks distinguish
overlay identities from each other and from the IP address of the router or of
the SOCKS proxy.

I2P names go only to SAM. Onion names go only to the configured
[SOCKS5 proxy](outbound-tor.md). Neither is resolved locally or dialled directly;
unavailable transports are excluded from automatic peer selection. Ordinary IP
and DNS peers retain their existing connection behavior. There is no `onlynet`
option: to keep a node on I2P alone, give it no seeds (regtest has none), disable
TCP with `net.inbound_port = 0`, and configure only I2P `net.peer` entries.

A [Stratum V2 Job Declaration](sv2.md#job-declaration) upstream with an I2P
address uses the same bridge through a separate session with a transient
destination, whatever `net.i2p_accept_incoming` is.
