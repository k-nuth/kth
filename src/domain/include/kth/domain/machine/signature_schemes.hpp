// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_DOMAIN_MACHINE_SIGNATURE_SCHEMES_HPP
#define KTH_DOMAIN_MACHINE_SIGNATURE_SCHEMES_HPP

#if ! defined(KTH_WITH_HYBRID_SIGNATURES)
#error "Hybrid signatures are an optional feature: build with the Conan option hybrid_signatures=True."
#endif

// The signature schemes of CHIP-2026-06 "Post-Quantum and Hybrid Signatures",
// and how a public key and a signature that use two of them are laid out.
//
// A public key names its scheme in its first byte: 0x02, 0x03 and 0x04 are
// secp256k1, 0x08 is SLH-DSA-SHA2-128s (NIST FIPS 205). A compound key is two
// keys of different schemes, one after the other, and its signature is one
// signature of each, in the same order.
//
// The CHIP is a draft. Nothing here decides when its rules apply.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include <kth/domain/constants.hpp>
#include <kth/infrastructure/math/slhdsa.hpp>
#include <kth/infrastructure/utility/data.hpp>

namespace kth::domain::machine {

// The declaration order is the canonical one: a compound key lists its
// schemes in ascending order.
enum class signature_scheme : uint8_t {
    secp256k1 = 0,
    slhdsa128s = 1,
};

struct signature_scheme_info {
    signature_scheme scheme;
    // What one verification costs, in signature checks.
    uint32_t sig_check_cost;

    friend constexpr
    bool operator==(signature_scheme_info const&, signature_scheme_info const&) = default;
};

inline constexpr size_t secp256k1_compressed_key_size = 33;
inline constexpr size_t secp256k1_uncompressed_key_size = 65;

inline constexpr uint8_t slhdsa128s_key_type = 0x08;
// PK.seed and PK.root, 16 bytes each.
inline constexpr size_t slhdsa128s_native_key_size = kth::slhdsa128s::public_key_size;
// The type byte and the native key.
inline constexpr size_t slhdsa128s_key_size = 1 + slhdsa128s_native_key_size;
inline constexpr size_t slhdsa128s_signature_size = kth::slhdsa128s::signature_size;
inline constexpr uint32_t slhdsa128s_sig_check_cost = 32;

// A secp256k1 signature inside a compound one is never shorter than this: the
// shortest strict DER signature, 8 bytes, and the byte that gives its size.
inline constexpr size_t secp256k1_min_framed_signature_size = 9;

struct compound_key {
    byte_span first;
    byte_span second;
    signature_scheme_info first_info;
    signature_scheme_info second_info;

