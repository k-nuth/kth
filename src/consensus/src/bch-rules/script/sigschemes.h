// Copyright (c) 2026 The Bitcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <script/container_types.h>

#include <cstdint>
#include <optional>
#include <utility>

/**
 * Upgrade 13 signature-scheme registry and compound (hybrid) key/signature
 * grammar. See doc/sig-schemes.md for the normative description.
 *
 * Atomic public keys are self-typed by their first byte (0x02/0x03/0x04
 * secp256k1; 0x06/0x07 reserved; 0x08 SLH-DSA-SHA2-128s). Under the initial
 * scheme policy, non-secp registry keys are valid only as the second leg of a
 * canonical secp256k1 + registry compound key (SECP256K1 < SLHDSA128S);
 * standalone atomic non-secp keys are rejected as PUBKEYTYPE.
 */
namespace sigschemes {

enum class Scheme {
    SECP256K1 = 0,
    SLHDSA128S = 1,
};

struct SchemeInfo {
    Scheme scheme;
    unsigned sigCheckCost; //!< per-component sigchecks units
};

struct CompoundKey {
    ByteView first, second;
    SchemeInfo infoA, infoB;
};

/** Parse an atomic registry component (used internally by compound parsing and
 *  per-leg verification); returns nullopt for unknown, wrong-sized, or compound elements. */
std::optional<SchemeInfo> ParsePubKey(const ByteView &pubkey);

/** Split a canonical two-component compound public key (secp256k1 + registry), or nullopt. */
std::optional<CompoundKey> ParseCompound(const ByteView &element);

inline bool IsCompoundCandidate(const ByteView &element) {
    return ParseCompound(element).has_value();
}

/** True iff `pubkey` is valid as a standalone on-chain public-key element under
 *  the active policy (atomic secp256k1, or canonical compound key). */
inline bool IsValidPubKey(const ByteView &pubkey) {
    if (const auto info = ParsePubKey(pubkey)) {
        return info->scheme == Scheme::SECP256K1;
    }
    return ParseCompound(pubkey).has_value();
}

/** Split a compound signature body (outer hashtype byte stripped) into its two legs, or nullopt. */
std::optional<std::pair<ByteView, ByteView>> SplitCompoundSig(const ByteView &sigBody, Scheme a, Scheme b);

/** Minimum serialized transaction signature size (including outer hashtype byte) for a valid pubkey. */
std::optional<size_t> MinTxSigSize(const ByteView &pubkey);

/** Sigcheck cost of verifying against `pubkey` (1 pre-Upgrade13 or on non-compound input). */
unsigned SigCheckCount(const ByteView &pubkey, uint32_t flags);

} // namespace sigschemes
