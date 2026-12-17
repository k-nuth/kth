// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <chrono>

#include <kth/node/detail/self_announcement.hpp>

using namespace kth;
using namespace std::chrono_literals;
using kth::node::detail::announced_address;
using kth::node::detail::self_announcement_schedule;

namespace {

uint32_t const now = 1'800'000'000;

infrastructure::message::network_address address_of(std::string const& ip, uint16_t port) {
    auto const parsed = infrastructure::config::authority::parse_from(ip, port);
    REQUIRE(parsed);
    return parsed->to_network_address();
}

network::settings listening_node() {
    network::settings config(domain::config::network::mainnet);
    config.inbound_port = 8333;
    config.services = domain::message::version::service::node_network;
    return config;
}

// A peer on the public network, and what it reports: this node at a public
// address, on the port of this node's end of the connection.
struct public_network {
    infrastructure::message::network_address peer = address_of("9.9.9.9", 8333);
    infrastructure::message::network_address seen = address_of("8.8.4.4", 51234);
};

} // namespace

TEST_CASE("self announcement: a configured address is the one announced", "[node][self_announcement]") {
    auto const [public_peer, seen] = public_network{};
    auto config = listening_node();
    auto const self = infrastructure::config::authority::parse_from("8.8.8.8", 9000);
    REQUIRE(self);
    config.self = *self;

    auto const announced = announced_address(config, public_peer, seen, now);
    REQUIRE(announced);
    CHECK(announced->ip() == self->ip());
    CHECK(announced->port() == 9000);
    CHECK(announced->services() == config.services);
    CHECK(announced->timestamp() == now);

    // Whatever the peer is and reports.
    auto const local_peer = address_of("127.0.0.1", 8333);
    auto const nothing = address_of("0.0.0.0", 0);
    REQUIRE(announced_address(config, local_peer, nothing, now));
    CHECK(announced_address(config, local_peer, nothing, now)->ip() == self->ip());
}

TEST_CASE("self announcement: without a configured address, a peer is given the one it reports",
          "[node][self_announcement]") {
    auto const [public_peer, seen] = public_network{};
    auto const config = listening_node();

    auto const announced = announced_address(config, public_peer, seen, now);
    REQUIRE(announced);
    CHECK(announced->ip() == seen.ip());
    // The port this node listens on, not the one the peer saw.
    CHECK(announced->port() == config.inbound_port);
    CHECK(announced->services() == config.services);
    CHECK(announced->timestamp() == now);
}

TEST_CASE("self announcement: a report that says nothing about the public network is not taken",
          "[node][self_announcement]") {
    auto const [public_peer, seen] = public_network{};
    auto const config = listening_node();

    // From a peer that is not on the public network,
    CHECK_FALSE(announced_address(config, address_of("127.0.0.1", 8333), seen, now));
    CHECK_FALSE(announced_address(config, address_of("192.168.1.20", 8333), seen, now));
    // or of an address that is not.
    CHECK_FALSE(announced_address(config, public_peer, address_of("10.0.0.5", 51234), now));
    CHECK_FALSE(announced_address(config, public_peer, address_of("127.0.0.1", 51234), now));
    CHECK_FALSE(announced_address(config, public_peer, address_of("0.0.0.0", 0), now));
}

TEST_CASE("self announcement: a node that cannot be dialed announces nothing", "[node][self_announcement]") {
    auto const [public_peer, seen] = public_network{};
    auto const self = infrastructure::config::authority::parse_from("8.8.8.8", 9000);
    REQUIRE(self);

    SECTION("no inbound connections") {
        auto config = listening_node();
        config.inbound_port = 0;
        CHECK_FALSE(announced_address(config, public_peer, seen, now));
        config.self = *self;
        CHECK_FALSE(announced_address(config, public_peer, seen, now));
    }

    SECTION("outbound connections through a proxy") {
        auto config = listening_node();
        config.proxy = "127.0.0.1:9050";
        CHECK_FALSE(announced_address(config, public_peer, seen, now));
        config.self = *self;
        CHECK_FALSE(announced_address(config, public_peer, seen, now));
    }

    SECTION("a configured address that is not public is no address") {
        auto config = listening_node();
        auto const private_self = infrastructure::config::authority::parse_from("192.168.1.10", 8333);
        REQUIRE(private_self);
        config.self = *private_self;
        // The peer's report stands in for it.
        auto const announced = announced_address(config, public_peer, seen, now);
        REQUIRE(announced);
        CHECK(announced->ip() == seen.ip());
    }
}

TEST_CASE("self announcement: due as the session starts, then once a day", "[node][self_announcement]") {
    self_announcement_schedule schedule;
    self_announcement_schedule::clock::time_point const t0{1h};

    CHECK(schedule.due(t0));
    schedule.sent(t0);
    CHECK_FALSE(schedule.due(t0));
    CHECK_FALSE(schedule.due(t0 + 24h - 1s));
    CHECK(schedule.due(t0 + 24h));

    schedule.sent(t0 + 25h);
    CHECK_FALSE(schedule.due(t0 + 48h));
    CHECK(schedule.due(t0 + 49h));
}
