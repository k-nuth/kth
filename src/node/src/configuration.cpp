// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/configuration.hpp>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include <kth/blockchain.hpp>
#if ! defined(__EMSCRIPTEN__)
#include <kth/network.hpp>
#endif
#if defined(KTH_WITH_ZMQ)
#include <kth/node/zmq/notifications.hpp>
#else
#include <fmt/format.h>
#endif

namespace kth::node {

// Construct with defaults derived from given context.
configuration::configuration(domain::config::network net)
    : help(false)
#if ! defined(KTH_DB_READONLY)
    , initchain(false)
    , init_and_run(false)
    , compact_utxo(false)
#endif
    , settings(false)
    , version(false)
    , net(net)
    , node(net)
    , chain(net)
    , database(net)
#if ! defined(__EMSCRIPTEN__)
    , network(net)
#endif
{}

std::string_view peano_date_refusal([[maybe_unused]] configuration const& cfg) {
#if defined(KTH_CURRENCY_BCH)
    [[maybe_unused]] auto const dated = cfg.chain.peano_activation_time != std::to_underlying(bch_peano_activation_time);
#if ! defined(KTH_WITH_HYBRID_SIGNATURES)
    if (dated) {
        return "fork.peano_activation_time needs a build with the option hybrid_signatures.";
    }
#endif
#endif
    return {};
}

std::string zmq_refusal(zmq_settings const& settings) {
#if defined(KTH_WITH_ZMQ)
    auto const planned = zmq::endpoints(settings);
    if ( ! planned) {
        return planned.error();
    }
#else
    // In the order the build with the feature reads them.
    std::pair<std::string_view, std::string const&> const addresses[]{
        {"zmq.pubhashblock", settings.pubhashblock},
        {"zmq.pubhashtx", settings.pubhashtx},
        {"zmq.pubrawblock", settings.pubrawblock},
        {"zmq.pubrawtx", settings.pubrawtx}};
    for (auto const& [setting, address] : addresses) {
        if ( ! address.empty()) {
            return fmt::format("{} needs a build with the option zmq.", setting);
        }
    }
#endif
    return {};
}

} // namespace kth::node
