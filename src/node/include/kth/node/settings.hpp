// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SETTINGS_HPP
#define KTH_NODE_SETTINGS_HPP

#include <cstdint>
#include <string>

#include <kth/domain.hpp>
#include <kth/infrastructure/display_mode.hpp>
#include <kth/infrastructure/utility/asio.hpp>
#include <kth/node/define.hpp>

namespace kth::node {

/// RPC server settings, shared by whichever backend the build selected (JSON-RPC
/// when KTH_WITH_RPC is defined, gRPC when KTH_WITH_GRPC is). Always present so
/// config parsing is uniform; the server is only started when `enabled` is true.
struct KND_API rpc_settings {
    rpc_settings();

    /// Runtime on/off switch (config: rpc.enabled).
    bool enabled;
    /// Address to bind the RPC listener to (default 127.0.0.1 — localhost only).
    std::string bind;
    /// TCP port for the RPC listener (default 8332).
    uint16_t port;
    /// HTTP Basic-Auth credentials. When both are empty the server falls back to
    /// the auto-generated .cookie file (bitcoind-style).
    std::string user;
    std::string password;
    /// getblocktemplatelight job cache: how many recent jobs to keep, and for how
    /// long (seconds) before a job expires. Mirrors bitcoind -gbtcachesize /
    /// -gbtstoretime.
    uint32_t gbt_cache_size;
    uint32_t gbt_store_time;
};

/// Stratum V2 Template Provider settings. The plaintext listener is disabled
/// by default and binds to localhost until the Noise transport is available.
struct KND_API sv2_settings {
    bool enabled = false;
    std::string bind = "127.0.0.1";
    uint16_t port = 8442;
};

/// ZeroMQ notifications, BCHN's -zmqpub<topic> options: each topic is
/// published on a tcp://host:port address, or not at all while its address is
/// empty. Topics may share an address. Read only by a build with the option
/// zmq; a build without it refuses to start with an address set.
struct KND_API zmq_settings {
    /// Bitcoin Core's -zmqpub<topic>hwm default, libzmq's ZMQ_SNDHWM default
    /// (src/zmq/zmqabstractnotifier.h, DEFAULT_ZMQ_SNDHWM, at v28.0). BCHN
    /// has no such option and keeps that default.
    static constexpr uint32_t default_hwm = 1000;

    std::string pubhashblock;
    std::string pubhashtx;
    std::string pubrawblock;
    std::string pubrawtx;
    /// The messages of a topic queued for one subscriber before the next ones
    /// are dropped for it (Bitcoin Core's -zmqpub<topic>hwm).
    uint32_t pubhashblockhwm = default_hwm;
    uint32_t pubhashtxhwm = default_hwm;
    uint32_t pubrawblockhwm = default_hwm;
    uint32_t pubrawtxhwm = default_hwm;
};

/// Common database configuration settings, properties not thread safe.
struct KND_API settings {
    settings();
    settings(domain::config::network context);

    /// Properties.
    uint32_t sync_peers;
    uint32_t sync_timeout_seconds;
    uint32_t block_latency_seconds;
    bool refresh_transactions;
    bool compact_blocks_high_bandwidth;
    bool ds_proofs_enabled;
    // Serve compact block filters to light wallets (the cfilter messages). Read
    // only by a build with the option `neutrino`.
    bool compact_filters;
    // Serve wallets that load a bloom filter (BIP37). On unless turned off in
    // a build with the option `bloom_filters`, as on other Bitcoin Cash nodes;
    // off, and refused, in a build without it.
    bool bloom_filters;

    /// Display mode for console output (tui, log, daemon)
    display_mode display{display_mode::log};

    /// Helpers.
    asio::duration block_latency() const;
};

} // namespace kth::node

#endif //KTH_NODE_SETTINGS_HPP
