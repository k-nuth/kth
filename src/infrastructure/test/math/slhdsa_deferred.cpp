// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The checks of SLH-DSA-SHA2-128s signatures a script defers: which ones the
// collection takes, and the verdicts it gives for them, on the device where
// there is one and with the verifier of this library everywhere.

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include <test_helpers.hpp>

#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/math/slhdsa.hpp>
#include <kth/infrastructure/utility/data.hpp>

#include <secp256k1_turbo/deferred.hpp>
#include <secp256k1_turbo/gpu_slhdsa128s.hpp>

using namespace kth;
namespace deferred = secp256k1_turbo::deferred;
namespace gpu_slhdsa128s = secp256k1_turbo::gpu_slhdsa128s;

namespace {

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

struct digest_vector {
    data_chunk public_key = bytes_of(digest_public_key);
    data_chunk message = bytes_of(digest_message);
    data_chunk signature = bytes_of(digest_signature);
};

// A threshold for the test, and the one there was after it.
struct threshold {
    size_t before = gpu_slhdsa128s::min_batch();
    explicit threshold(size_t n) { gpu_slhdsa128s::set_min_batch(n); }
    ~threshold() { gpu_slhdsa128s::set_min_batch(before); }
};

} // namespace

TEST_CASE("slhdsa128s deferred: a check is verified at once where none may be deferred", "[slhdsa][deferred]") {
    digest_vector const v;
    auto const damaged = with_bit_flipped(v.signature, 100);
    threshold const collecting(1);

    // No collection.
    REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
    REQUIRE_FALSE(slhdsa128s::verify(v.public_key, damaged, v.message));

    // A collection, and no leave to defer.
    deferred::begin();
    REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
    REQUIRE_FALSE(slhdsa128s::verify(v.public_key, damaged, v.message));
    REQUIRE(deferred::pending() == 0);
    REQUIRE(deferred::end().total == 0);
}

TEST_CASE("slhdsa128s deferred: no check is deferred when the device is not to be used", "[slhdsa][deferred]") {
    digest_vector const v;
    threshold const off(0);
    REQUIRE(gpu_slhdsa128s::min_batch() == 0);

    deferred::begin();
    {
        deferred::allow_scope const scope(true);
        REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
        REQUIRE_FALSE(slhdsa128s::verify(v.public_key, with_bit_flipped(v.signature, 100), v.message));
    }
    REQUIRE(deferred::pending() == 0);
    REQUIRE(deferred::end().total == 0);
}

TEST_CASE("slhdsa128s deferred: only a signature over 32 bytes with no context is deferred", "[slhdsa][deferred]") {
    digest_vector const v;
    threshold const collecting(1);
    data_chunk const context{0x00};

    deferred::begin();
    {
        deferred::allow_scope const scope(true);
        // Refused at once, not assumed: the collection could not verify them.
        REQUIRE_FALSE(slhdsa128s::verify(v.public_key, v.signature, byte_span{v.message}.first(31)));
        REQUIRE_FALSE(slhdsa128s::verify(v.public_key, v.signature, v.message, context));
        REQUIRE_FALSE(slhdsa128s::verify(byte_span{v.public_key}.first(31), v.signature, v.message));
        REQUIRE_FALSE(slhdsa128s::verify(v.public_key, byte_span{v.signature}.first(100), v.message));
        REQUIRE(deferred::pending() == 0);

        REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
        REQUIRE(deferred::pending() == 1);
    }
    auto const collected = deferred::end();
    REQUIRE(collected.total == 1);
    REQUIRE(collected.invalid == 0);
}

TEST_CASE("slhdsa128s deferred: the collection gives the verdicts", "[slhdsa][deferred]") {
    digest_vector const v;
    // Below the threshold the collection verifies with the verifier of this
    // library; at it, on the device, and with that verifier where there is no
    // device.
    for (auto const min_batch : {size_t(1), size_t(4), size_t(1000)}) {
        INFO("threshold " << min_batch);
        threshold const collecting(min_batch);

        deferred::begin();
        {
            deferred::allow_scope const scope(true);
            // Assumed valid, every one.
            REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
            REQUIRE(slhdsa128s::verify(v.public_key, with_bit_flipped(v.signature, 7000), v.message));
            REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
            REQUIRE(slhdsa128s::verify(v.public_key, v.signature, with_bit_flipped(v.message, 3)));
            REQUIRE(slhdsa128s::verify(with_bit_flipped(v.public_key, 20), v.signature, v.message));
            REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
        }
        REQUIRE(deferred::pending() == 6);
        auto const collected = deferred::end();
        REQUIRE(collected.total == 6);
        REQUIRE(collected.invalid == 3);
        REQUIRE_FALSE(deferred::active());
    }
}

TEST_CASE("slhdsa128s deferred: a collection restarted holds nothing of the one before", "[slhdsa][deferred]") {
    digest_vector const v;
    threshold const collecting(1);

    deferred::begin();
    {
        deferred::allow_scope const scope(true);
        REQUIRE(slhdsa128s::verify(v.public_key, with_bit_flipped(v.signature, 1), v.message));
    }
    deferred::begin();
    REQUIRE(deferred::pending() == 0);
    auto const collected = deferred::end();
    REQUIRE(collected.total == 0);
    REQUIRE(collected.invalid == 0);
}

TEST_CASE("slhdsa128s deferred: a large collection on the device", "[slhdsa][deferred][gpu]") {
    if ( ! gpu_slhdsa128s::available()) SKIP("no device");
    digest_vector const v;
    // The threshold of the device itself, which the environment can turn off.
    if (gpu_slhdsa128s::min_batch() == 0) SKIP("the device is turned off");

    deferred::begin();
    size_t damaged = 0;
    {
        deferred::allow_scope const scope(true);
        for (size_t i = 0; i < 300; ++i) {
            if (i % 37 == 5) {
                REQUIRE(slhdsa128s::verify(v.public_key, with_bit_flipped(v.signature, 16 * i), v.message));
                ++damaged;
            } else {
                REQUIRE(slhdsa128s::verify(v.public_key, v.signature, v.message));
            }
        }
    }
    auto const collected = deferred::end();
    REQUIRE(collected.total == 300);
    REQUIRE(collected.invalid == damaged);
}
