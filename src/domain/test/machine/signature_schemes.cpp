// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <array>
#include <cstdint>
#include <initializer_list>

#include <kth/domain/machine/signature_schemes.hpp>

using namespace kth;
using namespace kth::domain::machine;

namespace {

byte_span span_of(data_chunk const& x) {
    return {x.data(), x.size()};
}

data_chunk chunk_of(byte_span x) {
    return {x.begin(), x.end()};
}

data_chunk concat(std::initializer_list<data_chunk> parts) {
    data_chunk out;
    for (auto const& part : parts) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

// A key of the given size whose first byte is the type. Only its layout
// matters here: no point of the curve is behind it.
data_chunk key_of(uint8_t type, size_t size) {
    data_chunk key(size, 0x5a);
    key[0] = type;
    return key;
}

data_chunk const compressed = key_of(0x03, 33);
data_chunk const uncompressed = key_of(0x04, 65);
data_chunk const slhdsa = key_of(0x08, 33);
data_chunk const slhdsa_signature(slhdsa128s_signature_size, 0xbb);

auto split(data_chunk const& signature) {
    return split_compound_signature(span_of(signature), signature_scheme::secp256k1, signature_scheme::slhdsa128s);
}

} // namespace

TEST_CASE("signature schemes: the first byte of a key names its scheme", "[signature_schemes]") {
    for (auto const type : {uint8_t(0x02), uint8_t(0x03)}) {
        auto const info = parse_public_key(span_of(key_of(type, 33)));
        REQUIRE(info.has_value());
        REQUIRE(*info == signature_scheme_info{signature_scheme::secp256k1, 1});
    }

    auto const from_uncompressed = parse_public_key(span_of(uncompressed));
    REQUIRE(from_uncompressed.has_value());
    REQUIRE(*from_uncompressed == signature_scheme_info{signature_scheme::secp256k1, 1});

    auto const from_slhdsa = parse_public_key(span_of(slhdsa));
    REQUIRE(from_slhdsa.has_value());
    REQUIRE(*from_slhdsa == signature_scheme_info{signature_scheme::slhdsa128s, 32});
}

TEST_CASE("signature schemes: a key of the wrong size or of an unknown type has no scheme", "[signature_schemes]") {
    REQUIRE_FALSE(parse_public_key(span_of(key_of(0x02, 65))).has_value());
    REQUIRE_FALSE(parse_public_key(span_of(key_of(0x04, 33))).has_value());
    REQUIRE_FALSE(parse_public_key(span_of(key_of(0x08, 32))).has_value());
    REQUIRE_FALSE(parse_public_key(span_of(key_of(0x08, 34))).has_value());
    REQUIRE_FALSE(parse_public_key(byte_span{}).has_value());

    // The hybrid encodings of secp256k1, 0x06 and 0x07, are not in the registry.
    for (auto const type : {uint8_t(0x00), uint8_t(0x01), uint8_t(0x05), uint8_t(0x06), uint8_t(0x07), uint8_t(0x09), uint8_t(0xff)}) {
        REQUIRE_FALSE(parse_public_key(span_of(key_of(type, 33))).has_value());
        REQUIRE_FALSE(parse_public_key(span_of(key_of(type, 65))).has_value());
    }
}

TEST_CASE("signature schemes: a compound key is a secp256k1 key followed by an SLH-DSA key", "[signature_schemes]") {
    auto const key = concat({compressed, slhdsa});
    REQUIRE(key.size() == 66);

    auto const parsed = parse_compound_key(span_of(key));
    REQUIRE(parsed.has_value());
    REQUIRE(chunk_of(parsed->first) == compressed);
    REQUIRE(chunk_of(parsed->second) == slhdsa);
    REQUIRE(parsed->first_info.scheme == signature_scheme::secp256k1);
    REQUIRE(parsed->second_info.scheme == signature_scheme::slhdsa128s);
    REQUIRE(parsed->sig_check_cost() == 33);

    auto const long_key = concat({uncompressed, slhdsa});
    REQUIRE(long_key.size() == 98);
    auto const parsed_long = parse_compound_key(span_of(long_key));
    REQUIRE(parsed_long.has_value());
    REQUIRE(chunk_of(parsed_long->first) == uncompressed);
    REQUIRE(chunk_of(parsed_long->second) == slhdsa);
}

TEST_CASE("signature schemes: a single key is not a compound key", "[signature_schemes]") {
    REQUIRE_FALSE(parse_compound_key(span_of(compressed)).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(uncompressed)).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(slhdsa)).has_value());
    REQUIRE_FALSE(parse_compound_key(byte_span{}).has_value());
}

TEST_CASE("signature schemes: a compound key in any other order or of any other size is refused", "[signature_schemes]") {
    auto const key = concat({compressed, slhdsa});

    REQUIRE_FALSE(parse_compound_key(span_of(concat({slhdsa, compressed}))).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(concat({compressed, compressed}))).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(concat({compressed, uncompressed}))).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(concat({slhdsa, slhdsa}))).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(concat({compressed, slhdsa, slhdsa}))).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(concat({compressed, key_of(0x09, 33)}))).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(concat({key, data_chunk{0x00}}))).has_value());
    REQUIRE_FALSE(parse_compound_key(span_of(data_chunk(key.begin(), key.end() - 1))).has_value());
}

