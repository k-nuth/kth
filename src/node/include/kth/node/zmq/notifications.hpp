// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_ZMQ_NOTIFICATIONS_HPP
#define KTH_NODE_ZMQ_NOTIFICATIONS_HPP

#include <kth/node/zmq/feature.hpp>

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include <kth/node/settings.hpp>

// Which notifications the settings ask for, and where each is published.

namespace kth::node::zmq {

// The topics of BCHN that this node has a source for, in the order BCHN sets
// up its notifiers: a std::map by option name (src/zmq/
// zmqnotificationinterface.cpp, CZMQNotificationInterface::Create, at v29.2.0,
// 07576013). It is the order getzmqnotifications lists them in, and the order
// one event reaches them: hashblock before rawblock, hashtx before rawtx.
//
// BCHN's hashds and rawds are left out: they publish a transaction a
// double-spend proof names, and this node neither receives proofs from its
// peers nor makes them.
enum class topic : uint8_t {
    hashblock,
    hashtx,
    rawblock,
    rawtx,
};

inline constexpr std::array<topic, 4> topics{
    topic::hashblock, topic::hashtx, topic::rawblock, topic::rawtx};

// The topic as it is sent, the first frame of each of its messages.
[[nodiscard]]
std::string_view name(topic value);

// One topic with an address, as getzmqnotifications lists it.
struct notification {
    topic kind;
    // As configured: tcp://host:port.
    std::string address;
    uint32_t hwm;
};

// One address to listen on, with the topics published there.
struct endpoint {
    // As configured, shared by every topic published there.
    std::string address;
    // The address to bind, numeric: 0.0.0.0 for "*".
    std::string host;
    // Zero for one the system assigns.
    uint16_t port;
    // The messages queued for one of its subscribers before the next ones are
    // dropped for it.
    uint32_t hwm;
    std::vector<topic> topics;
};

// The topics with an address, in the order above.
[[nodiscard]]
std::vector<notification> notifications(zmq_settings const& settings);

// Where the topics are published, one endpoint per distinct address in the
// order its first topic comes, or why the settings cannot be served:
// - an address that is not tcp://host:port, with a host that is "*", an IPv4
//   address or an IPv6 address in brackets, and a port from 0 to 65535. BCHN
//   passes the address to libzmq, which also binds ipc:// and other
//   transports, and network interfaces by name; this node does not;
// - a high water mark of zero, which libzmq takes as no limit at all;
// - topics on one address with different high water marks. A socket of
//   Bitcoin Core has one, taken from whichever of its topics is set up first.
[[nodiscard]]
std::expected<std::vector<endpoint>, std::string> endpoints(zmq_settings const& settings);

} // namespace kth::node::zmq

#endif // KTH_NODE_ZMQ_NOTIFICATIONS_HPP
