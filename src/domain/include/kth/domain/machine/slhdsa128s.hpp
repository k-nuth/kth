// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_DOMAIN_MACHINE_SLHDSA128S_HPP_
#define KTH_DOMAIN_MACHINE_SLHDSA128S_HPP_

#include <kth/domain/define.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/infrastructure/utility/data.hpp>

#if defined(KTH_CURRENCY_BCH)

namespace kth::domain::machine {

/// Verify a NIST FIPS 205 SLH-DSA-SHA2-128s signature (pure `slh_verify`,
/// Algorithm 24, empty context) over a raw 32-byte digest, as CHIP-2026-06
/// defines it for the check-signature opcodes.
///
/// `native_pubkey` is the 32-byte key (PK.seed || PK.root), without the 0x08
/// registry type byte; `signature` is the 7,856-byte signature. Returns false
/// for any other size. Hash-only (SHA-256), deterministic, no allocation.
[[nodiscard]]
KD_API bool verify_slhdsa128s(byte_span native_pubkey, byte_span signature, hash_digest const& digest);

/// The same over an arbitrary message and context (at most 255 bytes), as the
/// NIST ACVP sigVer vectors need.
[[nodiscard]]
KD_API bool verify_slhdsa128s_message(byte_span native_pubkey, byte_span signature, byte_span message, byte_span context);

} // namespace kth::domain::machine

#endif // KTH_CURRENCY_BCH

#endif // KTH_DOMAIN_MACHINE_SLHDSA128S_HPP_
