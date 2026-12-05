// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_DOMAIN_MACHINE_SIG_SCHEMES_HPP_
#define KTH_DOMAIN_MACHINE_SIG_SCHEMES_HPP_

// CHIP-2026-06 "Post-Quantum and Hybrid Signatures" (BCHN: Upgrade 13,
// SCRIPT_ENABLE_SIG_SCHEMES): the signature-scheme registry and the compound
// (hybrid) public-key / signature grammar. A port of BCHN's
// src/script/sigschemes.{h,cpp} at mainnet-pat/bitcoin-cash-node generic_sig
// @ 08527635 (CHIP v0.2).
//
// Atomic public keys are typed by their first byte: 0x02/0x03/0x04 secp256k1,
// 0x08 SLH-DSA-SHA2-128s (NIST FIPS 205). Under the initial scheme policy a
// non-secp256k1 registry key is valid only as the second component of a
// canonical `secp256k1 + registry` compound key; a standalone 0x08 key is not a
// valid public-key element.
//
// EXPERIMENTAL: the CHIP is a draft and is active on no public network except
// the PQ-Tempnet. The rules are inert unless `bch_sig_schemes` is set.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include <kth/domain/define.hpp>
#include <kth/domain/machine/script_flags.hpp>
#include <kth/infrastructure/utility/data.hpp>

#if defined(KTH_CURRENCY_BCH)

namespace kth::domain::machine::sig_schemes {

/// Canonical scheme order (a compound key lists its schemes in ascending order).
enum class scheme : uint8_t {
    secp256k1 = 0,
    slhdsa128s = 1,
};

struct scheme_info {
    scheme id;
    uint32_t sig_check_cost;    ///< sig-check units per verified component
};

struct compound_key {
    byte_span first;
    byte_span second;
    scheme_info info_a;
    scheme_info info_b;