    [[nodiscard]]
    constexpr uint32_t sig_check_cost() const {
        return first_info.sig_check_cost + second_info.sig_check_cost;
    }
};

// The two signatures of a compound one, in the order of the key's components.
struct compound_signature {
    byte_span first;
    byte_span second;
};

namespace detail {

struct key_layout {
    signature_scheme_info info;
    size_t size;
};

// One piece read from the front of a span, and what follows it.
struct taken {
    byte_span value;
    byte_span rest;
};

struct taken_key {
    byte_span value;
    signature_scheme_info info;
    byte_span rest;
};

[[nodiscard]]
constexpr std::optional<key_layout> key_layout_of(uint8_t type) {
    switch (type) {
        case 0x02:
        case 0x03:
            return key_layout{{signature_scheme::secp256k1, 1}, secp256k1_compressed_key_size};
        case 0x04:
            return key_layout{{signature_scheme::secp256k1, 1}, secp256k1_uncompressed_key_size};
        case slhdsa128s_key_type:
            return key_layout{{signature_scheme::slhdsa128s, slhdsa128s_sig_check_cost}, slhdsa128s_key_size};
        default:
            return std::nullopt;
    }
}

// The size of every signature of a scheme. None for secp256k1, whose
// signature is a 64-byte Schnorr one or a DER one of variable size.
[[nodiscard]]
constexpr std::optional<size_t> fixed_signature_size(signature_scheme scheme) {
    switch (scheme) {
        case signature_scheme::slhdsa128s:
            return slhdsa128s_signature_size;
        case signature_scheme::secp256k1:
            return std::nullopt;
    }
    return std::nullopt;
}

// The fewest bytes a signature of a scheme takes inside a compound one.
[[nodiscard]]
constexpr size_t min_signature_size_in_compound(signature_scheme scheme) {
    return fixed_signature_size(scheme).value_or(secp256k1_min_framed_signature_size);
}

[[nodiscard]]
constexpr std::optional<taken> take(byte_span from, size_t size) {
    if (from.size() < size) {
        return std::nullopt;
    }
    return taken{from.first(size), from.subspan(size)};
}

// A size and then that many bytes, as a script pushes data: one byte for 1 to
// 75, 0x4c and one byte for 76 to 255, 0x4d and two bytes for 256 to 65535.
// Only the shortest form of each size is accepted, and never an empty value.
[[nodiscard]]
constexpr std::optional<taken> take_framed(byte_span from) {
    if (from.empty()) {
        return std::nullopt;
    }
    auto const opcode = from[0];
    auto const body = from.subspan(1);
    if (opcode >= 0x01 && opcode <= 0x4b) {
        return take(body, opcode);
    }
    if (opcode == 0x4c) {
        if (body.size() < 1 || body[0] <= 0x4b) {
            return std::nullopt;
        }
        return take(body.subspan(1), body[0]);
    }
    if (opcode == 0x4d) {
        if (body.size() < 2) {
            return std::nullopt;
        }
        auto const size = size_t(body[0]) | (size_t(body[1]) << 8);
        if (size <= 0xff) {
            return std::nullopt;
        }
        return take(body.subspan(2), size);
    }
    return std::nullopt;
}

// A signature of a fixed size is written bare. Any other is framed.
[[nodiscard]]
constexpr std::optional<taken> take_signature(byte_span from, signature_scheme scheme) {
    if (auto const size = fixed_signature_size(scheme)) {
        return take(from, *size);
    }
    return take_framed(from);
}

[[nodiscard]]
constexpr std::optional<taken_key> take_key(byte_span from) {
    if (from.empty()) {
        return std::nullopt;
    }
    auto const layout = key_layout_of(from[0]);
    if ( ! layout) {
        return std::nullopt;
    }
    auto const key = take(from, layout->size);
    if ( ! key) {
        return std::nullopt;
    }
    return taken_key{key->value, layout->info, key->rest};
}

} // namespace detail

// The scheme of a single key. None for an unknown type, a wrong size, or a
// compound key.
[[nodiscard]]
constexpr std::optional<signature_scheme_info> parse_public_key(byte_span key) {
    if (key.empty()) {
        return std::nullopt;
    }
    auto const layout = detail::key_layout_of(key[0]);
    if ( ! layout || key.size() != layout->size) {
        return std::nullopt;
    }
    return layout->info;
}

// The two components of a compound key. The first is a secp256k1 key and the
// second a key of a later scheme; nothing else is a compound key.
[[nodiscard]]
constexpr std::optional<compound_key> parse_compound_key(byte_span element) {
    auto const first = detail::take_key(element);
    if ( ! first || first->rest.empty()) {
        return std::nullopt;
    }
    auto const second = detail::take_key(first->rest);
    if ( ! second || ! second->rest.empty()) {
        return std::nullopt;
    }
    if (first->info.scheme != signature_scheme::secp256k1) {
        return std::nullopt;
    }
    if (std::to_underlying(first->info.scheme) >= std::to_underlying(second->info.scheme)) {
        return std::nullopt;
    }
    // Its shortest signature, with the signature hash type, has to fit in a
    // stack element.
    auto const min_signature_size = detail::min_signature_size_in_compound(first->info.scheme)
        + detail::min_signature_size_in_compound(second->info.scheme) + 1;
    if (min_signature_size > kth::may2025::max_push_data_size) {
        return std::nullopt;
    }
    return compound_key{first->value, second->value, first->info, second->info};
}

// Whether a script may use this element as a public key: a secp256k1 key or a
// compound key. A key of another scheme is not valid on its own.
[[nodiscard]]
constexpr bool is_valid_public_key(byte_span key) {
    if (auto const info = parse_public_key(key)) {
        return info->scheme == signature_scheme::secp256k1;
    }
    return parse_compound_key(key).has_value();
}

// The two signatures of a compound one, which must hold nothing else. The
// signature hash type of a transaction signature is not part of it.
[[nodiscard]]
constexpr std::optional<compound_signature> split_compound_signature(byte_span signature, signature_scheme first, signature_scheme second) {
    auto const head = detail::take_signature(signature, first);
    if ( ! head) {
        return std::nullopt;
    }
    auto const tail = detail::take_signature(head->rest, second);
    if ( ! tail || ! tail->rest.empty()) {
        return std::nullopt;
    }
    return compound_signature{head->value, tail->value};
}

} // namespace kth::domain::machine

#endif // KTH_DOMAIN_MACHINE_SIGNATURE_SCHEMES_HPP
