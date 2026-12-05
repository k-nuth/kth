// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_INFRASTRUCTURE_MATH_SLHDSA_HPP
#define KTH_INFRASTRUCTURE_MATH_SLHDSA_HPP

#if ! defined(KTH_WITH_HYBRID_SIGNATURES)
#error "Hybrid signatures are an optional feature: build with the Conan option hybrid_signatures=True."
#endif

// Verification of SLH-DSA-SHA2-128s signatures (NIST FIPS 205), the stateless
// hash-based scheme: its security rests on SHA-256 alone.
//
// Only verification is here. It reads public data, so nothing in it has to
// run in constant time.

#include <cstddef>

#include <kth/infrastructure/define.hpp>
#include <kth/infrastructure/utility/data.hpp>

namespace kth::slhdsa128s {

// PK.seed and PK.root, 16 bytes each.
inline constexpr size_t public_key_size = 32;
inline constexpr size_t signature_size = 7856;
inline constexpr size_t max_context_size = 255;

// Whether `signature` is the signature of `message` under `public_key`, as
// slh_verify of FIPS 205 (Algorithm 24) decides it. `context` is the context
// string the signer bound the signature to, empty when it gave none.
//
// False for a public key or a signature of another size, and for a context
// longer than max_context_size.
[[nodiscard]] KI_API
bool verify(byte_span public_key, byte_span signature, byte_span message, byte_span context = {});

} // namespace kth::slhdsa128s

#endif // KTH_INFRASTRUCTURE_MATH_SLHDSA_HPP
