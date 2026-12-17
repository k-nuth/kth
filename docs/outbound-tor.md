# Outbound P2P over Tor

The SOCKS5 proxy is an optional feature: the node has it when built with the
Conan option `socks5=True` ([optional-features.md](optional-features.md)). A
build without it refuses to start with `net.proxy` set; it does not connect
directly in its place.

Run a Tor client with a SOCKS5 listener, then set the node's outbound proxy:

```ini
net.proxy = 127.0.0.1:9050
net.proxy_randomize = true
# Repeat net.peer with the clearnet peers you want to use.
# net.peer = peer.example.org:8333
```

Use the numeric address and port of your Tor client's SOCKS listener. IPv6 proxy
addresses use brackets, for example `[::1]:9050`. An empty `net.proxy` disables
proxying. A malformed proxy address or a proxy failure makes the connection fail;
the node never falls back to connecting directly.

When configured, the proxy carries outbound IP, DNS and onion P2P connections, including
configured peers and peers selected from the peer database. Destination hostnames
are sent to the proxy for resolution, without local DNS lookup. At startup and
when reseeding, built-in seeds and `net.seed` hostnames are sent through SOCKS5 as
domain-name P2P seed connections. A DNS seed that does not also serve P2P may
refuse the connection; configure `net.peer` entries if needed to bootstrap an
empty peer database. Addresses learned from peers can then populate it.

`net.proxy_randomize` defaults to `true` and offers both unauthenticated SOCKS5
and username/password authentication. If the proxy selects username/password,
the node sends fresh credentials for each connection; if it selects no
authentication, the node continues without credentials. Tor keeps streams with
different SOCKS credentials on separate circuits by default (`IsolateSOCKSAuth`). Set
`net.proxy_randomize` to `false` to offer only unauthenticated SOCKS5.

Proxied sessions keep their requested destination as their identity, rather than
the proxy's socket address. Numeric peers retain their per-peer database and ban
records. Tor v3 onion addresses are validated, kept in the peer database, and
retain their own ban and misbehavior records. They are sent to the proxy as
domain-name CONNECT requests and are never resolved locally or dialled directly.
Onion addresses that seeds announce are kept and relayed in `addrv2` even without
a proxy; automatic selection skips them until a proxy is configured, and drops
one that cannot be reached, as it drops an IP address. I2P addresses are kept
and relayed the same way, and dialled only through a SAM bridge
([i2p.md](i2p.md)), never through this proxy. Legacy `addr` messages carry IP
addresses only. Other hostname destinations have distinct runtime identities but no peer
database records, bans, misbehavior scores, performance samples, or cooldowns
because their numeric addresses are unknown. An error that would ban a numeric
peer on its own disconnects a hostname peer.

The connection deadline covers the whole exchange with the proxy, which answers
only once it has reached the destination: through Tor that includes building a
circuit. A connection through the proxy is therefore given at least 20 seconds,
or `net.connect_timeout_seconds` when that is longer.

`net.ws_discovery` is refused together with `net.proxy`: it resolves the names
peers announce with the system's resolver, which no proxy carries.

A node with `net.proxy` set does not listen for inbound P2P connections, whatever
`net.inbound_port` and `net.ws_enabled` say: a listener answers on the node's
own address. Inbound I2P peers still reach it through the SAM bridge
([i2p.md](i2p.md)): they connect to its I2P destination, not to its address.

These options affect P2P traffic and the upstream connections of the
[Stratum V2 Job Declaration client](sv2.md#job-declaration), which are opened
through the same proxy. They do not change RPC or the mining listeners.
`onion`/`onlynet` options and an inbound Tor service are not provided.
[I2P support](i2p.md) uses its own SAM bridge, never this proxy.
