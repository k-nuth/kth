// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_ZMQ_ZMTP_HPP
#define KTH_NODE_ZMQ_ZMTP_HPP

#include <kth/node/zmq/feature.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include <kth/infrastructure/utility/data.hpp>

// ZMTP 3.0 (rfc.zeromq.org/spec/23): what a PUB socket with the NULL security
// mechanism reads and writes. The greeting, the frames, the READY and ERROR
// commands, and the subscriptions its SUB and XSUB peers send. Nothing here
// touches a socket, so each rule is tested on bytes.

namespace kth::node::zmq::zmtp {

// A greeting is always 64 octets (spec 23, "Greeting").
inline constexpr size_t greeting_size = 64;

// Frame flags (spec 23, "Framing"). Bits 7 to 3 are reserved and must be zero.
inline constexpr uint8_t flag_more = 0x01;
inline constexpr uint8_t flag_long = 0x02;
inline constexpr uint8_t flag_command = 0x04;
inline constexpr uint8_t flags_reserved = 0xf8;

// A short frame's body is at most 255 octets; a longer one is a long frame.
inline constexpr size_t short_frame_max = 255;

// The greeting this publisher sends: version 3.0, the NULL mechanism, and
// as-server zero, which the NULL mechanism requires.
[[nodiscard]]
std::array<uint8_t, greeting_size> greeting();

// Whether a peer's greeting opens a connection this publisher can serve: the
// signature, a major version of 3 or more (a peer must accept a higher
// version), and the NULL mechanism, the one this publisher sent (a peer whose
// mechanism differs must close). The padding and the filler mean nothing, and
// as-server is not read. The error says why not.
[[nodiscard]]
std::expected<void, std::string_view> check_greeting(std::span<uint8_t const, greeting_size> peer);

// The flags and body size of a frame.
struct frame_header {
    uint8_t flags = 0;
    uint64_t size = 0;

    [[nodiscard]] bool more() const { return (flags & flag_more) != 0; }
    [[nodiscard]] bool command() const { return (flags & flag_command) != 0; }
};

// How many octets the header of a frame takes, from its flags: 2 for a short
// frame (flags and a 1-octet size), 9 for a long one (an 8-octet size).
[[nodiscard]]
size_t header_size(uint8_t flags);

// A frame header, from exactly header_size(flags) octets. Refused: a reserved
// bit set, MORE on a command, and a long size above 2^63 - 1, the largest the
// spec allows.
[[nodiscard]]
std::expected<frame_header, std::string_view> read_header(byte_span bytes);

// A command's name and data (spec 23, "Commands").
struct command {
    std::string_view name;
    byte_span data;
};

// The command a command frame's body holds. Refused: a body without its name.
[[nodiscard]]
std::expected<command, std::string_view> read_command(byte_span body);

// The READY command of a socket of `socket_type`, as a complete frame. It
// carries the one property ZMTP asks a sender to give, Socket-Type.
[[nodiscard]]
data_chunk ready(std::string_view socket_type);

// The ERROR command with `reason`, as a complete frame. Longer reasons are cut
// at 255 octets, the most the command carries.
[[nodiscard]]
data_chunk error(std::string_view reason);

// The value of the Socket-Type property of a READY's metadata. Property names
// are compared without case (spec 23, "Connection Metadata"). Refused:
// metadata that does not parse, and metadata without Socket-Type.
[[nodiscard]]
std::expected<std::string_view, std::string_view> socket_type(byte_span metadata);

// Whether a PUB socket serves a peer of `socket_type`: a SUB or an XSUB, the
// two the table of valid combinations pairs with PUB (spec 23).
[[nodiscard]]
bool subscriber(std::string_view socket_type);

// A subscription, or its cancellation.
struct subscription {
    bool subscribe = false;
    byte_span prefix;
};

// The subscription the first frame of a message carries: 0x01 and the prefix
// subscribes, 0x00 and the prefix cancels (spec 23, "The Publish-Subscribe
// Pattern"). nullopt for any other frame, which a PUB socket ignores.
[[nodiscard]]
std::optional<subscription> from_message(byte_span frame);

// The subscription a SUBSCRIBE or CANCEL command carries, the commands ZMTP
// 3.1 (rfc.zeromq.org/spec/37) uses in place of those messages. nullopt for
// any other command.
[[nodiscard]]
std::optional<subscription> from_command(command const& value);

// The PONG that answers a PING command, as a complete frame, or nullopt for
// any other command and for a PING too short to hold its TTL. PING carries a
// 2-octet TTL and a context of up to 16 octets, which PONG sends back (ZMTP
// 3.1, spec 37, "Connection Heartbeating"); a longer context is cut at 16, as
// libzmq cuts it. libzmq sends PING to a 3.0 peer too when its socket has
// ZMQ_HEARTBEAT_IVL set, and drops a connection it hears nothing from
// within the timeout (src/zmtp_engine.cpp, process_heartbeat_message, and
// src/stream_engine_base.cpp, at v4.3.5, 622fc6dd).
[[nodiscard]]
std::optional<data_chunk> pong(command const& value);

// One notification as BCHN sends it: three frames, the topic, the body and
// the topic's sequence number as four octets little-endian
// (src/zmq/zmqpublishnotifier.cpp, SendZmqMessage, at v29.2.0, 07576013).
[[nodiscard]]
data_chunk message(std::string_view topic, byte_span body, uint32_t sequence);

} // namespace kth::node::zmq::zmtp

#endif // KTH_NODE_ZMQ_ZMTP_HPP