TEST_CASE("signature schemes: a script takes a secp256k1 key or a compound key, and no SLH-DSA key alone", "[signature_schemes]") {
    REQUIRE(is_valid_public_key(span_of(compressed)));
    REQUIRE(is_valid_public_key(span_of(uncompressed)));
    REQUIRE(is_valid_public_key(span_of(concat({compressed, slhdsa}))));
    REQUIRE(is_valid_public_key(span_of(concat({uncompressed, slhdsa}))));

    REQUIRE_FALSE(is_valid_public_key(span_of(slhdsa)));
    REQUIRE_FALSE(is_valid_public_key(span_of(concat({slhdsa, compressed}))));
    REQUIRE_FALSE(is_valid_public_key(span_of(key_of(0x05, 33))));
    REQUIRE_FALSE(is_valid_public_key(byte_span{}));
}

TEST_CASE("signature schemes: a compound signature is a framed secp256k1 signature and a bare SLH-DSA one", "[signature_schemes]") {
    // 64 bytes is a Schnorr signature and 71 a usual DER one. The split does
    // not judge what the first signature holds, only how it is framed.
    for (auto const size : {size_t(1), size_t(64), size_t(71), size_t(75)}) {
        data_chunk const first(size, 0xaa);
        auto const signature = concat({data_chunk{uint8_t(size)}, first, slhdsa_signature});
        auto const parts = split(signature);
        REQUIRE(parts.has_value());
        REQUIRE(chunk_of(parts->first) == first);
        REQUIRE(chunk_of(parts->second) == slhdsa_signature);
    }
}

TEST_CASE("signature schemes: the longer frames are taken when no shorter one fits", "[signature_schemes]") {
    data_chunk const first_76(76, 0xaa);
    auto const signature_76 = concat({data_chunk{0x4c, 76}, first_76, slhdsa_signature});
    auto const one_byte_size = split(signature_76);
    REQUIRE(one_byte_size.has_value());
    REQUIRE(chunk_of(one_byte_size->first) == first_76);

    data_chunk const first_255(255, 0xaa);
    REQUIRE(split(concat({data_chunk{0x4c, 255}, first_255, slhdsa_signature})).has_value());

    data_chunk const first_256(256, 0xaa);
    auto const signature_256 = concat({data_chunk{0x4d, 0x00, 0x01}, first_256, slhdsa_signature});
    auto const two_byte_size = split(signature_256);
    REQUIRE(two_byte_size.has_value());
    REQUIRE(chunk_of(two_byte_size->first) == first_256);
}

TEST_CASE("signature schemes: a frame longer than its size needs is refused", "[signature_schemes]") {
    data_chunk const first(64, 0xaa);
    REQUIRE_FALSE(split(concat({data_chunk{0x4c, 64}, first, slhdsa_signature})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4c, 75}, data_chunk(75, 0xaa), slhdsa_signature})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4d, 64, 0x00}, first, slhdsa_signature})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4d, 0xff, 0x00}, data_chunk(255, 0xaa), slhdsa_signature})).has_value());
}

TEST_CASE("signature schemes: an unframed, empty or four-byte-sized first signature is refused", "[signature_schemes]") {
    data_chunk const first(64, 0xaa);
    REQUIRE_FALSE(split(concat({first, slhdsa_signature})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x00}, slhdsa_signature})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4e, 64, 0x00, 0x00, 0x00}, first, slhdsa_signature})).has_value());
    // The opcodes that push a number are not frames.
    REQUIRE_FALSE(split(concat({data_chunk{0x4f}, slhdsa_signature})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x51}, slhdsa_signature})).has_value());
}

TEST_CASE("signature schemes: a compound signature with a byte missing or a byte left over is refused", "[signature_schemes]") {
    data_chunk const first(64, 0xaa);
    data_chunk const short_slhdsa(slhdsa_signature.begin(), slhdsa_signature.end() - 1);

    REQUIRE_FALSE(split(concat({data_chunk{64}, first, short_slhdsa})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{64}, first, slhdsa_signature, data_chunk{0x00}})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{64}, first})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{64}, data_chunk(63, 0xaa)})).has_value());
    REQUIRE_FALSE(split(data_chunk{0x4c}).has_value());
    REQUIRE_FALSE(split(data_chunk{0x4d, 0x00}).has_value());
    REQUIRE_FALSE(split(slhdsa_signature).has_value());
    REQUIRE_FALSE(split(data_chunk{}).has_value());
}

TEST_CASE("signature schemes: the grammar is usable in a constant expression", "[signature_schemes]") {
    static constexpr std::array<uint8_t, 66> key = [] {
        std::array<uint8_t, 66> out{};
        out[0] = 0x02;
        out[33] = 0x08;
        return out;
    }();
    static_assert(parse_compound_key(byte_span{key}).has_value());
    static_assert(parse_compound_key(byte_span{key})->sig_check_cost() == 33);
    static_assert( ! parse_public_key(byte_span{key}).has_value());
    SUCCEED();
}