    [[nodiscard]]
    constexpr uint32_t sig_check_cost() const {
        return info_a.sig_check_cost + info_b.sig_check_cost;
    }
};

// SLH-DSA-SHA2-128s (FIPS 205 Table 2: n = 16).
inline constexpr uint8_t slhdsa128s_type_byte = 0x08;
inline constexpr size_t slhdsa128s_pubkey_size = 32;                                 ///< PK.seed || PK.root
inline constexpr size_t slhdsa128s_prefixed_pubkey_size = 1 + slhdsa128s_pubkey_size; ///< type byte + native key
inline constexpr size_t slhdsa128s_signature_size = 7856;
/// Consensus: sig-check units billed per SLH-DSA-SHA2-128s verification (CHIP section 5).
inline constexpr uint32_t slhdsa128s_sig_check_cost = 32;

inline constexpr size_t secp256k1_compressed_size = 33;
inline constexpr size_t secp256k1_uncompressed_size = 65;

/// Largest stack element after the May 2025 upgrade (BCHN: may2025::MAX_SCRIPT_ELEMENT_SIZE).
inline constexpr size_t max_script_element_size = 10000;

namespace detail {

struct atomic_spec {
    scheme_info info;
    size_t pubkey_size;
};

[[nodiscard]]
constexpr std::optional<atomic_spec> lookup_atomic(uint8_t type_byte) {
    switch (type_byte) {
        case 0x02:
        case 0x03:
            return atomic_spec{{scheme::secp256k1, 1}, secp256k1_compressed_size};
        case 0x04:
            return atomic_spec{{scheme::secp256k1, 1}, secp256k1_uncompressed_size};
        case slhdsa128s_type_byte:
            return atomic_spec{{scheme::slhdsa128s, slhdsa128s_sig_check_cost}, slhdsa128s_prefixed_pubkey_size};
        default:
            return std::nullopt;
    }
}

/// Signature size of a fixed-signature scheme; nullopt for a variable one
/// (secp256k1: DER ECDSA or 64-byte Schnorr), whose compound leg is framed.
[[nodiscard]]
constexpr std::optional<size_t> fixed_signature_size(scheme id) {
    switch (id) {
        case scheme::slhdsa128s:
            return slhdsa128s_signature_size;
        case scheme::secp256k1:
        default:
            return std::nullopt;
    }
}

/// Minimum wire size of a compound signature leg (a framed secp256k1 leg is the
/// shortest strict-DER ECDSA body, 8 bytes, plus its 1-byte length prefix).
[[nodiscard]]
constexpr size_t min_sig_leg_wire_size(scheme id) {
    if (auto const fixed = fixed_signature_size(id)) {
        return *fixed;
    }
    return 9;
}

/// Read one minimally-encoded push (a variable-length compound leg): 0x01-0x4b,
/// OP_PUSHDATA1 (0x4c) for 76-255 bytes, OP_PUSHDATA2 (0x4d) for 256-65535.
[[nodiscard]]
constexpr bool read_push(byte_span& rest, byte_span& out) {
    if (rest.empty()) {
        return false;
    }
    uint8_t const op = rest[0];
    rest = rest.subspan(1);
    size_t len = 0;
    if (op >= 0x01 && op < 0x4c) {
        len = op;
    } else if (op == 0x4c) {
        if (rest.size() < 1) {
            return false;
        }
        len = rest[0];
        rest = rest.subspan(1);
        if (len <= 0x4b) {
            return false;   // non-minimal
        }
    } else if (op == 0x4d) {
        if (rest.size() < 2) {
            return false;
        }
        len = size_t(rest[0]) | (size_t(rest[1]) << 8);
        rest = rest.subspan(2);
        if (len <= 0xff) {
            return false;   // non-minimal
        }
    } else {
        return false;
    }
    if (rest.size() < len) {
        return false;
    }
    out = rest.first(len);
    rest = rest.subspan(len);
    return true;
}

[[nodiscard]]
constexpr bool read_sig_leg(byte_span& rest, scheme id, byte_span& out) {
    if (auto const len = fixed_signature_size(id)) {
        if (rest.size() < *len) {
            return false;
        }
        out = rest.first(*len);
        rest = rest.subspan(*len);
        return true;
    }
    return read_push(rest, out);
}

/// Read one bare fixed-length atomic public-key component.
[[nodiscard]]
constexpr bool read_key_component(byte_span& rest, byte_span& out, scheme_info& info) {
    if (rest.empty()) {
        return false;
    }
    auto const spec = lookup_atomic(rest[0]);
    if ( ! spec || rest.size() < spec->pubkey_size) {
        return false;
    }
    out = rest.first(spec->pubkey_size);
    info = spec->info;
    rest = rest.subspan(spec->pubkey_size);
    return true;
}

} // namespace detail

/// Parse an atomic registry key; nullopt for an unknown type byte, a wrong
/// size, or a compound element.
[[nodiscard]]
constexpr std::optional<scheme_info> parse_pubkey(byte_span pubkey) {
    if (pubkey.empty()) {
        return std::nullopt;
    }
    auto const spec = detail::lookup_atomic(pubkey[0]);
    if ( ! spec || pubkey.size() != spec->pubkey_size) {
        return std::nullopt;
    }
    return spec->info;
}

/// Split a canonical two-component compound public key (`secp256k1 + registry`).
[[nodiscard]]
constexpr std::optional<compound_key> parse_compound(byte_span element) {
    byte_span rest = element;
    byte_span a;
    byte_span b;
    scheme_info info_a{};
    scheme_info info_b{};
    if ( ! detail::read_key_component(rest, a, info_a) || rest.empty()) {
        return std::nullopt;    // unreadable first key, or a lone atomic key
    }
    if ( ! detail::read_key_component(rest, b, info_b) || ! rest.empty()) {
        return std::nullopt;
    }
    // Initial scheme policy: the first component is secp256k1, the second a
    // distinct higher-ordered registry scheme, and the smallest compound
    // signature fits in a stack element.
    if (info_a.id != scheme::secp256k1 ||
        static_cast<int>(info_a.id) >= static_cast<int>(info_b.id) ||
        detail::min_sig_leg_wire_size(info_a.id) + detail::min_sig_leg_wire_size(info_b.id) + 1 > max_script_element_size) {
        return std::nullopt;
    }
    return compound_key{a, b, info_a, info_b};
}

/// True iff `pubkey` is a valid standalone public-key element under the active
/// policy: an atomic secp256k1 key or a canonical compound key.
[[nodiscard]]
constexpr bool is_valid_pubkey(byte_span pubkey) {
    if (auto const info = parse_pubkey(pubkey)) {
        return info->id == scheme::secp256k1;
    }
    return parse_compound(pubkey).has_value();
}

/// Split a compound signature body (trailing sighash-type byte already
/// stripped) into its two legs, in the order of the paired key components.
[[nodiscard]]
constexpr std::optional<std::pair<byte_span, byte_span>> split_compound_sig(byte_span body, scheme a, scheme b) {
    byte_span rest = body;
    byte_span leg_a;
    byte_span leg_b;
    if ( ! detail::read_sig_leg(rest, a, leg_a) || ! detail::read_sig_leg(rest, b, leg_b) || ! rest.empty()) {
        return std::nullopt;
    }
    return std::make_pair(leg_a, leg_b);
}

/// The compound key the sig-schemes rules apply to, if any: nullopt when the
/// upgrade is not active or `pubkey` is not a canonical compound key (in both
/// cases the legacy secp256k1 rules apply unchanged).
[[nodiscard]]
constexpr std::optional<compound_key> active_compound_key(byte_span pubkey, script_flags_t flags) {
    if ((flags & script_flags::bch_sig_schemes) == 0) {
        return std::nullopt;
    }
    return parse_compound(pubkey);
}

// Activation
// ----------------------------------------------------------------------------
// The upgrade activates by median-time-past, like BCHN's
// -upgrade13activationtime. It is not scheduled on any network: the default is
// "never". The node sets it once at start-up from `fork.upgrade13_activation_time`.

inline constexpr uint64_t never_activation_time = std::numeric_limits<uint64_t>::max();

namespace detail {
inline std::atomic<uint64_t> activation_time_value{never_activation_time};
} // namespace detail

inline
void set_activation_time(uint64_t median_time_past) {
    detail::activation_time_value.store(median_time_past, std::memory_order_relaxed);
}

[[nodiscard]] inline
uint64_t activation_time() {
    return detail::activation_time_value.load(std::memory_order_relaxed);
}

} // namespace kth::domain::machine::sig_schemes

#endif // KTH_CURRENCY_BCH

#endif // KTH_DOMAIN_MACHINE_SIG_SCHEMES_HPP_
