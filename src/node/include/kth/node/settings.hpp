// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SETTINGS_HPP
#define KTH_NODE_SETTINGS_HPP

#include <cstdint>
#include <string>
#include <vector>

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

/// Stratum V2 Template Provider settings. The listener is disabled by default,
/// binds to localhost, and speaks plaintext frames unless `noise` is set.
/// `mining` is the Mining Protocol on that same listener, also off by default.
/// `jd` is the Job Declaration client that mines for a pool on the node's own
/// templates, also off by default.
struct KND_API sv2_settings {
    struct mining_settings {
        bool enabled = false;
        /// The cashaddr that solo Mining Protocol coinbases pay.
        std::string address;
        /// How long a Mining connection may take to open its first channel.
        uint32_t open_channel_timeout_seconds = 60;
    };

    struct jd_upstream {
        std::string mining_address;
        std::string mining_authority_public_key;
        std::string jds_address;
        std::string jds_authority_public_key;
        std::string user_identity;
        std::string mode;
        /// The operator runs this upstream, so it is sent downstream worker
        /// names (Worker-Specific Hashrate Tracking). Off unless marked.
        bool own = false;
    };

    struct jd_settings {
        bool enabled = false;
        /// The pool's Mining Protocol and its Job Declaration Server, each a
        /// host:port with the Noise authority key pinned for it.
        std::string mining_address;
        std::string mining_authority_public_key;
        std::string jds_address;
        std::string jds_authority_public_key;
        std::string user_identity;
        /// coinbase-only or full-template.
        std::string mode = "coinbase-only";
        /// jd_upstream::own for the single-pool settings (sv2.jd.own_upstream).
        bool own_upstream = false;
        std::vector<std::string> upstreams;
        uint32_t response_timeout_seconds = 10;
        uint32_t retry_initial_seconds = 5;
        uint32_t retry_max_seconds = 300;
        uint32_t authority_hold_seconds = 3600;
        uint32_t recovery_hold_seconds = 60;
        uint32_t probe_interval_seconds = 10;
        uint32_t max_latency_milliseconds = 5000;
        uint32_t max_stale_percent = 20;
        uint32_t max_reject_percent = 10;
        uint32_t health_window = 20;
    };

    bool enabled = false;
    std::string bind = "127.0.0.1";
    uint16_t port = 8442;
    /// The Noise handshake and encrypted frames (sv2-spec 4) on every connection.
    bool noise = false;
    /// The Noise key and certificate files. Empty or relative paths are taken
    /// from the data directory: sv2_static_key and sv2_authority_key there by
    /// default, each created when absent on a start with `noise` (docs/sv2.md
    /// says when one is not).
    std::string static_key_file;
    std::string authority_key_file;
    /// A certificate signed offline (74 bytes, sv2-spec 4.5.2). With one, the
    /// authority's secret key is not on the node and `authority_public_key`
    /// is required.
    std::string certificate_file;
    /// The authority public key in the sv2-spec 4.7 encoding: required with
    /// `certificate_file`; otherwise `authority_key_file` must already hold
    /// its secret key.
    std::string authority_public_key;
    /// The lifetime of the certificates the node signs.
    uint32_t certificate_validity_seconds = 30 * 24 * 60 * 60;
    mining_settings mining;
    jd_settings jd;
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
