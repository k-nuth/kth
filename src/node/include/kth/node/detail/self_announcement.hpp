// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_DETAIL_SELF_ANNOUNCEMENT_HPP_
#define KTH_NODE_DETAIL_SELF_ANNOUNCEMENT_HPP_

#include <chrono>
#include <cstdint>
#include <optional>

#include <kth/infrastructure.hpp>
#include <kth/network/settings.hpp>

namespace kth::node::detail {

/// The address this node gives one TCP peer as its own, or none.
///
/// A configured `self` is the address. Without one it is the address the peer
/// reported seeing this node at, in its `version`, with the port this node
/// listens on: the peer's end of an outbound connection is not that port. A
/// peer at an address that cannot be routed says nothing about how the network
/// reaches this node, so its report is not taken. Each peer is given only what
/// it reported itself, so a false report reaches nobody else.
///
/// There is no address to give while this node accepts no inbound connection,
/// or dials through a proxy.
[[nodiscard]]
inline std::optional<infrastructure::message::network_address> announced_address(
        network::settings const& config,
        infrastructure::message::network_address const& peer_address,
        infrastructure::message::network_address const& seen_by_peer,
        uint32_t now) {
    if (config.inbound_port == 0 || ! config.proxy.empty()) {
        return std::nullopt;
    }

    auto address = config.self.to_network_address();
    if ( ! address.is_routable()) {
        if ( ! peer_address.is_routable()) {
            return std::nullopt;
        }
        address = seen_by_peer;
        address.set_port(config.inbound_port);
        if ( ! address.is_routable()) {
            return std::nullopt;
        }
    }

    address.set_services(config.services);
    address.set_timestamp(now);
    return address;
}

/// When this node's address is next due to one peer: at once as the session
/// starts, then once a day, so the peer's record of it does not age out while
/// the session lasts. One peer's read loop owns one of these.
struct self_announcement_schedule {
    using clock = std::chrono::steady_clock;

    static constexpr std::chrono::hours refresh_interval{24};

    [[nodiscard]]
    bool due(clock::time_point now) const noexcept {
        return now >= next_;
    }

    void sent(clock::time_point now) noexcept {
        next_ = now + refresh_interval;
    }

private:
    clock::time_point next_{};
};

} // namespace kth::node::detail

#endif // KTH_NODE_DETAIL_SELF_ANNOUNCEMENT_HPP_
