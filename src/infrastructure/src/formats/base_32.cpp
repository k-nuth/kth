// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/infrastructure/formats/base_32.hpp>

#include <cstdint>

namespace kth {

namespace {

constexpr std::string_view alphabet = "abcdefghijklmnopqrstuvwxyz234567";

} // namespace

std::string encode_base32(byte_span input) {
    std::string result;
    result.reserve((input.size() * 8 + 4) / 5);
    uint32_t bits = 0;
    uint32_t available = 0;
    for (auto const byte : input) {
        bits = (bits << 8) | byte;
        available += 8;
        while (available >= 5) {
            available -= 5;
            result.push_back(alphabet[(bits >> available) & 31]);
        }
    }
    if (available != 0) {
        result.push_back(alphabet[(bits << (5 - available)) & 31]);
    }
    return result;
}

std::expected<data_chunk, base32_errc> decode_base32(std::string_view input) {
    // Eight characters carry five bytes. A last group of 1, 3 or 6 characters
    // holds no whole byte past the ones before it, so no input encodes to it.
    auto const tail = input.size() % 8;
    if (tail == 1 || tail == 3 || tail == 6) {
        return std::unexpected(base32_errc::invalid_length);
    }
    data_chunk result;
    result.reserve(input.size() * 5 / 8);
    uint32_t bits = 0;
    uint32_t available = 0;
    for (auto const c : input) {
        auto const value = alphabet.find(c);
        if (value == std::string_view::npos) {
            return std::unexpected(base32_errc::invalid_character);
        }
        bits = (bits << 5) | uint32_t(value);
        available += 5;
        if (available >= 8) {
            available -= 8;
            result.push_back(uint8_t(bits >> available));
        }
    }
    // Nonzero unused bits would give a second text for the same bytes.
    if ((bits & ((1u << available) - 1)) != 0) {
        return std::unexpected(base32_errc::invalid_padding);
    }
    return result;
}

} // namespace kth
