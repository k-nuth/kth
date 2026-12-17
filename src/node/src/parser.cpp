// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/parser.hpp>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>
#include <spdlog/spdlog.h>

#include <kth/blockchain.hpp>
#include <kth/database/databases/property_code.hpp>
#include <kth/domain/config/network.hpp>
#include <kth/domain/config/parser.hpp>
#include <kth/domain/multi_crypto_support.hpp>

#if ! defined(__EMSCRIPTEN__)
#include <kth/network.hpp>
#endif

#include <kth/infrastructure/config/authority.hpp>
#include <kth/infrastructure/config/checkpoint.hpp>
#include <kth/infrastructure/config/directory.hpp>
#include <kth/infrastructure/config/endpoint.hpp>
#include <kth/infrastructure/display_mode.hpp>

#include <kth/node/full_node.hpp>
#include <kth/node/settings.hpp>
#if defined(KTH_WITH_SV2)
#include <kth/node/sv2/noise_credentials.hpp>
#endif

namespace kth::node {

using namespace kth::domain::config;
using kth::infrastructure::config::authority;
using kth::infrastructure::config::checkpoint;
using kth::infrastructure::config::endpoint;

namespace {

// ---- CLI11 <-> parse_from helpers ----------------------------------------

// Bind `--flag value` to `target`, converting via `T::parse_from`.
template <typename T>
void add_parse_from_option(CLI::App& app,
                           std::string const& name,
                           T& target,
                           std::string const& desc) {
    app.add_option_function<std::string>(name,
        [&target, name](std::string const& v) {
            auto r = T::parse_from(v);
            if ( ! r) {
                throw CLI::ValidationError(name, r.error().message());
            }
            target = std::move(*r);
        }, desc);
}

// Bind `--flag value` (repeatable) to `target` as a list.
template <typename T>
void add_parse_from_list(CLI::App& app,
                         std::string const& name,
                         std::vector<T>& target,
                         std::string const& desc) {
    app.add_option_function<std::vector<std::string>>(name,
        [&target, name](std::vector<std::string> const& values) {
            for (auto const& v : values) {
                auto r = T::parse_from(v);
                if ( ! r) {
                    throw CLI::ValidationError(name, r.error().message());
                }
                target.push_back(std::move(*r));
            }
        }, desc)->take_all();
}

// display_mode text → enum.
[[nodiscard]] std::expected<display_mode, kth::code>
parse_display_mode(std::string_view s) {
    if (s == "tui"    || s == "TUI")    return display_mode::tui;
    if (s == "log"    || s == "LOG")    return display_mode::log;
    if (s == "daemon" || s == "DAEMON") return display_mode::daemon;
    return std::unexpected(kth::error::illegal_value);
}

// db_mode_type text → enum.
[[nodiscard]] std::expected<kth::database::db_mode_type, kth::code>
parse_db_mode_local(std::string_view s) {
    return kth::database::parse_db_mode(s);
}

// Add a `--flag value` option that runs `parser(v)` and stores in `target`.
template <typename T, typename Parser>
void add_enum_option(CLI::App& app,
                     std::string const& name,
                     T& target,
                     Parser parser,
                     std::string const& desc) {
    app.add_option_function<std::string>(name,
        [&target, parser, name](std::string const& v) {
            auto r = parser(v);
            if ( ! r) {
                throw CLI::ValidationError(name, r.error().message());
            }
            target = *r;
        }, desc);
}

// ---- option/settings registration ---------------------------------------

// Register command-line-only options (--help, --version, --network, ...).
void add_command_options(CLI::App& app, configuration& cfg) {
    // Remove CLI11's built-in -h/--help so our own `--help,-h` flag (below,
    // rendered by do_help) can own that name without an OptionAlreadyAdded clash.
    app.set_help_flag();

    add_enum_option(app, "--" KTH_NETWORK_VARIABLE ",-n",
        cfg.net, parse_network,
#if defined(KTH_CURRENCY_BCH)
        "Specify the network (mainnet, testnet, regtest, testnet4, scalenet, chipnet, tempnet).");
#else
        "Specify the network (mainnet, testnet, regtest).");
#endif

    app.add_option("--" KTH_CONFIG_VARIABLE ",-c", cfg.file,
        "Specify path to a configuration settings file.");

    app.add_flag("--" KTH_HELP_VARIABLE ",-h", cfg.help,
        "Display command line options.");

#if ! defined(KTH_DB_READONLY)
    app.add_flag("--initchain,-i", cfg.initchain,
        "Initialize blockchain in the configured directory.");

    app.add_flag("--init_run,-r", cfg.init_and_run,
        "Initialize blockchain in the configured directory, then start the node.");
    app.add_flag("--compact-utxo", cfg.compact_utxo,
        "Compact an existing UTXO set offline and exit; P2P and RPC are not started.")
        ->excludes("--initchain")->excludes("--init_run");
#endif

