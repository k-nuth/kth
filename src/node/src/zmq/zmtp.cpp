// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/zmq/zmtp.hpp>

#include <algorithm>
#include <cctype>
#include <limits>

namespace kth::node::zmq::zmtp {

namespace {

// The signature: 0xff, eight octets of padding, 0x7f (spec 23, "Greeting").
constexpr size_t signature_end = 9;
constexpr size_t major_offset = 10;
constexpr size_t mechanism_offset = 12;
constexpr size_t mechanism_size = 20;
constexpr uint8_t version_major = 3;
constexpr uint8_t version_minor = 0;
constexpr std::string_view null_mechanism = "NULL";

constexpr std::string_view ready_name = "READY";
constexpr std::string_view error_name = "ERROR";
constexpr std::string_view subscribe_name = "SUBSCRIBE";
constexpr std::string_view cancel_name = "CANCEL";
constexpr std::string_view socket_type_name = "Socket-Type";
constexpr std::string_view ping_name = "PING";
constexpr std::string_view pong_name = "PONG";

// ping = command-size %d4 "PING" ping-ttl ping-context; ping-ttl = 2OCTET;
// ping-context = 0*16OCTET (spec 37, "Formal Grammar").
constexpr size_t ping_ttl_size = 2;
constexpr size_t ping_context_max = 16;

// A frame's header: its flags and its size, one octet for a short frame and
// eight in network order for a long one.
void put_header(data_chunk& out, uint8_t flags, size_t size) {
    if (size <= short_frame_max) {
        out.push_back(flags);
        out.push_back(uint8_t(size));
        return;
    }
    out.push_back(uint8_t(flags | flag_long));
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(uint8_t(uint64_t(size) >> shift));
    }
}

void put(data_chunk& out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
}

void put(data_chunk& out, byte_span bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

std::string_view text(byte_span bytes) {
    return {reinterpret_cast<char const*>(bytes.data()), bytes.size()};
}

bool same_without_case(std::string_view left, std::string_view right) {
    return left.size() == right.size()
        && std::equal(left.begin(), left.end(), right.begin(), [](char a, char b) {
            return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b));
        });
}

} // namespace

std::array<uint8_t, greeting_size> greeting() {
    std::array<uint8_t, greeting_size> bytes{};
    bytes[0] = 0xff;
    bytes[signature_end] = 0x7f;
    bytes[major_offset] = version_major;
    bytes[major_offset + 1] = version_minor;
    std::copy(null_mechanism.begin(), null_mechanism.end(), bytes.begin() + mechanism_offset);
    return bytes;
}

std::expected<void, std::string_view> check_greeting(std::span<uint8_t const, greeting_size> peer) {
    if (peer[0] != 0xff || peer[signature_end] != 0x7f) {
        return std::unexpected(std::string_view{"not a ZMTP greeting"});
    }
    if (peer[major_offset] < version_major) {
        return std::unexpected(std::string_view{"a ZMTP version older than 3.0"});
    }
    auto const mechanism = peer.subspan(mechanism_offset, mechanism_size);
    auto const named = std::equal(null_mechanism.begin(), null_mechanism.end(), mechanism.begin());
    auto const padded = std::all_of(mechanism.begin() + null_mechanism.size(), mechanism.end(),
        [](uint8_t value) { return value == 0; });
    if ( ! named || ! padded) {
        return std::unexpected(std::string_view{"a security mechanism other than NULL"});
    }
    return {};
}

size_t header_size(uint8_t flags) {
    return (flags & flag_long) != 0 ? 1 + 8 : 1 + 1;
}

std::expected<frame_header, std::string_view> read_header(byte_span bytes) {
    if (bytes.empty() || bytes.size() != header_size(bytes[0])) {
        return std::unexpected(std::string_view{"a frame header of the wrong size"});
    }
    frame_header header{bytes[0], 0};
    if ((header.flags & flags_reserved) != 0) {
        return std::unexpected(std::string_view{"a frame with reserved flags set"});
    }
    if (header.command() && header.more()) {
        return std::unexpected(std::string_view{"a command frame with MORE set"});
    }
    for (auto const value : bytes.subspan(1)) {
        header.size = (header.size << 8) | value;
    }
    if (header.size > uint64_t(std::numeric_limits<int64_t>::max())) {
        return std::unexpected(std::string_view{"a frame longer than 2^63 - 1 octets"});
    }
    return header;
}

