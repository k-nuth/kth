// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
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

struct nist_key_vector {
    int id;
    std::string_view secret_seed;
    std::string_view secret_prf;
    std::string_view public_seed;
    std::string_view secret_key;
    std::string_view public_key;
};

struct nist_signing_vector {
    int id;
    std::string_view secret_key;
    std::string_view public_key;
    std::string_view message;
    std::string_view context;
    // Empty for the deterministic variant.
    std::string_view randomness;
    std::string_view signature;
};

#include "slhdsa_nist_vectors.ipp"
#include "slhdsa_nist_key_vectors.ipp"
#include "slhdsa_nist_signing_vectors.ipp"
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

// Key generation and signing
// ----------------------------------------------------------------------------

namespace {

// The seeds of the key of digest_vector: SK.seed, SK.prf and PK.seed.
struct digest_seeds {
    std::array<uint8_t, slhdsa128s::seed_size> secret_seed;
    std::array<uint8_t, slhdsa128s::seed_size> secret_prf;
    std::array<uint8_t, slhdsa128s::seed_size> public_seed;

    digest_seeds() {
        secret_seed.fill(0x11);
        secret_prf.fill(0x22);
        public_seed.fill(0x33);
    }

    [[nodiscard]]
    slhdsa128s::key_pair keys() const {
        return slhdsa128s::generate_key_pair(secret_seed, secret_prf, public_seed);
    }
};

} // namespace

TEST_CASE("slhdsa128s: the key pairs of the NIST vectors", "[slhdsa][signing]") {
    for (auto const& vector : nist_key_vectors) {
        INFO("tcId " << vector.id);
        auto const secret_seed = bytes_of(vector.secret_seed);
        auto const secret_prf = bytes_of(vector.secret_prf);
        auto const public_seed = bytes_of(vector.public_seed);
        REQUIRE(secret_seed.size() == slhdsa128s::seed_size);
        REQUIRE(secret_prf.size() == slhdsa128s::seed_size);
        REQUIRE(public_seed.size() == slhdsa128s::seed_size);

        auto const keys = slhdsa128s::generate_key_pair(
            slhdsa128s::seed{secret_seed}, slhdsa128s::seed{secret_prf}, slhdsa128s::seed{public_seed});
        REQUIRE(std::ranges::equal(keys.secret_key, bytes_of(vector.secret_key)));
        REQUIRE(std::ranges::equal(keys.public_key, bytes_of(vector.public_key)));
    }
    REQUIRE(std::size(nist_key_vectors) == 10);
}

TEST_CASE("slhdsa128s: the signatures of the NIST vectors", "[slhdsa][signing]") {
    size_t deterministic = 0;
    size_t hedged = 0;
    for (auto const& vector : nist_signing_vectors) {
        INFO("tcId " << vector.id);
        auto const secret_key = bytes_of(vector.secret_key);
        auto const public_key = bytes_of(vector.public_key);
        auto const message = bytes_of(vector.message);
        auto const context = bytes_of(vector.context);
        auto const randomness = bytes_of(vector.randomness);
        auto const expected = bytes_of(vector.signature);
        REQUIRE(secret_key.size() == slhdsa128s::secret_key_size);
        auto const key = std::span<uint8_t const, slhdsa128s::secret_key_size>{secret_key};

        auto const signature = randomness.empty()
            ? slhdsa128s::sign(key, message, context)
            : slhdsa128s::sign(key, message, context, slhdsa128s::seed{randomness});
        REQUIRE(signature.has_value());
        REQUIRE(std::ranges::equal(*signature, expected));
        REQUIRE(slhdsa128s::verify(public_key, *signature, message, context));
        (randomness.empty() ? deterministic : hedged) += 1;
    }
    // Both variants are covered.
    REQUIRE(deterministic == 7);
    REQUIRE(hedged == 7);
}

TEST_CASE("slhdsa128s: the key pair of three seeds", "[slhdsa][signing]") {
    digest_vector const v;
    digest_seeds const seeds;
    auto const keys = seeds.keys();

    REQUIRE(std::ranges::equal(keys.public_key, v.public_key));

    // The secret key is SK.seed, SK.prf and the public key.
    auto const secret = byte_span{keys.secret_key};
    REQUIRE(std::ranges::equal(secret.first(16), seeds.secret_seed));
    REQUIRE(std::ranges::equal(secret.subspan(16, 16), seeds.secret_prf));
    REQUIRE(std::ranges::equal(secret.subspan(32), keys.public_key));
}

