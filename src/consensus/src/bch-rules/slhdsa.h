// Copyright (c) 2026 The Bitcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <uint256.h>

#include <cstdint>
#include <span>
#include <vector>

/**
 * Thin C++ wrapper around the vendored slhdsa-c library (src/slhdsa/),
 * specialized to NIST FIPS 205 SLH-DSA-SHA2-128s. Used by the Upgrade 13
 * signature-scheme registry.
 *
 * Consensus definition: an SLH-DSA-SHA2-128s signature is valid iff NIST
 * FIPS 205 pure `slh_verify` (Algorithm 24) accepts it over the raw 32-byte
 * BCH sighash / OP_CHECKDATASIG digest with an empty domain-separation context
 * (`ctx = ""`, so M' = 0x00 || 0x00 || digest). Verification is hash-only
 * (SHA-256), deterministic, and has no RNG dependency.
 */
namespace slhdsa128s {

/** Security parameter n in bytes. */
static constexpr size_t N = 16;
/** Native public key size (PK.seed || PK.root); no inner header byte. */
static constexpr size_t PUBKEY_SIZE = 2 * N;
/** Script-level registry type byte for this scheme (see script/sigschemes.h). */
static constexpr uint8_t TYPE_BYTE = 0x08;
/** On-chain public key size: TYPE_BYTE followed by the native key. */
static constexpr size_t PREFIXED_PUBKEY_SIZE = 1 + PUBKEY_SIZE;
/** Fixed signature size. */
static constexpr size_t SIG_SIZE = 7856;
/** Encoded secret key size (SK.seed || SK.prf || PK.seed || PK.root). */
static constexpr size_t SECKEY_SIZE = 4 * N;
/** Key-generation seed size (3 * n: SK.seed || SK.prf || PK.seed). */
static constexpr size_t SEED_SIZE = 3 * N;

/**
 * Per-component VM-limits sigcheck cost (see doc/sig-schemes.md). SLH-DSA
 * WOTS+ verification work is input-dependent: adversarial low-nibble inputs
 * require up to ~1.8x average SHA-256 compressions (~3,890 vs ~2,158), or
 * ~25x a secp256k1 Schnorr verify in portable C. Billed at 32 with margin
 * (consensus-affecting; lowering it is a consensus relaxation).
 */
static constexpr unsigned SIGCHECK_COST = 32;

/** Verify a pure FIPS 205 SLH-DSA-SHA2-128s signature (empty context) over a
 *  32-byte digest. `pubkey` is the 32-byte native key. */
bool Verify(std::span<const uint8_t> pubkey, std::span<const uint8_t> sig, const uint256 &hash);

/** Verify a pure FIPS 205 SLH-DSA-SHA2-128s signature over an arbitrary message
 *  and domain-separation context (max 255 bytes). Exposed for NIST ACVP tests. */
bool VerifyMessage(std::span<const uint8_t> pubkey, std::span<const uint8_t> sig,
                   std::span<const uint8_t> msg, std::span<const uint8_t> ctx = {});

// Test/helper-only (not used in consensus code):

/** Generate a fresh key pair using BCHN's CSPRNG (GetStrongRandBytes). */
bool Keygen(std::vector<uint8_t> &seckeyOut, std::vector<uint8_t> &pubkeyOut);

/** Deterministically derive a key pair from `seed`. A 48-byte seed is passed
 *  directly as SK.seed || SK.prf || PK.seed (matching FIPS 205 Algorithm 18 /
 *  NIST ACVP); any other non-empty seed length is expanded with a SHA-256
 *  counter KDF so PK.seed is never zero-padded. Returns false (and clears the
 *  output vectors) if `seed` is empty or keygen fails. */
bool KeygenSeeded(std::span<const uint8_t> seed, std::vector<uint8_t> &seckeyOut,
                  std::vector<uint8_t> &pubkeyOut);

/** Hedged pure FIPS 205 signing (empty context) using BCHN's CSPRNG for addrnd. */
bool Sign(std::span<const uint8_t> seckey, const uint256 &hash, std::vector<uint8_t> &sigOut);

/** Deterministic pure FIPS 205 signing (empty context, addrnd = NULL). */
bool SignDeterministic(std::span<const uint8_t> seckey, const uint256 &hash, std::vector<uint8_t> &sigOut);

/** Pure FIPS 205 signing over an arbitrary message and context. If `addrnd` is
 *  empty, signing is deterministic; otherwise `addrnd` must be exactly N (16) bytes. */
bool SignMessage(std::span<const uint8_t> seckey, std::span<const uint8_t> msg,
                 std::span<const uint8_t> ctx, std::span<const uint8_t> addrnd,
                 std::vector<uint8_t> &sigOut);

} // namespace slhdsa128s