std::expected<command, std::string_view> read_command(byte_span body) {
    // command-name = OCTET 1*255command-name-char
    if (body.empty() || body[0] == 0 || body.size() < size_t(1) + body[0]) {
        return std::unexpected(std::string_view{"a command without its name"});
    }
    auto const length = size_t(body[0]);
    return command{text(body.subspan(1, length)), body.subspan(1 + length)};
}

data_chunk ready(std::string_view socket_type) {
    data_chunk body;
    body.push_back(uint8_t(ready_name.size()));
    put(body, ready_name);
    body.push_back(uint8_t(socket_type_name.size()));
    put(body, socket_type_name);
    // The value's size: four octets in network order.
    auto const size = uint32_t(socket_type.size());
    for (int shift = 24; shift >= 0; shift -= 8) {
        body.push_back(uint8_t(size >> shift));
    }
    put(body, socket_type);

    data_chunk out;
    put_header(out, flag_command, body.size());
    put(out, byte_span{body});
    return out;
}

data_chunk error(std::string_view reason) {
    // error-reason = OCTET 0*255VCHAR
    auto const kept = reason.substr(0, short_frame_max);
    data_chunk body;
    body.push_back(uint8_t(error_name.size()));
    put(body, error_name);
    body.push_back(uint8_t(kept.size()));
    put(body, kept);

    data_chunk out;
    put_header(out, flag_command, body.size());
    put(out, byte_span{body});
    return out;
}

std::expected<std::string_view, std::string_view> socket_type(byte_span metadata) {
    // property = name value; name = OCTET 1*255name-char; value = 4OCTET *OCTET
    std::optional<std::string_view> found;
    while ( ! metadata.empty()) {
        auto const name_size = size_t(metadata[0]);
        if (name_size == 0 || metadata.size() < 1 + name_size + 4) {
            return std::unexpected(std::string_view{"metadata that does not parse"});
        }
        auto const name = text(metadata.subspan(1, name_size));
        auto const sized = metadata.subspan(1 + name_size, 4);
        uint64_t value_size = 0;
        for (auto const value : sized) {
            value_size = (value_size << 8) | value;
        }
        auto const rest = metadata.subspan(1 + name_size + 4);
        if (value_size > rest.size()) {
            return std::unexpected(std::string_view{"metadata that does not parse"});
        }
        if ( ! found && same_without_case(name, socket_type_name)) {
            found = text(rest.first(size_t(value_size)));
        }
        metadata = rest.subspan(size_t(value_size));
    }
    if ( ! found) {
        return std::unexpected(std::string_view{"metadata without Socket-Type"});
    }
    return *found;
}

bool subscriber(std::string_view socket_type) {
    return socket_type == "SUB" || socket_type == "XSUB";
}

std::optional<subscription> from_message(byte_span frame) {
    if (frame.empty() || (frame[0] != 0 && frame[0] != 1)) {
        return std::nullopt;
    }
    return subscription{frame[0] == 1, frame.subspan(1)};
}

std::optional<subscription> from_command(command const& value) {
    if (value.name == subscribe_name) {
        return subscription{true, value.data};
    }
    if (value.name == cancel_name) {
        return subscription{false, value.data};
    }
    return std::nullopt;
}

std::optional<data_chunk> pong(command const& value) {
    if (value.name != ping_name || value.data.size() < ping_ttl_size) {
        return std::nullopt;
    }
    auto const context = value.data.subspan(ping_ttl_size);
    auto const kept = context.first(std::min(context.size(), ping_context_max));
    data_chunk body;
    body.push_back(uint8_t(pong_name.size()));
    put(body, pong_name);
    put(body, kept);

    data_chunk out;
    put_header(out, flag_command, body.size());
    put(out, byte_span{body});
    return out;
}

data_chunk message(std::string_view topic, byte_span body, uint32_t sequence) {
    data_chunk out;
    out.reserve(2 + topic.size() + 9 + body.size() + 2 + 4);
    put_header(out, flag_more, topic.size());
    put(out, topic);
    put_header(out, flag_more, body.size());
    put(out, body);
    put_header(out, 0, sizeof(sequence));
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(uint8_t(sequence >> shift));
    }
    return out;
}

} // namespace kth::node::zmq::zmtp
