// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_INFRASTRUCTURE_MATH_SLHDSA_HPP
#define KTH_INFRASTRUCTURE_MATH_SLHDSA_HPP

#if ! defined(KTH_WITH_HYBRID_SIGNATURES)
#error "Hybrid signatures are an optional feature: build with the Conan option hybrid_signatures=True."
#endif

// SLH-DSA-SHA2-128s signatures (NIST FIPS 205), the stateless hash-based
// scheme: its security rests on SHA-256 alone.
//
// Verification reads public data, so nothing in it has to run in constant
// time. Key generation and signing use the secret key only as input of
// SHA-256: what they branch on and index with comes from the message digest
// and the signature, which are public.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <kth/infrastructure/define.hpp>
#include <kth/infrastructure/utility/data.hpp>

namespace kth::slhdsa128s {

// PK.seed and PK.root, 16 bytes each.
inline constexpr size_t public_key_size = 32;
inline constexpr size_t signature_size = 7856;
inline constexpr size_t max_context_size = 255;
// SK.seed, SK.prf, PK.seed and PK.root, 16 bytes each.
inline constexpr size_t secret_key_size = 64;
inline constexpr size_t seed_size = 16;

using seed = std::span<uint8_t const, seed_size>;
using secret_key_bytes = std::array<uint8_t, secret_key_size>;
using public_key_bytes = std::array<uint8_t, public_key_size>;
using signature_bytes = std::array<uint8_t, signature_size>;

struct key_pair {
    secret_key_bytes secret_key;
    public_key_bytes public_key;
};

// Whether `signature` is the signature of `message` under `public_key`, as
// slh_verify of FIPS 205 (Algorithm 24) decides it. `context` is the context
// string the signer bound the signature to, empty when it gave none.
//
// False for a public key or a signature of another size, and for a context
// longer than max_context_size.
[[nodiscard]] KI_API
bool verify(byte_span public_key, byte_span signature, byte_span message, byte_span context = {});

// The key pair of three seeds, as slh_keygen_internal of FIPS 205
// (Algorithm 18) derives it. The seeds have to come from a cryptographic
// random generator, each on its own: who knows `secret_seed` signs for the key.
[[nodiscard]] KI_API
key_pair generate_key_pair(seed secret_seed, seed secret_prf, seed public_seed);

// The signature of `message` under `key`, bound to `context`, as slh_sign of
// FIPS 205 (Algorithm 22) makes it in its deterministic variant: the same
// input always gives the same signature.
//
// Nothing for a context longer than max_context_size, and for a secret key
// whose public half is not the one of its secret half.
[[nodiscard]] KI_API
std::optional<signature_bytes> sign(std::span<uint8_t const, secret_key_size> key, byte_span message, byte_span context = {});

// The same with `randomness` mixed into the signature, the hedged variant: a
// signature that differs each time, from fresh random bytes.
[[nodiscard]] KI_API
std::optional<signature_bytes> sign(std::span<uint8_t const, secret_key_size> key, byte_span message, byte_span context, seed randomness);

} // namespace kth::slhdsa128s

#endif // KTH_INFRASTRUCTURE_MATH_SLHDSA_HPP
