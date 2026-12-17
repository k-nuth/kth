// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/zmq/notifications.hpp>

#include <algorithm>
#include <charconv>
#include <system_error>

#include <asio/ip/address.hpp>
#include <fmt/format.h>

namespace kth::node::zmq {

namespace {

struct topic_setting {
    std::string_view setting;
    std::string const& address;
    uint32_t hwm;
};

topic_setting setting_of(zmq_settings const& settings, topic value) {
    switch (value) {
        case topic::hashblock: return {"zmq.pubhashblock", settings.pubhashblock, settings.pubhashblockhwm};
        case topic::hashtx: return {"zmq.pubhashtx", settings.pubhashtx, settings.pubhashtxhwm};
        case topic::rawblock: return {"zmq.pubrawblock", settings.pubrawblock, settings.pubrawblockhwm};
        case topic::rawtx: return {"zmq.pubrawtx", settings.pubrawtx, settings.pubrawtxhwm};
    }
    return {"zmq.pubrawtx", settings.pubrawtx, settings.pubrawtxhwm};
}

struct bound_address {
    std::string host;
    uint16_t port;
};

std::expected<bound_address, std::string> parse_address(std::string_view setting,
    std::string const& address) {

    constexpr std::string_view scheme = "tcp://";
    auto const refuse = [&](std::string_view why) {
        return std::unexpected(fmt::format("{}: '{}' {}; an address looks like "
            "tcp://127.0.0.1:28332.", setting, address, why));
    };
    if ( ! std::string_view{address}.starts_with(scheme)) {
        return refuse("is not a tcp:// address, the only transport this node publishes on");
    }
    auto const rest = std::string_view{address}.substr(scheme.size());
    auto const colon = rest.rfind(':');
    if (colon == std::string_view::npos) {
        return refuse("has no port");
    }
    auto const host = rest.substr(0, colon);
    auto const port_text = rest.substr(colon + 1);

    std::string numeric;
    std::error_code ec;
    if (host == "*") {
        numeric = "0.0.0.0";
    } else if (host.size() > 2 && host.front() == '[' && host.back() == ']') {
        numeric = std::string{host.substr(1, host.size() - 2)};
        (void)::asio::ip::make_address_v6(numeric, ec);
    } else {
        numeric = std::string{host};
        (void)::asio::ip::make_address_v4(numeric, ec);
    }
    if (ec) {
        return refuse("does not name a host as *, an IPv4 address or an IPv6 address in brackets");
    }

    uint32_t port = 0;
    auto const [end, error] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
    if (port_text.empty() || error != std::errc{} || end != port_text.data() + port_text.size()
            || port > 65535) {
        return refuse("does not end in a port from 0 to 65535");
    }
    return bound_address{std::move(numeric), uint16_t(port)};
}

} // namespace

std::string_view name(topic value) {
    switch (value) {
        case topic::hashblock: return "hashblock";
        case topic::hashtx: return "hashtx";
        case topic::rawblock: return "rawblock";
        case topic::rawtx: return "rawtx";
    }
    return "rawtx";
}

std::vector<notification> notifications(zmq_settings const& settings) {
    std::vector<notification> result;
    for (auto const kind : topics) {
        auto const configured = setting_of(settings, kind);
        if ( ! configured.address.empty()) {
            result.push_back({kind, configured.address, configured.hwm});
        }
    }
    return result;
}

std::expected<std::vector<endpoint>, std::string> endpoints(zmq_settings const& settings) {
    std::vector<endpoint> result;
    for (auto const& item : notifications(settings)) {
        auto const configured = setting_of(settings, item.kind);
        auto bound = parse_address(configured.setting, item.address);
        if ( ! bound) {
            return std::unexpected(std::move(bound.error()));
        }
        if (item.hwm == 0) {
            return std::unexpected(fmt::format("{}hwm: 0 is no limit at all in libzmq; give the "
                "number of messages to queue for a subscriber (default {}).",
                configured.setting, zmq_settings::default_hwm));
        }
        auto const shared = std::find_if(result.begin(), result.end(),
            [&](endpoint const& known) { return known.address == item.address; });
        if (shared == result.end()) {
            result.push_back({item.address, std::move(bound->host), bound->port, item.hwm, {item.kind}});
            continue;
        }
        if (shared->hwm != item.hwm) {
            auto const first = setting_of(settings, shared->topics.front());
            return std::unexpected(fmt::format("{}hwm ({}) and {}hwm ({}) differ, and both topics "
                "are published on {}: one address has one high water mark.",
                first.setting, shared->hwm, configured.setting, item.hwm, item.address));
        }
        shared->topics.push_back(item.kind);
    }
    return result;
}

} // namespace kth::node::zmq
