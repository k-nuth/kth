// Copyright (c) 2026 The Bitcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <slhdsa.h>

#include <crypto/sha256.h>
#include <random.h>
#include <slhdsa/sha2_api.h>
#include <slhdsa/slh_dsa.h>
#include <support/cleanse.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>

// extern "C" trampoline matching sha2_256_transform_fn language linkage (ISO C++ [dcl.link]/1).
extern "C" void SlhdsaSha256Transform(uint32_t state[8], const uint8_t block[64]) {
    SHA256Transform(state, block);
}

namespace slhdsa128s {

namespace {

// Route slhdsa-c's SHA-256 block compression through BCHN's runtime-detected
// SHA256Transform (SHA-NI / SSE4 on x86_64, portable fallback otherwise).
const bool g_slhdsa_sha256_hook_registered = [] {
    sha2_256_set_transform(&SlhdsaSha256Transform);
    return true;
}();

// Expand an arbitrary-length seed into SEED_SIZE (48) bytes via SHA-256 counter
// KDF so PK.seed is never zero-padded. Exact 48-byte seeds are passed verbatim
// so callers can reproduce NIST FIPS 205 Algorithm 18 / ACVP keyGen vectors.
void DeriveSeed48(std::span<const uint8_t> seed, std::array<uint8_t, SEED_SIZE> &out) {
    if (seed.size() == SEED_SIZE) {
        std::copy_n(seed.begin(), SEED_SIZE, out.begin());
        return;
    }
    static constexpr uint8_t domain[] = "BCH-SLHDSA-128s-KEYGEN";
    uint8_t block[CSHA256::OUTPUT_SIZE];
    CSHA256 hasher;
    for (uint8_t ctr = 0; ctr < 2; ++ctr) {
        hasher.Reset()
              .Write(domain, sizeof(domain) - 1)
              .Write(&ctr, 1)
              .Write(seed.data(), seed.size())
              .Finalize(block);
        std::memcpy(out.data() + ctr * 32, block, ctr == 0 ? 32 : 16);
    }
    memory_cleanse(block, sizeof(block));
    memory_cleanse(&hasher, sizeof(hasher));
}

} // namespace

bool VerifyMessage(std::span<const uint8_t> pubkey, std::span<const uint8_t> sig,
                   std::span<const uint8_t> msg, std::span<const uint8_t> ctx) {
    if (pubkey.size() != PUBKEY_SIZE || sig.size() != SIG_SIZE || ctx.size() > 255u) {
        return false;
    }
    return slh_verify(msg.data(), msg.size(), sig.data(), sig.size(),
                      ctx.empty() ? nullptr : ctx.data(), ctx.size(),
                      pubkey.data(), &slh_dsa_sha2_128s) == 1;
}

bool Verify(std::span<const uint8_t> pubkey, std::span<const uint8_t> sig, const uint256 &hash) {
    return VerifyMessage(pubkey, sig, std::span<const uint8_t>{hash.data(), hash.size()}, {});
}

bool Keygen(std::vector<uint8_t> &seckeyOut, std::vector<uint8_t> &pubkeyOut) {
    // GetStrongRandBytes caps single calls at 32 bytes; draw 32 + 16 = 48 bytes.
    std::array<uint8_t, SEED_SIZE> seed{};
    static_assert(SEED_SIZE == 48, "Expected 48-byte SLH-DSA-128s seed");
    GetStrongRandBytes(seed.data(), 32);
    GetStrongRandBytes(seed.data() + 32, 16);
    const bool ok = KeygenSeeded(seed, seckeyOut, pubkeyOut);
    memory_cleanse(seed.data(), seed.size());
    return ok;
}

bool KeygenSeeded(std::span<const uint8_t> seed, std::vector<uint8_t> &seckeyOut,
                  std::vector<uint8_t> &pubkeyOut) {
    if (!seckeyOut.empty()) {
        memory_cleanse(seckeyOut.data(), seckeyOut.size());
    }
    if (seed.empty()) {
        seckeyOut.clear();
        pubkeyOut.clear();
        return false;
    }
    std::array<uint8_t, SEED_SIZE> s{};
    DeriveSeed48(seed, s);
    seckeyOut.resize(SECKEY_SIZE);
    pubkeyOut.resize(PUBKEY_SIZE);
    const int rc = slh_keygen_internal(seckeyOut.data(), pubkeyOut.data(),
                                       s.data(), s.data() + N, s.data() + 2 * N,
                                       &slh_dsa_sha2_128s);
    memory_cleanse(s.data(), s.size());
    if (rc != 0) {
        memory_cleanse(seckeyOut.data(), seckeyOut.size());
        seckeyOut.clear();
        pubkeyOut.clear();
        return false;
    }
    return true;
}

bool SignMessage(std::span<const uint8_t> seckey, std::span<const uint8_t> msg,
                 std::span<const uint8_t> ctx, std::span<const uint8_t> addrnd,
                 std::vector<uint8_t> &sigOut) {
    if (seckey.size() != SECKEY_SIZE || ctx.size() > 255u || (!addrnd.empty() && addrnd.size() != N)) {
        sigOut.clear();
        return false;
    }
    sigOut.resize(SIG_SIZE);
    const size_t siglen = slh_sign(sigOut.data(), msg.data(), msg.size(),
                                   ctx.empty() ? nullptr : ctx.data(), ctx.size(),
                                   seckey.data(),
                                   addrnd.empty() ? nullptr : addrnd.data(),
                                   &slh_dsa_sha2_128s);
    if (siglen != SIG_SIZE) {
        sigOut.clear();
        return false;
    }
    return true;
}

bool Sign(std::span<const uint8_t> seckey, const uint256 &hash, std::vector<uint8_t> &sigOut) {
    std::array<uint8_t, N> addrnd{};
    GetStrongRandBytes(addrnd.data(), addrnd.size());
    const bool ok = SignMessage(seckey, std::span<const uint8_t>{hash.data(), hash.size()}, {}, addrnd, sigOut);
    memory_cleanse(addrnd.data(), addrnd.size());
    return ok;
}

bool SignDeterministic(std::span<const uint8_t> seckey, const uint256 &hash, std::vector<uint8_t> &sigOut) {
    return SignMessage(seckey, std::span<const uint8_t>{hash.data(), hash.size()}, {}, {}, sigOut);
}

} // namespace slhdsa128s