TEST_CASE("slhdsa128s: every seed counts for the key pair", "[slhdsa][signing]") {
    digest_seeds const seeds;
    auto const keys = seeds.keys();

    auto other_secret = seeds.secret_seed;
    other_secret[0] ^= 0x01;
    REQUIRE(slhdsa128s::generate_key_pair(other_secret, seeds.secret_prf, seeds.public_seed).public_key != keys.public_key);

    auto other_public = seeds.public_seed;
    other_public[15] ^= 0x01;
    REQUIRE(slhdsa128s::generate_key_pair(seeds.secret_seed, seeds.secret_prf, other_public).public_key != keys.public_key);

    // SK.prf randomizes signatures and is no part of the public key.
    auto other_prf = seeds.secret_prf;
    other_prf[0] ^= 0x01;
    auto const same_public = slhdsa128s::generate_key_pair(seeds.secret_seed, other_prf, seeds.public_seed);
    REQUIRE(same_public.public_key == keys.public_key);
    REQUIRE(same_public.secret_key != keys.secret_key);
}

TEST_CASE("slhdsa128s: the deterministic signature of a known key and message", "[slhdsa][signing]") {
    digest_vector const v;
    auto const keys = digest_seeds{}.keys();

    auto const signature = slhdsa128s::sign(keys.secret_key, v.message);
    REQUIRE(signature.has_value());
    REQUIRE(std::ranges::equal(*signature, v.signature));

    // The same input gives the same signature.
    REQUIRE(slhdsa128s::sign(keys.secret_key, v.message) == signature);
}

TEST_CASE("slhdsa128s: a signature verifies for its message and context only", "[slhdsa][signing]") {
    auto const keys = digest_seeds{}.keys();
    data_chunk const message{0x6b, 0x6e, 0x75, 0x74, 0x68};
    data_chunk const context{0x01, 0x02, 0x03};

    auto const plain = slhdsa128s::sign(keys.secret_key, message);
    REQUIRE(plain.has_value());
    REQUIRE(slhdsa128s::verify(keys.public_key, *plain, message));
    REQUIRE_FALSE(slhdsa128s::verify(keys.public_key, *plain, message, context));

    auto const bound = slhdsa128s::sign(keys.secret_key, message, context);
    REQUIRE(bound.has_value());
    REQUIRE(slhdsa128s::verify(keys.public_key, *bound, message, context));
    REQUIRE_FALSE(slhdsa128s::verify(keys.public_key, *bound, message));
    REQUIRE(*bound != *plain);

    auto const empty = slhdsa128s::sign(keys.secret_key, byte_span{});
    REQUIRE(empty.has_value());
    REQUIRE(slhdsa128s::verify(keys.public_key, *empty, byte_span{}));
    REQUIRE_FALSE(slhdsa128s::verify(keys.public_key, *empty, message));
}

TEST_CASE("slhdsa128s: random bytes change the signature and not whether it verifies", "[slhdsa][signing]") {
    auto const keys = digest_seeds{}.keys();
    data_chunk const message{0x6b, 0x6e, 0x75, 0x74, 0x68};
    std::array<uint8_t, slhdsa128s::seed_size> first;
    std::array<uint8_t, slhdsa128s::seed_size> second;
    first.fill(0xa5);
    second.fill(0x5a);

    auto const deterministic = slhdsa128s::sign(keys.secret_key, message);
    auto const hedged = slhdsa128s::sign(keys.secret_key, message, byte_span{}, first);
    auto const other = slhdsa128s::sign(keys.secret_key, message, byte_span{}, second);
    REQUIRE(deterministic.has_value());
    REQUIRE(hedged.has_value());
    REQUIRE(other.has_value());

    REQUIRE(*hedged != *deterministic);
    REQUIRE(*hedged != *other);
    REQUIRE(slhdsa128s::verify(keys.public_key, *hedged, message));
    REQUIRE(slhdsa128s::verify(keys.public_key, *other, message));

    // The deterministic variant is the hedged one with PK.seed as the bytes.
    digest_seeds const seeds;
    REQUIRE(slhdsa128s::sign(keys.secret_key, message, byte_span{}, seeds.public_seed) == deterministic);
}

TEST_CASE("slhdsa128s: no signature for a context longer than 255 bytes", "[slhdsa][signing]") {
    auto const keys = digest_seeds{}.keys();
    data_chunk const message{0x00};

    data_chunk const longest(slhdsa128s::max_context_size, 0x07);
    auto const signature = slhdsa128s::sign(keys.secret_key, message, longest);
    REQUIRE(signature.has_value());
    REQUIRE(slhdsa128s::verify(keys.public_key, *signature, message, longest));

    data_chunk const too_long(slhdsa128s::max_context_size + 1, 0x07);
    REQUIRE_FALSE(slhdsa128s::sign(keys.secret_key, message, too_long).has_value());
}

TEST_CASE("slhdsa128s: no signature from a secret key whose halves do not match", "[slhdsa][signing]") {
    auto const keys = digest_seeds{}.keys();
    data_chunk const message{0x00};

    // Another PK.root than the one of SK.seed.
    auto wrong_root = keys.secret_key;
    wrong_root[63] ^= 0x01;
    REQUIRE_FALSE(slhdsa128s::sign(wrong_root, message).has_value());

    // Another SK.seed than the one of PK.root.
    auto wrong_seed = keys.secret_key;
    wrong_seed[0] ^= 0x01;
    REQUIRE_FALSE(slhdsa128s::sign(wrong_seed, message).has_value());
}
