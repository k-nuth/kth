// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <cstdint>
#include <string>

#include <kth/infrastructure.hpp>
#include <kth/node/sv2/framing.hpp>
#include <kth/node/sv2/primitives.hpp>

using namespace kth;
using namespace kth::node::sv2;

namespace {

// A 32-byte value with distinct, position-dependent bytes.
hash_digest seq_hash(uint8_t start) {
    hash_digest h{};
    for (size_t i = 0; i < h.size(); ++i) {
        h[i] = static_cast<uint8_t>(start + i);
    }
    return h;
}

} // namespace

// Start Test Suite: sv2 primitives tests

TEST_CASE("sv2 B0_255 round-trips a payload behind a U8 length", "[sv2 primitives]") {
    data_chunk const payload{0xAA, 0xBB, 0xCC};

    data_chunk buf(1 + payload.size());
    byte_writer sink(buf);
    REQUIRE(write_bytes_u8(sink, payload).has_value());
    REQUIRE(buf.front() == 0x03);           // U8 length prefix

    byte_reader source(buf);
    auto const got = read_bytes_u8(source);
    REQUIRE(got.has_value());
    REQUIRE(data_chunk(got->begin(), got->end()) == payload);
    REQUIRE(source.is_exhausted());
}

TEST_CASE("sv2 B0_255 handles an empty payload", "[sv2 primitives]") {
    data_chunk buf(1);
    byte_writer sink(buf);
    REQUIRE(write_bytes_u8(sink, byte_span{}).has_value());
    REQUIRE(buf == data_chunk{0x00});

    byte_reader source(buf);
    auto const got = read_bytes_u8(source);
    REQUIRE(got.has_value());
    REQUIRE(got->empty());
}

TEST_CASE("sv2 B0_64K uses a two-byte little-endian length", "[sv2 primitives]") {
    data_chunk const payload(300, 0x7F);    // > 255, needs the U16 prefix

    data_chunk buf(2 + payload.size());
    byte_writer sink(buf);
    REQUIRE(write_bytes_u16(sink, payload).has_value());
    REQUIRE(buf[0] == 0x2C);                 // 300 = 0x012C, little-endian
    REQUIRE(buf[1] == 0x01);

    byte_reader source(buf);
    auto const got = read_bytes_u16(source);
    REQUIRE(got.has_value());
    REQUIRE(data_chunk(got->begin(), got->end()) == payload);
}

TEST_CASE("sv2 B0_16M uses a three-byte little-endian length", "[sv2 primitives]") {
    data_chunk const payload(70000, 0x11);  // > 65535, needs the U24 prefix

    data_chunk buf(3 + payload.size());
    byte_writer sink(buf);
    REQUIRE(write_bytes_u24(sink, payload).has_value());

    byte_reader source(buf);
    auto const got = read_bytes_u24(source);
    REQUIRE(got.has_value());
    REQUIRE(got->size() == payload.size());
}

TEST_CASE("sv2 write_bytes_u8 rejects a payload over 255 bytes", "[sv2 primitives]") {
    data_chunk const payload(256, 0x00);
    data_chunk buf(8);
    byte_writer sink(buf);
    REQUIRE_FALSE(write_bytes_u8(sink, payload).has_value());
}

TEST_CASE("sv2 write_bytes_u16 rejects a payload over 65535 bytes", "[sv2 primitives]") {
    data_chunk const payload(b0_64k_max + 1, 0x00);
    data_chunk buf(8);
    byte_writer sink(buf);
    REQUIRE_FALSE(write_bytes_u16(sink, payload).has_value());
}

TEST_CASE("sv2 read_bytes_u8 fails when the payload is truncated", "[sv2 primitives]") {
    data_chunk const bytes{0x03, 0xAA, 0xBB};   // length says 3, only 2 present
    byte_reader source(bytes);
    REQUIRE_FALSE(read_bytes_u8(source).has_value());
}

TEST_CASE("sv2 STR0_255 round-trips every printable ASCII byte", "[sv2 primitives]") {
    std::string text;
    for (int byte = 0x20; byte <= 0x7e; ++byte) text.push_back(char(byte));
    REQUIRE(text.size() == 95);

    data_chunk buf(1 + text.size());
    byte_writer sink(buf);
    REQUIRE(write_string_u8(sink, text).has_value());

    byte_reader source(buf);
    auto const got = read_string_u8(source);
    REQUIRE(got.has_value());
    REQUIRE(*got == text);
}

TEST_CASE("sv2 STR0_255 takes 0x20 to 0x7E and refuses the bytes on either side", "[sv2 primitives]") {
    // Each byte sits between two letters, so the position of the bad byte is
    // not the first or the last one.
    auto writes = [](uint8_t byte) {
        std::string const text{'a', char(byte), 'z'};
        data_chunk buf(1 + text.size());
        byte_writer sink(buf);
        return write_string_u8(sink, text).has_value();
    };
    auto reads = [](uint8_t byte) {
        data_chunk const bytes{0x03, 'a', byte, 'z'};
        byte_reader source(bytes);
        auto const got = read_string_u8(source);
        if ( ! got) {
            REQUIRE(got.error() == error::bad_stream);
            return false;
        }
        REQUIRE(*got == std::string{'a', char(byte), 'z'});
        return true;
    };
    for (uint8_t const byte : {uint8_t{0x20}, uint8_t{0x7e}}) {
        CAPTURE(int(byte));
        REQUIRE(is_printable_ascii(std::string(1, char(byte))));
        REQUIRE(writes(byte));
        REQUIRE(reads(byte));
    }
    for (uint8_t const byte : {uint8_t{0x00}, uint8_t{0x1f}, uint8_t{0x7f}, uint8_t{0x80}, uint8_t{0xff}}) {
        CAPTURE(int(byte));
        REQUIRE_FALSE(is_printable_ascii(std::string(1, char(byte))));
        REQUIRE_FALSE(writes(byte));
        REQUIRE_FALSE(reads(byte));
    }
}

