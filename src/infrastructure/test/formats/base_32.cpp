// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>
#include <kth/infrastructure.hpp>
#include <kth/infrastructure/formats/base_32.hpp>

#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace kth;

// Start Test Suite: base 32 tests

namespace {

data_chunk bytes_of(std::string_view text) {
    return data_chunk(text.begin(), text.end());
}

// RFC 4648 section 10, in the lower-case alphabet and without the padding.
std::vector<std::pair<std::string_view, std::string_view>> const rfc4648_vectors{
    {"", ""},
    {"f", "my"},
    {"fo", "mzxq"},
    {"foo", "mzxw6"},
    {"foob", "mzxw6yq"},
    {"fooba", "mzxw6ytb"},
    {"foobar", "mzxw6ytboi"},
};

} // namespace

TEST_CASE("base32 encodes the RFC 4648 vectors", "[base 32 tests]") {
    for (auto const& [decoded, encoded] : rfc4648_vectors) {
        CHECK(encode_base32(bytes_of(decoded)) == encoded);
    }
}

TEST_CASE("base32 decodes the RFC 4648 vectors", "[base 32 tests]") {
    for (auto const& [decoded, encoded] : rfc4648_vectors) {
        auto const result = decode_base32(encoded);
        REQUIRE(result);
        CHECK(*result == bytes_of(decoded));
    }
}

TEST_CASE("base32 round-trips every byte value", "[base 32 tests]") {
    data_chunk all(256);
    for (size_t i = 0; i < all.size(); ++i) {
        all[i] = uint8_t(i);
    }
    for (size_t size = 0; size <= all.size(); ++size) {
        data_chunk const input(all.begin(), all.begin() + size);
        auto const result = decode_base32(encode_base32(input));
        REQUIRE(result);
        CHECK(*result == input);
    }
}

// "my" is "f" with zeros in the two unused bits; "mz" sets one of them.
TEST_CASE("base32 refuses nonzero unused bits in the last character", "[base 32 tests]") {
    REQUIRE(decode_base32("my"));
    CHECK(decode_base32("mz") == std::unexpected(base32_errc::invalid_padding));
    CHECK(decode_base32("mzxr") == std::unexpected(base32_errc::invalid_padding));
    CHECK(decode_base32("mzxw7") == std::unexpected(base32_errc::invalid_padding));
    CHECK(decode_base32("mzxw6yr") == std::unexpected(base32_errc::invalid_padding));
}

TEST_CASE("base32 refuses lengths no input encodes to", "[base 32 tests]") {
    CHECK(decode_base32("a") == std::unexpected(base32_errc::invalid_length));
    CHECK(decode_base32("aaa") == std::unexpected(base32_errc::invalid_length));
    CHECK(decode_base32("aaaaaa") == std::unexpected(base32_errc::invalid_length));
    CHECK(decode_base32("aaaaaaaaa") == std::unexpected(base32_errc::invalid_length));
}

TEST_CASE("base32 refuses characters outside the lower-case alphabet", "[base 32 tests]") {
    CHECK(decode_base32("MY") == std::unexpected(base32_errc::invalid_character));
    CHECK(decode_base32("m1") == std::unexpected(base32_errc::invalid_character));
    CHECK(decode_base32("m8") == std::unexpected(base32_errc::invalid_character));
    CHECK(decode_base32("my======") == std::unexpected(base32_errc::invalid_character));
    CHECK(decode_base32("m y ") == std::unexpected(base32_errc::invalid_character));
    CHECK(decode_base32(std::string_view("m\0", 2)) == std::unexpected(base32_errc::invalid_character));
}

// End Test Suite