    app.add_flag("--" KTH_SETTINGS_VARIABLE ",-s", cfg.settings,
        "Display all configuration settings.");

#if defined(KTH_WITH_SV2)
    // A command, so only on the command line: from a settings file it would
    // turn every start into a signing run. An empty key is refused, not taken
    // as no command, which would start the node instead.
    app.add_option("--sv2-sign-certificate", cfg.sv2_sign_certificate,
        "Sign a Noise certificate for this Template Provider static public key (64 hex digits, as "
        "the node logs it) with the authority secret key in sv2.authority_key_file, write it to "
        "sv2.certificate_file and exit. Run it where the authority key is kept.")
        ->configurable(false)
        ->check(CLI::Validator([](std::string& text) -> std::string {
            if (text.empty()) return "names the static public key to sign";
            return {};
        }, "KEY"));
#endif

    app.add_flag("--" KTH_VERSION_VARIABLE ",-v", cfg.version,
        "Display version information.");

    add_enum_option(app, "--display,-d",
        cfg.node.display, parse_display_mode,
        "Display mode (tui, log, daemon). Default: log.");
}

// Register config-file settings on top of `app`. CLI11 exposes the same
// options via `--section.key` on the command line and via `[section]/key`
// in the INI-style config file.
void add_settings(CLI::App& app, configuration& cfg) {
#if ! defined(__EMSCRIPTEN__)
    // [log]
    app.add_option("--log.debug_file",       cfg.network.debug_file);
    app.add_option("--log.error_file",       cfg.network.error_file);
    app.add_option("--log.archive_directory", cfg.network.archive_directory);
    app.add_option("--log.rotation_size",    cfg.network.rotation_size);
    app.add_option("--log.minimum_free_space", cfg.network.minimum_free_space);
    app.add_option("--log.maximum_archive_size", cfg.network.maximum_archive_size);
    app.add_option("--log.maximum_archive_files", cfg.network.maximum_archive_files);
    add_parse_from_option(app, "--log.statistics_server",
        cfg.network.statistics_server,
        "The address of the statistics collection server.");
    app.add_option("--log.verbose",          cfg.network.verbose);

    // [net]
    app.add_option("--net.threads",              cfg.network.threads);
    app.add_option("--net.protocol_maximum",     cfg.network.protocol_maximum);
    app.add_option("--net.protocol_minimum",     cfg.network.protocol_minimum);
    app.add_option("--net.services",             cfg.network.services);
    app.add_option("--net.invalid_services",     cfg.network.invalid_services);
    app.add_option("--net.validate_checksum",    cfg.network.validate_checksum);
    app.add_option("--net.identifier",           cfg.network.identifier);
    app.add_option("--net.inbound_port",         cfg.network.inbound_port);
    app.add_option("--net.ws_enabled",          cfg.network.ws_enabled,
        "Enable the compiled native WebSocket P2P listener.");
    app.add_option("--net.ws_bind",             cfg.network.ws_bind);
    app.add_option("--net.ws_port",             cfg.network.ws_port);
    app.add_option("--net.ws_path",             cfg.network.ws_path);
    app.add_option("--net.ws_origins",          cfg.network.ws_origins,
        "Exact allowed browser Origins (missing Origin is rejected).");
    app.add_option("--net.ws_trusted_proxies",  cfg.network.ws_trusted_proxies,
        "Proxy addresses (a TLS terminator) whose connections name the client in X-Forwarded-For.");
    app.add_option("--net.ws_max_connections",  cfg.network.ws_max_connections);
    app.add_option("--net.ws_handshake_seconds", cfg.network.ws_handshake_seconds);
    app.add_option("--net.ws_discovery",        cfg.network.ws_discovery,
        "Negotiate endpoint discovery over TCP and WebSocket connections.");
    app.add_option("--net.ws_discovery_legacy_agent", cfg.network.ws_discovery_legacy_agent,
        "Temporary compatibility: advertise and accept legacy user-agent discovery (default false).");
    app.add_option("--net.ws_allow_private",    cfg.network.ws_allow_private,
        "Explicitly permit private endpoints for isolated LAN experiments.");
    app.add_option("--net.ws_public_endpoints", cfg.network.ws_public_endpoints,
        "Explicit public WS/WSS URLs, independent of listener bind and TLS termination.");
    app.add_option("--net.inbound_connections",  cfg.network.inbound_connections);
    app.add_option("--net.outbound_connections", cfg.network.outbound_connections);
    app.add_option("--net.manual_attempt_limit", cfg.network.manual_attempt_limit);
    app.add_option("--net.connect_batch_size",   cfg.network.connect_batch_size);
    app.add_option("--net.connect_timeout_seconds", cfg.network.connect_timeout_seconds);
    // Read by every build, so that one without the feature refuses it (see
    // check_proxy) and never takes a proxy it was given for no proxy at all.
    app.add_option("--net.proxy", cfg.network.proxy,
        "SOCKS5 proxy as numeric IP:port; empty disables proxying. "
        "Needs a build with the option socks5.");
    app.add_option("--net.proxy_randomize", cfg.network.proxy_randomize,
        "Use fresh SOCKS5 credentials for each outbound connection (default true).");
    app.add_option("--net.i2psam", cfg.network.i2psam,
        "I2P SAM 3.1 bridge as numeric IP:port; empty disables I2P.");
    app.add_option("--net.i2p_accept_incoming", cfg.network.i2p_accept_incoming,
        "Accept I2P peers, with a destination kept in net.i2p_private_key_file (default true).");
    app.add_option("--net.i2p_private_key_file", cfg.network.i2p_private_key_file,
        "I2P private key file, read with net.i2p_accept_incoming; default i2p_private_key in the directory of net.hosts_file.");
    app.add_option("--net.channel_handshake_seconds", cfg.network.channel_handshake_seconds);
    app.add_option("--net.channel_heartbeat_minutes", cfg.network.channel_heartbeat_minutes);
    app.add_option("--net.channel_inactivity_minutes", cfg.network.channel_inactivity_minutes);
    app.add_option("--net.channel_expiration_minutes", cfg.network.channel_expiration_minutes);
    app.add_option("--net.channel_germination_seconds", cfg.network.channel_germination_seconds);
    app.add_option("--net.host_pool_capacity",   cfg.network.host_pool_capacity);
    app.add_option("--net.hosts_file",           cfg.network.peers_file);
    add_parse_from_option(app, "--net.self", cfg.network.self,
        "The public address this node announces as its own. Without one, each peer is given the address it reports seeing.");
    add_parse_from_list(app, "--net.blacklist", cfg.network.blacklist,
        "IP addresses to disallow as peers.");
    add_parse_from_list(app, "--net.peer", cfg.network.peers,
        "Persistent peer nodes.");
    add_parse_from_list(app, "--net.seed", cfg.network.seeds,
        "Seed nodes for initializing the host pool.");
    app.add_option("--net.use_ipv6",             cfg.network.use_ipv6);
    app.add_option("--net.user_agent_blacklist", cfg.network.user_agent_blacklist)
        ->take_all();
#endif

    // [db]
    add_enum_option(app, "--db.db_mode",
        cfg.database.db_mode, parse_db_mode_local,
        "The DB storage/indexation mode (pruned, blocks, full).");
    app.add_option("--db.directory",        cfg.database.directory);
    app.add_option("--db.reorg_pool_limit", cfg.database.reorg_pool_limit);
    app.add_option("--db.db_max_size",      cfg.database.db_max_size);
    app.add_option("--db.safe_mode",        cfg.database.safe_mode);
    app.add_option("--db.nocow",            cfg.database.nocow,
        "On btrfs, create the UTXO and LMDB stores without copy-on-write (default true).");
    app.add_option("--db.cache_capacity",   cfg.database.cache_capacity);
    app.add_option("--db.prune_keep_blocks", cfg.database.prune_keep_blocks,
        "Keep the block and undo data of this many blocks below the tip and remove older "
        "block files. 0 keeps every block (default); otherwise at least 288.")
        ->check(CLI::Validator([](std::string& text) -> std::string {
            uint32_t value = 0;
            auto const [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (ec != std::errc{} || end != text.data() + text.size()) {
                return "not a number of blocks";
            }
            if (value != 0 && value < kth::database::settings::minimum_prune_keep_blocks) {
                return "a pruning node keeps at least 288 blocks";
            }
            return {};
        }, "0 or >= 288"));

    // [chain]
    app.add_option("--chain.cores",                cfg.chain.cores);
    app.add_option("--chain.priority",             cfg.chain.priority);
    app.add_option("--chain.reorganization_limit", cfg.chain.reorganization_limit);
    app.add_option("--chain.gbt_template_refresh_seconds", cfg.chain.gbt_template_refresh_seconds);
    add_parse_from_list(app, "--chain.checkpoint", cfg.chain.checkpoints,
        "A hash:height checkpoint.");
    app.add_option("--chain.fix_checkpoints", cfg.chain.fix_checkpoints);
    app.add_option("--chain.full_validation", cfg.chain.full_validation);
    app.add_option("--chain.validation_batch_blocks", cfg.chain.validation_batch_blocks,
        "The most fully validated blocks connected per batch, 1..20000 (default 20000).")
        ->check(CLI::Range(1u, 20000u));
    app.add_option("--chain.validation_batch_bytes", cfg.chain.validation_batch_bytes,
        "The most bytes of blocks in a fully validated batch, its first block aside (default 512 MiB; about ten times that in memory at peak).")
        ->check(CLI::Range(uint64_t{1}, uint64_t{1} << 40));

    // [fork]
    app.add_option("--fork.easy_blocks", cfg.chain.easy_blocks);
    app.add_option("--fork.retarget",    cfg.chain.retarget);
    app.add_option("--fork.bip16",       cfg.chain.bip16);
    app.add_option("--fork.bip30",       cfg.chain.bip30);
    app.add_option("--fork.bip34",       cfg.chain.bip34);
    app.add_option("--fork.bip66",       cfg.chain.bip66);
    app.add_option("--fork.bip65",       cfg.chain.bip65);
    app.add_option("--fork.bip90",       cfg.chain.bip90);
    app.add_option("--fork.bip68",       cfg.chain.bip68);
    app.add_option("--fork.bip112",      cfg.chain.bip112);
    app.add_option("--fork.bip113",      cfg.chain.bip113);

#if defined(KTH_CURRENCY_BCH)
    app.add_option("--fork.leibniz_activation_time", cfg.chain.leibniz_activation_time);
    app.add_option("--fork.cantor_activation_time",  cfg.chain.cantor_activation_time);
    // Known to every build: a build without the feature refuses it (see
    // check_hybrid_signatures) rather than ignore it in a configuration file.
    app.add_option("--fork.peano_activation_time", cfg.chain.peano_activation_time,
        "Median time past at which Peano activates. It carries the compound public keys of "
        "CHIP-2026-06, a draft, and needs a build with the option hybrid_signatures; "
        "no network has a date by default.");
    app.add_option("--fork.asert_half_life",         cfg.chain.asert_half_life);
#endif

    // [node]
    // Known to every build: a build without the feature refuses it (see
    // check_bloom_filters) rather than ignore it in a configuration file.
    app.add_option("--node.bloom_filters",         cfg.node.bloom_filters,
        "Serve wallets that load a bloom filter: filterload, filteradd, filterclear and merkleblock "
        "answers. Needs a build with the option bloom_filters, where it is on by default; "
        "off in a build without it.");
    app.add_option("--node.block_latency_seconds", cfg.node.block_latency_seconds);
    app.add_option("--node.notify_limit_hours",    cfg.chain.notify_limit_hours);
    app.add_option("--node.byte_fee_satoshis",     cfg.chain.byte_fee_satoshis);
    app.add_option("--node.sigop_fee_satoshis",    cfg.chain.sigop_fee_satoshis);
    app.add_option("--node.mempool_expiry_hours",  cfg.chain.mempool_expiry_hours);
    app.add_option("--node.mempool_max_mb",        cfg.chain.mempool_max_mb);
    app.add_option("--node.minimum_output_satoshis", cfg.chain.minimum_output_satoshis);
    // General Knuth standardness control. BCHN diagnostics never gate admission.
    app.add_option("--node.acceptnonstdtxn,--acceptnonstdtxn", cfg.chain.accept_non_standard_transactions,
        "Accept transactions failing local Knuth standardness. Consensus is always required.");
#if defined(KTH_CURRENCY_BCH)
    auto& policy = cfg.chain.standardness;
    app.add_option("--node.standardness.maximum_transaction_size", policy.maximum_transaction_size);
    app.add_option("--node.standardness.maximum_scriptsig_size", policy.maximum_scriptsig_size);
    app.add_option("--node.standardness.maximum_output_script_size", policy.maximum_output_script_size);
    app.add_option("--node.standardness.minimum_version", policy.minimum_version);
    app.add_option("--node.standardness.maximum_version", policy.maximum_version);
    app.add_option("--node.standardness.minimum_output_value", policy.minimum_output_value);
    app.add_option("--node.standardness.maximum_datacarrier_bytes", policy.maximum_datacarrier_bytes);
    app.add_option("--node.standardness.require_push_only", policy.require_push_only);
#endif
    // Superseded by the general switch above; refuse it rather than ignore it
    // (the parser tolerates unknown options) so it can never silently do nothing.
    app.add_option_function<std::string>("--node.require_standard_size",
        [](std::string const&) {
            throw CLI::ValidationError("--node.require_standard_size",
                "removed; use --node.acceptnonstdtxn (general standardness switch)");
        }, "Removed; use --node.acceptnonstdtxn.");
#if ! defined(__EMSCRIPTEN__)
    app.add_option("--node.relay_transactions", cfg.network.relay_transactions);
#endif
    app.add_option("--node.refresh_transactions",           cfg.node.refresh_transactions);
    app.add_option("--node.compact_blocks_high_bandwidth",  cfg.node.compact_blocks_high_bandwidth);
    app.add_option("--node.ds_proofs",                      cfg.node.ds_proofs_enabled);
#if defined(KTH_WITH_NEUTRINO) && ! defined(__EMSCRIPTEN__)
    app.add_option("--node.compact_filters",                cfg.node.compact_filters,
        "Serve compact block filters to light wallets: getcfilters, getcfheaders and getcfcheckpt "
        "(default false). Not on a pruning node.");
#endif
    add_enum_option(app, "--node.display",
        cfg.node.display, parse_display_mode,
        "Display mode (tui, log, daemon).");

    // [rpc]
    app.add_option("--rpc.enabled",  cfg.rpc.enabled,
        "Enable the RPC server of the compiled-in backend: JSON-RPC, gRPC or Cap'n Proto (requires a build with RPC support).");
    app.add_option("--rpc.bind",     cfg.rpc.bind,
        "Address the RPC listener binds to (default 127.0.0.1; gRPC and Cap'n Proto accept loopback only).");
    app.add_option("--rpc.port",     cfg.rpc.port,
        "TCP port for the RPC listener (default 8332).");
    app.add_option("--rpc.user",     cfg.rpc.user,
        "RPC user: Basic-Auth (JSON-RPC, gRPC) or login (Cap'n Proto); empty uses the .cookie file.");
    app.add_option("--rpc.password", cfg.rpc.password,
        "RPC password.");
    app.add_option("--rpc.gbt_cache_size", cfg.rpc.gbt_cache_size,
        "getblocktemplatelight jobs to keep cached (default 10).");
    app.add_option("--rpc.gbt_store_time", cfg.rpc.gbt_store_time,
        "Seconds to keep a getblocktemplatelight job (default 3600).");

    // [sv2]
    app.add_option("--sv2.enabled", cfg.sv2.enabled,
        "Enable the Stratum V2 Template Provider, in plaintext unless sv2.noise. Needs a build with the option sv2.");
    app.add_option("--sv2.bind", cfg.sv2.bind,
        "Address the Template Provider binds to (default 127.0.0.1).");
    app.add_option("--sv2.port", cfg.sv2.port,
        "TCP port for the Template Provider (default 8442).");
    // Known to every build: a build without the feature refuses it (see
    // check_sv2) rather than ignore it in a configuration file.
    app.add_option("--sv2.noise", cfg.sv2.noise,
        "Require the Noise handshake and encrypted frames on every connection (default false). "
        "Needs a build with the option sv2.");
#if defined(KTH_WITH_SV2)
    app.add_option("--sv2.static_key_file", cfg.sv2.static_key_file,
        "The provider's 32-byte static secret key, owner-only (default sv2_static_key in the data "
        "directory). Created when absent on a start with sv2.noise; with sv2.certificate_file, only "
        "while there is no certificate that can be read. A relative path is taken from the data "
        "directory.");
    app.add_option("--sv2.authority_key_file", cfg.sv2.authority_key_file,
        "The authority's 32-byte secret key, which signs the provider's certificates (default "
        "sv2_authority_key in the data directory). Created when absent on a start with sv2.noise, "
        "unless sv2.authority_public_key is set: then it must already hold that key. Not read with "
        "sv2.certificate_file. A relative path is taken from the data directory.");
    app.add_option("--sv2.certificate_file", cfg.sv2.certificate_file,
        "A 74-byte certificate for the static key, signed offline with --sv2-sign-certificate; the "
        "authority's secret key then stays off the node (default empty: the node signs its own). "
        "Must be a regular file, not a symbolic link. A relative path is taken from the data "
        "directory.");
    app.add_option("--sv2.authority_public_key", cfg.sv2.authority_public_key,
        "The authority public key (sv2-spec 4.7 encoding): required with sv2.certificate_file; "
        "otherwise sv2.authority_key_file must already hold its secret key.");
    app.add_option("--sv2.certificate_validity_seconds", cfg.sv2.certificate_validity_seconds,
        "Lifetime of the certificates the node signs, and of those --sv2-sign-certificate signs "
        "(default 2592000, 30 days); each also starts an hour before the clock. The node signs one "
        "at start-up and another at the first handshake once less than half of this lifetime is "
        "left.");
    app.add_option("--sv2.mining.enabled", cfg.sv2.mining.enabled,
        "Accept Mining Protocol clients on the Stratum V2 listener.");
    app.add_option("--sv2.mining.address", cfg.sv2.mining.address,
        "cashaddr that solo Mining Protocol coinbases pay (required when mining is enabled).");
    app.add_option("--sv2.mining.open_channel_timeout_seconds", cfg.sv2.mining.open_channel_timeout_seconds,
        "Deadline in seconds for a Mining Protocol connection to open its first channel (default 60).");
    app.add_option("--sv2.jd.enabled", cfg.sv2.jd.enabled,
        "Enable the Stratum V2 Job Declaration client (default false).");
    app.add_option("--sv2.jd.mining_address", cfg.sv2.jd.mining_address,
        "Pool Mining Protocol host:port or [IPv6]:port; an onion address needs net.proxy, "
        "and a .b32.i2p address takes port 0 and needs net.i2psam.");
    app.add_option("--sv2.jd.mining_authority_public_key", cfg.sv2.jd.mining_authority_public_key,
        "Base58Check Noise authority key pinned for the pool Mining Protocol connection.");
    app.add_option("--sv2.jd.jds_address", cfg.sv2.jd.jds_address,
        "Job Declaration Server host:port or [IPv6]:port; an onion address needs net.proxy, "
        "and a .b32.i2p address takes port 0 and needs net.i2psam.");
    app.add_option("--sv2.jd.jds_authority_public_key", cfg.sv2.jd.jds_authority_public_key,
        "Base58Check Noise authority key pinned for the Job Declaration Server.");
    app.add_option("--sv2.jd.user_identity", cfg.sv2.jd.user_identity,
        "Pool account identity (1 to 255 UTF-8 bytes).");
    app.add_option("--sv2.jd.mode", cfg.sv2.jd.mode,
        "Job Declaration mode: coinbase-only or full-template (default coinbase-only).");
    app.add_option("--sv2.jd.response_timeout_seconds", cfg.sv2.jd.response_timeout_seconds,
        "Upstream deadline in seconds for connecting, the Noise handshake and each response, "
        "from 1 to 600 (default 10).");
    app.add_option("--sv2.jd.upstream", cfg.sv2.jd.upstreams,
        "Repeat in priority order: mining-address|mining-key|jds-address|jds-key|identity|mode.")
        ->take_all();
    app.add_option("--sv2.jd.retry_initial_seconds", cfg.sv2.jd.retry_initial_seconds,
        "Initial retry delay, from 1 to 3600 seconds (default 5).");
    app.add_option("--sv2.jd.retry_max_seconds", cfg.sv2.jd.retry_max_seconds,
        "Maximum retry delay, from the initial delay to 3600 seconds (default 300).");
    app.add_option("--sv2.jd.authority_hold_seconds", cfg.sv2.jd.authority_hold_seconds,
        "Noise authentication hold, from 60 to 86400 seconds and at least the maximum retry (default 3600).");
    app.add_option("--sv2.jd.recovery_hold_seconds", cfg.sv2.jd.recovery_hold_seconds,
        "Healthy hold before returning to a higher priority pool, from 1 to 3600 seconds (default 60).");
    app.add_option("--sv2.jd.probe_interval_seconds", cfg.sv2.jd.probe_interval_seconds,
        "Background probe spacing, from 1 to 600 seconds (default 10).");
    app.add_option("--sv2.jd.max_latency_milliseconds", cfg.sv2.jd.max_latency_milliseconds,
        "Maximum upstream response latency, from 1 to 600000 milliseconds (default 5000).");
    app.add_option("--sv2.jd.max_stale_percent", cfg.sv2.jd.max_stale_percent,
        "Maximum stale share percentage, from 1 to 100 (default 20).");
    app.add_option("--sv2.jd.max_reject_percent", cfg.sv2.jd.max_reject_percent,
        "Maximum rejected share percentage, from 1 to 100 (default 10).");
    app.add_option("--sv2.jd.health_window", cfg.sv2.jd.health_window,
        "Share results per health window, from 1 to 1024 (default 20).");
#endif
}

// Read KTH_* env vars once and, for the subset of names that map to CLI11
// options, seed CLI11's internal store. We only need `KTH_CONFIG`
// historically — keep the same behavior.
void apply_environment(configuration& cfg) {
    if (auto const* env_config = std::getenv(KTH_ENVIRONMENT_VARIABLE_PREFIX KTH_CONFIG_VARIABLE);
        env_config != nullptr && *env_config != '\0') {
        // Command-line --config wins over env. Only overwrite if unset.
        if (cfg.file.empty()) {
            cfg.file = env_config;
        }
    }
}

#if defined(KTH_WITH_SV2)
struct flat_config : CLI::ConfigBase {
    std::vector<CLI::ConfigItem> from_config(std::istream& input) const override {
        auto parsed = CLI::ConfigBase::from_config(input);
        std::vector<CLI::ConfigItem> result;
        std::optional<size_t> upstream;
        for (auto& item : parsed) {
            if (item.parents.empty() && item.name == "sv2.jd.upstream") {
                // CLI11 otherwise ignores repeated keys separated by another
                // setting. Only this ordered list needs them combined.
                if (upstream) {
                    auto& first = result[*upstream];
                    first.inputs.insert(first.inputs.end(), item.inputs.begin(), item.inputs.end());
                    first.multiline = first.multiline || item.multiline;
                    continue;
                }
                upstream = result.size();
            }
            result.push_back(std::move(item));
        }
        return result;
    }
};
#endif

// Rebuild derived checkpoint fields after parsing, so full validation keeps
// both built-in and configured header anchors. Legacy optimized-mode derivation
// is left unchanged by this option.
void finalize_checkpoints(blockchain::settings& chain) {
    if (chain.full_validation) {
        chain.derive_checkpoints();
    }
}

// Load a config file into `app`. KTH config files use flat, dotted keys
// (`network.inbound_port = 8433`) that map one-to-one to the options registered
// by add_settings. CLI11 treats a `.` in a config key as subcommand nesting by
// default, which would look for a non-existent `network` subcommand; we disable
// that so the whole key binds to the matching `--network.inbound_port` option.
// The loader option name is distinct from `--config,-c` (already registered by
// add_command_options) to avoid an OptionAlreadyAdded clash.
void set_flat_config(CLI::App& app, std::filesystem::path const& config_path) {
#if defined(KTH_WITH_SV2)
    app.config_formatter(std::make_shared<flat_config>());
#endif
    // '\x1f' (unit separator) never appears in an option name or value, so
    // section splitting is effectively turned off.
    app.get_config_formatter_base()->parentSeparator('\x1f');
    app.set_config("--config_file_loader", config_path.string());
}

// Preserve the historical non-BCH configuration restriction. BCH uses the
// independent Knuth policy and can disable it without relaxing consensus.
// A filter header chains back to the first block, and a filter is built from
// its block: a node that removes old blocks can serve neither.
bool check_compact_filters(configuration const& cfg, std::ostream& error) {
    if (cfg.node.compact_filters && cfg.database.prune_keep_blocks != 0) {
        error << "Error: node.compact_filters is not allowed on a pruning node "
                 "(db.prune_keep_blocks); it needs every block." << std::endl;
        return false;
    }
    return true;
}

// A build without the feature has no Template Provider, so it does not start
// as if it listened, nor take sv2.noise as if it encrypted anything. With
// the feature, the Noise settings that need no file are refused here, before
// the node starts anything; the keys and the certificate are read before the
// chain starts (full_node::start).
bool check_sv2([[maybe_unused]] configuration const& cfg, [[maybe_unused]] std::ostream& error) {
#if ! defined(KTH_WITH_SV2)
    if (cfg.sv2.enabled) {
        error << "Error: sv2.enabled needs a build with the option sv2." << std::endl;
        return false;
    }
    if (cfg.sv2.noise) {
        error << "Error: sv2.noise needs a build with the option sv2." << std::endl;
        return false;
    }
#else
    if (cfg.sv2.enabled && cfg.sv2.noise) {
        auto const checked = sv2::check_noise_settings(cfg.sv2);
        if ( ! checked) {
            error << "Error: " << checked.error() << "." << std::endl;
            return false;
        }
    }
#endif
    return true;
}

// A node given a date for Peano was asked to follow a chain with the hybrid
// signatures, all that Peano carries so far. A build that cannot validate
// that chain refuses to start rather than follow another one: a build
// without the feature, and a build that validates scripts with the consensus
// library, which does not know a compound key.
bool check_hybrid_signatures(configuration const& cfg, std::ostream& error) {
    auto const refusal = peano_date_refusal(cfg);
    if ( ! refusal.empty()) {
        error << "Error: " << refusal << std::endl;
        return false;
    }
    return true;
}

// A build without the feature does not serve bloom filters, so it does not
// start as if it did.
bool check_bloom_filters([[maybe_unused]] configuration const& cfg, [[maybe_unused]] std::ostream& error) {
#if ! defined(KTH_WITH_BLOOM_FILTERS)
    if (cfg.node.bloom_filters) {
        error << "Error: node.bloom_filters needs a build with the option bloom_filters." << std::endl;
        return false;
    }
#endif
    return true;
}

// A node given a proxy was asked not to connect directly. A build without the
// feature cannot use one, so it refuses to start: going on would connect
// directly and show every peer the address the proxy was there to hide.
bool check_proxy([[maybe_unused]] configuration const& cfg, [[maybe_unused]] std::ostream& error) {
// A WebAssembly build has no network settings: it makes no connections of its own.
#if ! defined(__EMSCRIPTEN__)
#if ! defined(KTH_WITH_SOCKS5)
    if ( ! cfg.network.proxy.empty()) {
        error << "Error: net.proxy needs a build with the option socks5; "
                 "this one would connect directly." << std::endl;
        return false;
    }
#endif
    // WebSocket discovery resolves, with the system's resolver, the names its
    // peers announce. Behind a proxy that is a lookup no proxy carries, of a
    // name a peer chose.
    if ( ! cfg.network.proxy.empty() && cfg.network.ws_discovery) {
        error << "Error: net.ws_discovery is not allowed with net.proxy; "
                 "it resolves names without the proxy." << std::endl;
        return false;
    }
#endif // ! defined(__EMSCRIPTEN__)
    return true;
}

bool check_standardness_policy([[maybe_unused]] configuration const& cfg, [[maybe_unused]] std::ostream& error) {
#if !defined(KTH_CURRENCY_BCH)
    if (cfg.net == domain::config::network::mainnet && cfg.chain.accept_non_standard_transactions) {
        error << "Error: acceptnonstdtxn is not allowed on mainnet; "
                 "standardness policy cannot be disabled on the main network." << std::endl;
        return false;
    }
#endif
    return true;
}

bool check_i2p_bridge([[maybe_unused]] configuration const& cfg, [[maybe_unused]] std::ostream& error) {
#if ! defined(__EMSCRIPTEN__)
    if (cfg.network.i2psam.empty()) {
        return true;
    }
#if ! defined(KTH_WITH_I2P)
    // A build without the feature has no SAM client. Taking the setting and
    // going on would leave the node without the I2P peers it was asked for.
    error << "Error: net.i2psam needs a build with the option i2p." << std::endl;
    return false;
#else
    // The same check the node makes its session with.
    if ( ! network::sam_bridge_endpoint(cfg.network.i2psam)) {
        error << "Error: net.i2psam requires a numeric IP and nonzero port." << std::endl;
        return false;
    }
#endif
#endif
    return true;
}

} // namespace

// -----------------------------------------------------------------------------

parser::parser(configuration const& defaults)
    : configured(defaults)
{}

parser::parser(domain::config::network context)
    : configured(context)
{
    set_default_configuration();
}

void parser::set_default_configuration() {
    using serve = domain::message::version::service;

#if ! defined(__EMSCRIPTEN__)
    configured.network.inbound_connections = 8;
    configured.network.rotation_size = 10000000;
    // Headers-first sync allows parallel block downloads from multiple peers.
    // 2026-02-02: Increased from 8 to 32 for better sync performance.
    configured.network.outbound_connections = 32;
    configured.network.host_pool_capacity = 1000;
    configured.network.services = serve::node_network;
#endif
}

bool parser::parse(int argc, char const* argv[], std::ostream& error) {
    CLI::App app{"kth node"};
    app.allow_config_extras();

    add_command_options(app, configured);
    add_settings(app, configured);

    try {
        app.parse(argc, argv);
    } catch (CLI::ParseError const& e) {
        error << "Error: " << e.what() << std::endl;
        return e.get_exit_code() == 0;
    }

    apply_environment(configured);

    // Metadata-only flags short-circuit the rest.
    bool const meta_flag_set = configured.version || configured.settings || configured.help;

    if ( ! meta_flag_set) {
        // Rebuild the settings tree with the freshly-parsed network so the
        // subsequent config-file load overrides the network defaults.
        auto rebuild_defaults = [&] {
            configuration merged{configured.net};
            merged.file = configured.file;
            merged.help = configured.help;
            merged.settings = configured.settings;
            merged.version = configured.version;
            merged.sv2_sign_certificate = configured.sv2_sign_certificate;
#if ! defined(KTH_DB_READONLY)
            merged.initchain = configured.initchain;
            merged.init_and_run = configured.init_and_run;
            merged.compact_utxo = configured.compact_utxo;
#endif
            configured = std::move(merged);
            set_default_configuration();
        };
        rebuild_defaults();

        auto const config_path = configured.file;
        if ( ! config_path.empty()) {
            std::error_code ec;
            if ( ! std::filesystem::exists(config_path, ec)) {
                spdlog::error("[node] Config file provided does not exist.");
                return false;
            }

            // Parse CLI and file together: CLI11 selects the winning network
            // and preserves command-line priority over file settings.
            auto const initial_network = configured.net;
            auto load = [&] {
                CLI::App app2{"kth node"};
                app2.allow_config_extras();
                add_command_options(app2, configured);
                add_settings(app2, configured);
                try {
                    set_flat_config(app2, config_path);
                    app2.parse(argc, argv);
                } catch (CLI::ParseError const& e) {
                    error << "Error: " << e.what() << std::endl;
                    return e.get_exit_code() == 0;
                }
                return true;
            };
            if ( ! load()) {
                return false;
            }
            if (configured.net != initial_network) {
                rebuild_defaults();
                if ( ! load()) {
                    return false;
                }
            }
        } else {
            // No config file used — clear the field so downstream code can
            // detect "used defaults".
            configured.file.clear();
            CLI::App app2{"kth node"};
            app2.allow_config_extras();
            add_command_options(app2, configured);
            add_settings(app2, configured);
            try {
                app2.parse(argc, argv);
            } catch (CLI::ParseError const& e) {
                error << "Error: " << e.what() << std::endl;
                return e.get_exit_code() == 0;
            }
        }

        if ( ! check_standardness_policy(configured, error) || ! check_compact_filters(configured, error)
            || ! check_proxy(configured, error) || ! check_i2p_bridge(configured, error)
            || ! check_bloom_filters(configured, error) || ! check_sv2(configured, error)
            || ! check_hybrid_signatures(configured, error)) {
            return false;
        }

#if ! defined(__EMSCRIPTEN__)
        if (configured.chain.fix_checkpoints) {
            domain::config::fix_checkpoints(configured.net, configured.chain.checkpoints);
        }
#endif
        finalize_checkpoints(configured.chain);
    }

    return true;
}

std::string parser::help_text(std::string const& application,
                              std::string const& description) const {
    CLI::App app{description, application};
    // Build against a throwaway config: we only need the option set for
    // rendering help, not for actual assignment.
    auto cfg_copy = configured;
    add_command_options(app, cfg_copy);
    add_settings(app, cfg_copy);
    return app.help();
}

std::string parser::settings_text() const {
    CLI::App app{"", "kth"};
    auto cfg_copy = configured;
    add_command_options(app, cfg_copy);
    add_settings(app, cfg_copy);
    // Emit flat dotted keys (network.inbound_port=...) to match the loader.
    app.get_config_formatter_base()->parentSeparator('\x1f');
    return app.config_to_str(true, true);
}

bool parser::parse_from_file(kth::path const& config_path, std::ostream& error) {
    std::error_code ec;
    if ( ! std::filesystem::exists(config_path, ec)) {
        error << "Config file provided does not exist." << std::endl;
        return false;
    }

    configured.file = config_path;

    auto const initial_network = configured.net;
    auto load = [&]() {
        CLI::App app{"kth node"};
        app.allow_config_extras();
        add_command_options(app, configured);
        add_settings(app, configured);

        try {
            set_flat_config(app, config_path);
            char const* const app_argv[] = {"kth"};
            app.parse(1, app_argv);
        } catch (CLI::ParseError const& e) {
            error << "Error: " << e.what() << std::endl;
            return e.get_exit_code() == 0;
        }
        return true;
    };
    if ( ! load()) {
        return false;
    }
    if (configured.net != initial_network) {
        // The first pass selects the file's network. Rebuild all derived
        // defaults, then replay the same file so explicit settings still win.
        configured = configuration{configured.net};
        configured.file = config_path;
        set_default_configuration();
        if ( ! load()) {
            return false;
        }
    }

    if ( ! check_standardness_policy(configured, error) || ! check_compact_filters(configured, error)
            || ! check_proxy(configured, error) || ! check_i2p_bridge(configured, error)
            || ! check_bloom_filters(configured, error) || ! check_sv2(configured, error)
            || ! check_hybrid_signatures(configured, error)) {
        return false;
    }

#if ! defined(__EMSCRIPTEN__)
    if (configured.chain.fix_checkpoints) {
        domain::config::fix_checkpoints(configured.net, configured.chain.checkpoints);
    }
#endif
    finalize_checkpoints(configured.chain);

    return true;
}

} // namespace kth::node
