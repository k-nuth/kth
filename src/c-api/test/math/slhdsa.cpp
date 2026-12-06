// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <kth/capi/slhdsa.h>
#include <kth/infrastructure/math/slhdsa.hpp>

namespace {

namespace slhdsa = kth::slhdsa128s;

kth_slhdsa128s_seed_t filled(uint8_t byte) {
    kth_slhdsa128s_seed_t out;
    std::memset(out.data, byte, sizeof(out.data));
    return out;
}

struct keys {
    kth_slhdsa128s_secret_key_t secret{};
    kth_slhdsa128s_public_key_t public_{};

    keys() {
        kth_slhdsa128s_generate_key_pair(&secret, &public_, filled(0x11), filled(0x22), filled(0x33));
    }
};

std::vector<uint8_t> const message{0x6b, 0x6e, 0x75, 0x74, 0x68};
std::vector<uint8_t> const context{0x01, 0x02, 0x03};

bool verifies(keys const& k, kth_slhdsa128s_signature_t const& s, std::vector<uint8_t> const& msg, std::vector<uint8_t> const& ctx) {
    return kth_slhdsa128s_verify(k.public_.data, sizeof(k.public_.data), s.data, sizeof(s.data),
        msg.empty() ? nullptr : msg.data(), msg.size(), ctx.empty() ? nullptr : ctx.data(), ctx.size()) != 0;
}

bool same(kth_slhdsa128s_signature_t const& a, kth_slhdsa128s_signature_t const& b) {
    return std::ranges::equal(a.data, b.data);
}

} // namespace

TEST_CASE("C API slhdsa128s: the key pair is the one of the library", "[capi][slhdsa]") {
    keys const k;
    auto const expected = slhdsa::generate_key_pair(
        slhdsa::seed{filled(0x11).data}, slhdsa::seed{filled(0x22).data}, slhdsa::seed{filled(0x33).data});
    REQUIRE(std::ranges::equal(k.secret.data, expected.secret_key));
    REQUIRE(std::ranges::equal(k.public_.data, expected.public_key));
}

TEST_CASE("C API slhdsa128s: a signature is the one of the library and verifies", "[capi][slhdsa]") {
    keys const k;

    kth_slhdsa128s_signature_t plain{};
    REQUIRE(kth_slhdsa128s_sign(&plain, k.secret, message.data(), message.size(), nullptr, 0) != 0);
    REQUIRE(std::ranges::equal(plain.data, *slhdsa::sign(k.secret.data, message)));
    REQUIRE(verifies(k, plain, message, {}));
    REQUIRE_FALSE(verifies(k, plain, message, context));

    kth_slhdsa128s_signature_t bound{};
    REQUIRE(kth_slhdsa128s_sign(&bound, k.secret, message.data(), message.size(), context.data(), context.size()) != 0);
    REQUIRE(std::ranges::equal(bound.data, *slhdsa::sign(k.secret.data, message, context)));
    REQUIRE(verifies(k, bound, message, context));
    REQUIRE_FALSE(verifies(k, bound, message, {}));
}

TEST_CASE("C API slhdsa128s: an empty message is signed and verified", "[capi][slhdsa]") {
    keys const k;
    kth_slhdsa128s_signature_t s{};
    REQUIRE(kth_slhdsa128s_sign(&s, k.secret, nullptr, 0, nullptr, 0) != 0);
    REQUIRE(verifies(k, s, {}, {}));
    REQUIRE_FALSE(verifies(k, s, message, {}));
}

TEST_CASE("C API slhdsa128s: the hedged signature takes the random bytes it is given", "[capi][slhdsa]") {
    keys const k;
    auto const randomness = filled(0xa5);

    kth_slhdsa128s_signature_t hedged{};
    REQUIRE(kth_slhdsa128s_sign_hedged(&hedged, k.secret, message.data(), message.size(),
        context.data(), context.size(), randomness) != 0);
    REQUIRE(std::ranges::equal(hedged.data, *slhdsa::sign(k.secret.data, message, context, slhdsa::seed{randomness.data})));
    REQUIRE(verifies(k, hedged, message, context));

    kth_slhdsa128s_signature_t deterministic{};
    REQUIRE(kth_slhdsa128s_sign(&deterministic, k.secret, message.data(), message.size(), context.data(), context.size()) != 0);
    REQUIRE_FALSE(same(hedged, deterministic));
}

TEST_CASE("C API slhdsa128s: a failed signature writes nothing", "[capi][slhdsa]") {
    keys const k;
    kth_slhdsa128s_signature_t untouched;
    std::memset(untouched.data, 0xee, sizeof(untouched.data));

    SECTION("a context longer than the limit") {
        std::vector<uint8_t> const too_long(KTH_SLHDSA128S_MAX_CONTEXT_SIZE + 1, 0x07);
        auto out = untouched;
        REQUIRE(kth_slhdsa128s_sign(&out, k.secret, message.data(), message.size(), too_long.data(), too_long.size()) == 0);
        REQUIRE(same(out, untouched));
        REQUIRE(kth_slhdsa128s_sign_hedged(&out, k.secret, message.data(), message.size(), too_long.data(), too_long.size(), filled(0xa5)) == 0);
        REQUIRE(same(out, untouched));
    }
    SECTION("a secret key whose halves do not match") {
        auto wrong = k.secret;
        wrong.data[63] ^= 0x01;
        auto out = untouched;
        REQUIRE(kth_slhdsa128s_sign(&out, wrong, message.data(), message.size(), nullptr, 0) == 0);
        REQUIRE(same(out, untouched));
    }
}

TEST_CASE("C API slhdsa128s: sizes other than the scheme's do not verify", "[capi][slhdsa]") {
    keys const k;
    kth_slhdsa128s_signature_t s{};
    REQUIRE(kth_slhdsa128s_sign(&s, k.secret, message.data(), message.size(), nullptr, 0) != 0);
    auto const key_size = sizeof(k.public_.data);
    auto const size = sizeof(s.data);

    REQUIRE(kth_slhdsa128s_verify(k.public_.data, key_size - 1, s.data, size, message.data(), message.size(), nullptr, 0) == 0);
    REQUIRE(kth_slhdsa128s_verify(k.public_.data, key_size, s.data, size - 1, message.data(), message.size(), nullptr, 0) == 0);
    REQUIRE(kth_slhdsa128s_verify(nullptr, 0, s.data, size, message.data(), message.size(), nullptr, 0) == 0);
    REQUIRE(kth_slhdsa128s_verify(k.public_.data, key_size, nullptr, 0, message.data(), message.size(), nullptr, 0) == 0);

    std::vector<uint8_t> const too_long(KTH_SLHDSA128S_MAX_CONTEXT_SIZE + 1, 0x07);
    REQUIRE(kth_slhdsa128s_verify(k.public_.data, key_size, s.data, size, message.data(), message.size(), too_long.data(), too_long.size()) == 0);
}
