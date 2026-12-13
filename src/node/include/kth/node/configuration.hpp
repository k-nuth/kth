// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_CONFIGURATION_HPP
#define KTH_NODE_CONFIGURATION_HPP

#include <filesystem>
#include <string>
#include <string_view>

#include <kth/blockchain.hpp>

#if ! defined(__EMSCRIPTEN__)
#include <kth/network.hpp>
#endif

#include <kth/node/define.hpp>
#include <kth/node/settings.hpp>

// Not localizable.
#define KTH_HELP_VARIABLE "help"
#define KTH_SETTINGS_VARIABLE "settings"
#define KTH_VERSION_VARIABLE "version"

// This must be lower case but the env var part can be any case.
#define KTH_CONFIG_VARIABLE "config"
#define KTH_NETWORK_VARIABLE "network"

// This must match the case of the env var.
#define KTH_ENVIRONMENT_VARIABLE_PREFIX "KTH_"


namespace kth::node {

/// Full node configuration, thread safe.
struct KND_API configuration {
    configuration(domain::config::network net);
    configuration(configuration const& other) = default;

    /// Options.
    bool help;

#if ! defined(KTH_DB_READONLY)
    bool initchain;
    bool init_and_run;
    bool compact_utxo;
#endif

    bool settings;
    bool version;
    domain::config::network net = domain::config::network::mainnet;

    /// Options and environment vars.
    kth::path file;

    /// Settings.
    node::settings node;
    node::rpc_settings rpc;
    node::sv2_settings sv2;
    node::zmq_settings zmq;
    blockchain::settings chain;
    database::settings database;
#if ! defined(__EMSCRIPTEN__)
    network::settings network;
#endif
};

/// A date for Peano asks the node to follow a chain with the hybrid
/// signatures, all that Peano carries so far. Why this build cannot validate
/// that chain: it was built without the feature. Empty when it can, and when
/// the settings carry no date.
[[nodiscard]]
KND_API std::string_view peano_date_refusal(configuration const& cfg);

/// Why this build cannot publish the ZeroMQ notifications `settings` ask for:
/// it was built without the feature, or an address or a high water mark
/// cannot be served. Empty when it can, and when no topic has an address.
[[nodiscard]]
KND_API std::string zmq_refusal(zmq_settings const& settings);

} // namespace kth::node

#endif
