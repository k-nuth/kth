// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_INFRASTRUCTURE_FORMATS_BASE_32_HPP
#define KTH_INFRASTRUCTURE_FORMATS_BASE_32_HPP

#include <expected>
#include <string>
#include <string_view>

#include <kth/infrastructure/define.hpp>
#include <kth/infrastructure/utility/data.hpp>

namespace kth {

enum class base32_errc {
    invalid_character,
    invalid_length,
    invalid_padding
};

/// RFC 4648 base32 in the lower-case alphabet and without padding characters,
/// as I2P b32 and Tor v3 names spell it.
/// Allocates the result; allocation failures may throw.
[[nodiscard]] KI_API std::string encode_base32(byte_span input);

/// The inverse of encode_base32, and only of it, so each byte string has one
/// text: `invalid_character` for anything outside the lower-case alphabet,
/// padding characters included; `invalid_length` for a length no input
/// encodes to (1, 3 or 6 characters past a multiple of 8); `invalid_padding`
/// when the unused bits of the last character are not zero.
/// Allocates the result; allocation failures may throw.
[[nodiscard]] KI_API std::expected<data_chunk, base32_errc> decode_base32(std::string_view input);

} // namespace kth

#endif
