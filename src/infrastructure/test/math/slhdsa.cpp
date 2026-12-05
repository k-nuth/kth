// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include <test_helpers.hpp>

#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/math/slhdsa.hpp>
#include <kth/infrastructure/utility/data.hpp>

using namespace kth;

namespace {

struct nist_vector {
    int id;
    bool passes;
    std::string_view reason;
    std::string_view public_key;
    std::string_view message;
    std::string_view context;
    std::string_view signature;
};

#include "slhdsa_nist_vectors.ipp"
#include "slhdsa_digest_vector.ipp"

data_chunk bytes_of(std::string_view hex) {
    auto decoded = decode_base16(hex);
    REQUIRE(decoded.has_value());
    return std::move(*decoded);
}

data_chunk with_bit_flipped(data_chunk data, size_t byte) {
    data[byte] ^= 0x01;
    return data;
}

// The hash values a signature is made of, 16 bytes each.
constexpr size_t node_size = 16;

struct digest_vector {
    data_chunk public_key = bytes_of(digest_public_key);
    data_chunk message = bytes_of(digest_message);
    data_chunk signature = bytes_of(digest_signature);
};

} // namespace

TEST_CASE("slhdsa128s: the verdicts of the NIST vectors", "[slhdsa]") {
    size_t passing = 0;
    for (auto const& vector : nist_vectors) {
        INFO("tcId " << vector.id << ": " << vector.reason);
        auto const public_key = bytes_of(vector.public_key);
        auto const message = bytes_of(vector.message);
        auto const context = bytes_of(vector.context);
        auto const signature = bytes_of(vector.signature);
        REQUIRE(slhdsa128s::verify(public_key, signature, message, context) == vector.passes);
        passing += vector.passes ? 1 : 0;
    }
    // Vectors that are all refused would prove nothing.
    REQUIRE(passing == 2);
}

TEST_CASE("slhdsa128s: a signature over a 32-byte message with no context", "[slhdsa]") {
    digest_vector const v;
    REQUIRE(v.public_key.size() == slhdsa128s::public_key_size);
    REQUIRE(v.signature.size() == slhdsa128s::signature_size);
    REQUIRE(v.message.size() == 32);

    REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
    REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message, byte_span{}));
}

TEST_CASE("slhdsa128s: a signature is for one message and one context", "[slhdsa]") {
    digest_vector const v;

    for (size_t byte = 0; byte < v.message.size(); ++byte) {
        REQUIRE_FALSE(slhdsa128s::verify(v.public_key, v.signature, with_bit_flipped(v.message, byte)));
    }
    REQUIRE_FALSE(slhdsa128s::verify(v.public_key, v.signature, byte_span{v.message}.first(31)));
    REQUIRE_FALSE(slhdsa128s::verify(v.public_key, v.signature, byte_span{}));

    data_chunk const context{0x00};
    REQUIRE_FALSE(slhdsa128s::verify(v.public_key, v.signature, v.message, context));
}

TEST_CASE("slhdsa128s: every byte of the public key counts", "[slhdsa]") {
    digest_vector const v;
    for (size_t byte = 0; byte < v.public_key.size(); ++byte) {
        REQUIRE_FALSE(slhdsa128s::verify(with_bit_flipped(v.public_key, byte), v.signature, v.message));
    }
}

TEST_CASE("slhdsa128s: every hash value of the signature counts", "[slhdsa]") {
    digest_vector const v;
    REQUIRE(v.signature.size() % node_size == 0);
    for (size_t node = 0; node < v.signature.size() / node_size; ++node) {
        // A different byte of each, so that both ends of a value are covered.
        auto const byte = node * node_size + node % node_size;
        INFO("hash value " << node);
        REQUIRE_FALSE(slhdsa128s::verify(v.public_key, with_bit_flipped(v.signature, byte), v.message));
    }
}

TEST_CASE("slhdsa128s: a public key or a signature of another size is refused", "[slhdsa]") {
    digest_vector const v;
    auto const public_key = byte_span{v.public_key};
    auto const signature = byte_span{v.signature};

    REQUIRE_FALSE(slhdsa128s::verify(public_key.first(31), signature, v.message));
    REQUIRE_FALSE(slhdsa128s::verify(byte_span{}, signature, v.message));
    REQUIRE_FALSE(slhdsa128s::verify(public_key, signature.first(slhdsa128s::signature_size - 1), v.message));
    REQUIRE_FALSE(slhdsa128s::verify(public_key, byte_span{}, v.message));

    auto long_key = v.public_key;
    long_key.push_back(0x00);
    REQUIRE_FALSE(slhdsa128s::verify(long_key, signature, v.message));

    auto long_signature = v.signature;
    long_signature.push_back(0x00);
    REQUIRE_FALSE(slhdsa128s::verify(public_key, long_signature, v.message));
}

TEST_CASE("slhdsa128s: a context longer than 255 bytes is refused", "[slhdsa]") {
    // What is signed starts with the size of the context in one byte, the
    // context and the message. A context 256 bytes longer, made by moving
    // the start of the message into it, would be hashed to the same bytes:
    // only the limit keeps it from verifying.
    auto const& vector = nist_vectors[10];
    REQUIRE(vector.id == 263);
    REQUIRE(vector.passes);
    auto const public_key = bytes_of(vector.public_key);
    auto const message = bytes_of(vector.message);
    auto const context = bytes_of(vector.context);
    auto const signature = bytes_of(vector.signature);
    REQUIRE(slhdsa128s::verify(public_key, signature, message, context));

    auto long_context = context;
    long_context.insert(long_context.end(), message.begin(), message.begin() + 256);
    REQUIRE(long_context.size() > slhdsa128s::max_context_size);
    REQUIRE_FALSE(slhdsa128s::verify(public_key, signature, byte_span{message}.subspan(256), long_context));
}
