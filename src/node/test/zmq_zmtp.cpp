// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include <kth/node/zmq/zmtp.hpp>

using namespace kth;
using namespace kth::node::zmq;

// Every expected value below is written from ZMTP 3.0 (rfc.zeromq.org/spec/23)
// and 3.1 (spec/37), octet by octet, not from the code under test.

namespace {

data_chunk bytes(std::string_view text) {
    return data_chunk(text.begin(), text.end());
}

data_chunk join(std::initializer_list<data_chunk> parts) {
    data_chunk out;
    for (auto const& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

std::array<uint8_t, zmtp::greeting_size> peer_greeting(uint8_t major, uint8_t minor,
    std::string_view mechanism) {
    std::array<uint8_t, zmtp::greeting_size> out{};
    out[0] = 0xff;
    out[9] = 0x7f;
    out[10] = major;
    out[11] = minor;
    std::copy(mechanism.begin(), mechanism.end(), out.begin() + 12);
    return out;
}

} // namespace

TEST_CASE("zmtp greeting is version 3.0 with the NULL mechanism", "[zmq zmtp]") {
    std::array<uint8_t, 64> expected{};
    expected[0] = 0xff;     // signature, 8 octets of padding, 0x7f
    expected[9] = 0x7f;
    expected[10] = 3;       // version-major
    expected[11] = 0;       // version-minor
    expected[12] = 'N';     // mechanism, "NULL" padded with zeros to 20 octets
    expected[13] = 'U';
    expected[14] = 'L';
    expected[15] = 'L';
    // as-server (octet 32) is zero for NULL, and the filler is zeros.
    REQUIRE(zmtp::greeting() == expected);
}

TEST_CASE("zmtp greeting checks signature, version and mechanism", "[zmq zmtp]") {
    CHECK(zmtp::check_greeting(peer_greeting(3, 0, "NULL")));
    // A peer must accept a higher version: 3.1, as libzmq 4.3 sends, and 4.0.
    CHECK(zmtp::check_greeting(peer_greeting(3, 1, "NULL")));
    CHECK(zmtp::check_greeting(peer_greeting(4, 0, "NULL")));

    // The padding and the filler mean nothing, and as-server is not read.
    auto noisy = peer_greeting(3, 1, "NULL");
    noisy[1] = 0x12;
    noisy[8] = 0x01;
    noisy[32] = 1;
    noisy[63] = 0xaa;
    CHECK(zmtp::check_greeting(noisy));

    auto unsigned_start = peer_greeting(3, 0, "NULL");
    unsigned_start[0] = 0xfe;
    CHECK(zmtp::check_greeting(unsigned_start).error() == "not a ZMTP greeting");
    auto unsigned_end = peer_greeting(3, 0, "NULL");
    unsigned_end[9] = 0x7e;
    CHECK(zmtp::check_greeting(unsigned_end).error() == "not a ZMTP greeting");

    CHECK(zmtp::check_greeting(peer_greeting(2, 0, "NULL")).error()
        == "a ZMTP version older than 3.0");

    CHECK(zmtp::check_greeting(peer_greeting(3, 0, "CURVE")).error()
        == "a security mechanism other than NULL");
    CHECK(zmtp::check_greeting(peer_greeting(3, 0, "PLAIN")).error()
        == "a security mechanism other than NULL");
    CHECK(zmtp::check_greeting(peer_greeting(3, 0, "NUL")).error()
        == "a security mechanism other than NULL");
    // A mechanism that only starts like NULL is another one.
    CHECK(zmtp::check_greeting(peer_greeting(3, 0, "NULLX")).error()
        == "a security mechanism other than NULL");
}

TEST_CASE("zmtp frame headers are short or long by their flags", "[zmq zmtp]") {
    CHECK(zmtp::header_size(0x00) == 2);
    CHECK(zmtp::header_size(0x01) == 2);
    CHECK(zmtp::header_size(0x04) == 2);
    CHECK(zmtp::header_size(0x02) == 9);
    CHECK(zmtp::header_size(0x06) == 9);

    auto const short_more = zmtp::read_header(data_chunk{0x01, 0xff});
    REQUIRE(short_more);
    CHECK(short_more->more());
    CHECK_FALSE(short_more->command());
    CHECK(short_more->size == 255);

    auto const long_command = zmtp::read_header(data_chunk{0x06, 0, 0, 0, 0, 0, 0, 0x01, 0x00});
    REQUIRE(long_command);
    CHECK(long_command->command());
    CHECK_FALSE(long_command->more());
    CHECK(long_command->size == 256);

    // 2^63 - 1 is the longest a frame may be; one more is refused.
    auto const longest = zmtp::read_header(data_chunk{0x02, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff});
    REQUIRE(longest);
    CHECK(longest->size == uint64_t(std::numeric_limits<int64_t>::max()));
    CHECK(zmtp::read_header(data_chunk{0x02, 0x80, 0, 0, 0, 0, 0, 0, 0}).error()
        == "a frame longer than 2^63 - 1 octets");

    // Bits 7 to 3 are reserved.
    for (uint8_t const flags : {0x08, 0x10, 0x20, 0x40, 0x80}) {
        CAPTURE(int(flags));
        CHECK(zmtp::read_header(data_chunk{flags, 0}).error() == "a frame with reserved flags set");
    }
    // A command is never part of a multipart message.
    CHECK(zmtp::read_header(data_chunk{0x05, 0}).error() == "a command frame with MORE set");
    // The header must be exactly as long as its flags say.
    CHECK(zmtp::read_header(data_chunk{0x00}).error() == "a frame header of the wrong size");
    CHECK(zmtp::read_header(data_chunk{0x02, 0}).error() == "a frame header of the wrong size");
    CHECK(zmtp::read_header(data_chunk{}).error() == "a frame header of the wrong size");
}

TEST_CASE("zmtp commands carry their name before their data", "[zmq zmtp]") {
    auto const body = join({{5}, bytes("READY"), {1, 2, 3}});
    auto const command = zmtp::read_command(body);
    REQUIRE(command);
    CHECK(command->name == "READY");
    CHECK(data_chunk(command->data.begin(), command->data.end()) == data_chunk{1, 2, 3});

    // The command views the frame it was read from, which outlives it.
    auto const ping = join({{4}, bytes("PING")});
    auto const bare = zmtp::read_command(ping);
    REQUIRE(bare);
    CHECK(bare->name == "PING");
    CHECK(bare->data.empty());

    CHECK(zmtp::read_command(data_chunk{}).error() == "a command without its name");
    CHECK(zmtp::read_command(data_chunk{0}).error() == "a command without its name");
    CHECK(zmtp::read_command(join({{6}, bytes("READY")})).error() == "a command without its name");
}

TEST_CASE("zmtp READY of a PUB socket carries Socket-Type", "[zmq zmtp]") {
    // A command frame: flags 0x04, a 1-octet size, then %d5 "READY", the
    // property name with its 1-octet length and the value with its 4-octet
    // length in network order.
    auto const body = join({{5}, bytes("READY"), {11}, bytes("Socket-Type"), {0, 0, 0, 3}, bytes("PUB")});
    REQUIRE(body.size() == 25);
    CHECK(zmtp::ready("PUB") == join({{0x04, 25}, body}));
}

TEST_CASE("zmtp ERROR carries a reason of at most 255 octets", "[zmq zmtp]") {
    auto const reason = std::string("invalid socket type");
    auto const body = join({{5}, bytes("ERROR"), {uint8_t(reason.size())}, bytes(reason)});
    CHECK(zmtp::error(reason) == join({{0x04, uint8_t(body.size())}, body}));

    // 255 octets fit; the 256th is cut, and the frame becomes a long one.
    auto const longest = std::string(255, 'x');
    auto const cut = zmtp::error(longest + "y");
    CHECK(cut == zmtp::error(longest));
    REQUIRE(cut.size() == 9 + 1 + 5 + 1 + 255);
    CHECK(cut[0] == 0x06);
    CHECK(cut[9 + 1 + 5] == 255);
}

TEST_CASE("zmtp metadata gives the Socket-Type of a READY", "[zmq zmtp]") {
    auto const property = [](std::string_view name, std::string_view value) {
        return join({{uint8_t(name.size())}, bytes(name),
            {0, 0, 0, uint8_t(value.size())}, bytes(value)});
    };

    CHECK(zmtp::socket_type(property("Socket-Type", "SUB")).value() == "SUB");
    // Names are case-insensitive, and other properties are passed over.
    CHECK(zmtp::socket_type(join({property("Identity", ""), property("socket-type", "XSUB")})).value()
        == "XSUB");
    CHECK(zmtp::socket_type(join({property("X-Custom", "1"), property("SOCKET-TYPE", "SUB")})).value()
        == "SUB");

    CHECK(zmtp::socket_type(property("Identity", "me")).error() == "metadata without Socket-Type");
    CHECK(zmtp::socket_type(data_chunk{}).error() == "metadata without Socket-Type");
    // A value longer than what follows, a name without its value length, and
    // an empty name do not parse.
    CHECK(zmtp::socket_type(join({{11}, bytes("Socket-Type"), {0, 0, 0, 4}, bytes("SUB")})).error()
        == "metadata that does not parse");
    CHECK(zmtp::socket_type(join({{11}, bytes("Socket-Type"), {0, 0, 0}})).error()
        == "metadata that does not parse");
    CHECK(zmtp::socket_type(join({{0}, {0, 0, 0, 0}})).error() == "metadata that does not parse");
}

TEST_CASE("zmtp PUB serves SUB and XSUB peers only", "[zmq zmtp]") {
    CHECK(zmtp::subscriber("SUB"));
    CHECK(zmtp::subscriber("XSUB"));
    CHECK_FALSE(zmtp::subscriber("PUB"));
    CHECK_FALSE(zmtp::subscriber("XPUB"));
    CHECK_FALSE(zmtp::subscriber("DEALER"));
    // Socket types are not names: their case counts.
    CHECK_FALSE(zmtp::subscriber("sub"));
}

TEST_CASE("zmtp subscriptions come as messages or as 3.1 commands", "[zmq zmtp]") {
    // A subscription views the frame it was read from, which outlives it.
    auto const message = join({{1}, bytes("hashblock")});
    auto const subscribe = zmtp::from_message(message);
    REQUIRE(subscribe);
    CHECK(subscribe->subscribe);
    CHECK(std::string_view{reinterpret_cast<char const*>(subscribe->prefix.data()), subscribe->prefix.size()}
        == "hashblock");

    auto const cancel_message = join({{0}, bytes("raw")});
    auto const cancel = zmtp::from_message(cancel_message);
    REQUIRE(cancel);
    CHECK_FALSE(cancel->subscribe);
    CHECK(cancel->prefix.size() == 3);

    // The empty subscription, to everything.
    auto const all = zmtp::from_message(data_chunk{1});
    REQUIRE(all);
    CHECK(all->subscribe);
    CHECK(all->prefix.empty());

    // Any other message is not a subscription.
    CHECK_FALSE(zmtp::from_message(data_chunk{}));
    CHECK_FALSE(zmtp::from_message(data_chunk{2, 'x'}));
    CHECK_FALSE(zmtp::from_message(bytes("hashblock")));

    auto const command_subscribe = zmtp::from_command({"SUBSCRIBE", byte_span{}});
    REQUIRE(command_subscribe);
    CHECK(command_subscribe->subscribe);
    CHECK(command_subscribe->prefix.empty());
    auto const prefix = bytes("hash");
    auto const command_cancel = zmtp::from_command({"CANCEL", prefix});
    REQUIRE(command_cancel);
    CHECK_FALSE(command_cancel->subscribe);
    CHECK(command_cancel->prefix.size() == 4);
    CHECK_FALSE(zmtp::from_command({"PING", byte_span{}}));
    CHECK_FALSE(zmtp::from_command({"subscribe", byte_span{}}));
}

TEST_CASE("zmtp PING is answered by a PONG with its context", "[zmq zmtp]") {
    // ping-ttl (2 octets) then a context of up to 16 octets.
    auto const ping = join({{0x00, 0x64}, bytes("ctx")});
    auto const pong = zmtp::pong({"PING", ping});
    REQUIRE(pong);
    CHECK(*pong == join({{0x04, 8, 4}, bytes("PONG"), bytes("ctx")}));

    // An empty context, and a context cut at 16 octets as libzmq cuts it.
    CHECK(zmtp::pong({"PING", data_chunk{0, 0}}) == join({{0x04, 5, 4}, bytes("PONG")}));
    auto const sixteen = std::string(16, 'c');
    auto const long_ping = join({{0, 1}, bytes(sixteen), bytes("d")});
    CHECK(zmtp::pong({"PING", long_ping}) == join({{0x04, 21, 4}, bytes("PONG"), bytes(sixteen)}));

    // A PING too short for its TTL, and any other command, get nothing.
    CHECK_FALSE(zmtp::pong({"PING", data_chunk{0}}));
    CHECK_FALSE(zmtp::pong({"PONG", data_chunk{0, 0}}));
}

TEST_CASE("zmtp notification is topic, body and a little-endian sequence", "[zmq zmtp]") {
    auto const body = data_chunk{0xaa, 0xbb};
    // Three frames: MORE + topic, MORE + body, last + 4-octet sequence.
    CHECK(zmtp::message("hashtx", body, 0x01020304) == join({
        {0x01, 6}, bytes("hashtx"),
        {0x01, 2}, body,
        {0x00, 4, 0x04, 0x03, 0x02, 0x01}}));

    // A body over 255 octets goes in a long frame, its size in 8 octets in
    // network order.
    auto const large = data_chunk(256, 0x5a);
    auto const message = zmtp::message("rawblock", large, 0);
    REQUIRE(message.size() == 2 + 8 + 9 + 256 + 2 + 4);
    CHECK(data_chunk(message.begin() + 10, message.begin() + 19)
        == data_chunk{0x03, 0, 0, 0, 0, 0, 0, 0x01, 0x00});
    CHECK(data_chunk(message.end() - 6, message.end()) == data_chunk{0x00, 4, 0, 0, 0, 0});

    // 255 octets still fit a short frame.
    auto const short_body = data_chunk(255, 0x5a);
    auto const fits = zmtp::message("rawtx", short_body, 0xffffffff);
    REQUIRE(fits.size() == 2 + 5 + 2 + 255 + 2 + 4);
    CHECK(fits[7] == 0x01);
    CHECK(fits[8] == 255);
    CHECK(data_chunk(fits.end() - 4, fits.end()) == data_chunk{0xff, 0xff, 0xff, 0xff});
}