TEST_CASE("sv2 STR0_255 round-trips an empty string", "[sv2 primitives]") {
    REQUIRE(is_printable_ascii(""));
    data_chunk buf(1);
    byte_writer sink(buf);
    REQUIRE(write_string_u8(sink, "").has_value());
    REQUIRE(buf == data_chunk{0x00});

    byte_reader source(buf);
    auto const got = read_string_u8(source);
    REQUIRE(got.has_value());
    REQUIRE(got->empty());
}

TEST_CASE("sv2 SEQ0_255[U256] round-trips behind a U8 count", "[sv2 primitives]") {
    std::vector<hash_digest> const items{seq_hash(1), seq_hash(0x40), seq_hash(0x80)};

    data_chunk buf(1 + items.size() * 32);
    byte_writer sink(buf);
    REQUIRE(write_hash_seq_u8(sink, items).has_value());
    REQUIRE(buf.front() == 0x03);          // U8 count

    byte_reader source(buf);
    auto const got = read_hash_seq_u8(source);
    REQUIRE(got.has_value());
    REQUIRE(*got == items);
    REQUIRE(source.is_exhausted());
}

TEST_CASE("sv2 SEQ0_255[U256] handles an empty sequence", "[sv2 primitives]") {
    data_chunk buf(1);
    byte_writer sink(buf);
    REQUIRE(write_hash_seq_u8(sink, {}).has_value());
    REQUIRE(buf == data_chunk{0x00});

    byte_reader source(buf);
    auto const got = read_hash_seq_u8(source);
    REQUIRE(got.has_value());
    REQUIRE(got->empty());
}

TEST_CASE("sv2 SEQ0_64K[B0_16M] round-trips variable-size elements behind a U16 count", "[sv2 primitives]") {
    std::vector<data_chunk> const items{{0x01, 0x02}, {}, {0xAA, 0xBB, 0xCC}};

    size_t size = 2;                       // U16 count
    for (auto const& item : items) size += 3 + item.size();  // U24 prefix each

    data_chunk buf(size);
    byte_writer sink(buf);
    REQUIRE(write_bytes_seq_u16(sink, items).has_value());
    REQUIRE(buf[0] == 0x03);               // count, little-endian
    REQUIRE(buf[1] == 0x00);

    byte_reader source(buf);
    auto const got = read_bytes_seq_u16(source);
    REQUIRE(got.has_value());
    REQUIRE(*got == items);
    REQUIRE(source.is_exhausted());
}

TEST_CASE("sv2 chunk_field keeps one B0_64K whole and cuts longer fields into full chunks", "[sv2 primitives]") {
    auto const field = [](size_t size) {
        data_chunk bytes(size);
        for (size_t index = 0; index < size; ++index) bytes[index] = uint8_t(index * 7 + 1);
        return bytes;
    };
    auto const rebuilt = [](field_chunks const& value) {
        data_chunk bytes;
        for (auto const& chunk : value.chunks) bytes.insert(bytes.end(), chunk.begin(), chunk.end());
        bytes.insert(bytes.end(), value.tail.begin(), value.tail.end());
        return bytes;
    };
    size_t const room = u24_max - 11;

    // A field that fits one B0_64K is sent unchunked (chunking rule 3).
    for (size_t const size : {size_t{0}, size_t{1}, b0_64k_max}) {
        CAPTURE(size);
        auto const bytes = field(size);
        auto const split = chunk_field(bytes, room);
        REQUIRE(split.chunks.empty());
        REQUIRE(split.tail == bytes);
    }

    // One byte more is chunked. One frame holds all of it, so the tail is empty.
    auto const over = field(b0_64k_max + 1);
    auto const one = chunk_field(over, room);
    REQUIRE(one.chunks.size() == 1);
    REQUIRE(one.tail.empty());
    REQUIRE(rebuilt(one) == over);

    // A room of 65,536 bytes: every chunk but the last fills it (rule 4), and
    // the tail is what is left once at most 65,535 bytes remain.
    size_t const small_room = b0_64k_max + 1;
    for (size_t const size : {2 * small_room - 1, 2 * small_room, 2 * small_room + b0_64k_max,
            2 * small_room + b0_64k_max + 1}) {
        CAPTURE(size);
        auto const bytes = field(size);
        auto const split = chunk_field(bytes, small_room);
        REQUIRE(rebuilt(split) == bytes);
        REQUIRE(split.tail.size() <= b0_64k_max);
        REQUIRE_FALSE(split.chunks.empty());
        for (size_t index = 0; index + 1 < split.chunks.size(); ++index) {
            REQUIRE(split.chunks[index].size() == small_room);
        }
    }
    REQUIRE(chunk_field(field(2 * small_room - 1), small_room).chunks.size() == 1);
    REQUIRE(chunk_field(field(2 * small_room - 1), small_room).tail.size() == b0_64k_max);
    REQUIRE(chunk_field(field(2 * small_room), small_room).chunks.size() == 2);
    REQUIRE(chunk_field(field(2 * small_room), small_room).tail.empty());
    REQUIRE(chunk_field(field(2 * small_room + b0_64k_max), small_room).chunks.size() == 2);
    REQUIRE(chunk_field(field(2 * small_room + b0_64k_max + 1), small_room).chunks.size() == 3);
}
