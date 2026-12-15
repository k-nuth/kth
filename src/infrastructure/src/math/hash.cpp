// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/infrastructure/math/hash.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cerrno>
#include <new>
#include <stdexcept>

#include "../math/external/crypto_scrypt.h"
#include "../math/external/hmac_sha256.h"
#include "../math/external/hmac_sha512.h"
#include "../math/external/pkcs5_pbkdf2.h"
#include "../math/external/ripemd160.h"
#include "../math/external/sha1.h"
#include "../math/external/sha512.h"

// Bitcoin Core optimized SHA256 implementation
// Uses ARM SHA-NI on Apple Silicon, x86 SHA-NI/AVX2/SSE4 on Intel/AMD
#include <crypto/sha256.h>

// Original kth SHA256 implementation (kept for reference/benchmarks)
// #include "../math/external/sha256.h"

//TODO(fernando): see what to do with Currency
// #ifdef KTH_CURRENCY_LTC
// #include "../math/external/scrypt.h"
// #endif //KTH_CURRENCY_LTC

namespace kth {

// =============================================================================
// SHA256 implementation using Bitcoin Core's optimized code
// Uses hardware acceleration when available:
// - ARM: SHA-NI crypto extensions (Apple Silicon, ARM64 Linux)
// - x86: SHA-NI, AVX2, SSE4.1, SSE4 (auto-detected)
// =============================================================================

hash_digest sha256_hash(byte_span data) {
    hash_digest hash;
    CSHA256().Write(data.data(), data.size()).Finalize(hash.data());
    return hash;
}

// Original implementation (kept for benchmarks):
// hash_digest sha256_hash(byte_span data) {
//     hash_digest hash;
//     SHA256_(data.data(), data.size(), hash.data());
//     return hash;
// }

data_chunk sha256_hash_chunk(byte_span data) {
    data_chunk hash(hash_size);
    CSHA256().Write(data.data(), data.size()).Finalize(hash.data());
    return hash;
}

namespace {

// Keccak-f[1600], FIPS 202 section 3.3: theta, rho and pi, chi, iota.
void keccak_f1600(std::array<uint64_t, 25>& state) noexcept {
    constexpr std::array<uint64_t, 24> constants{
        0x0000000000000001, 0x0000000000008082, 0x800000000000808a, 0x8000000080008000,
        0x000000000000808b, 0x0000000080000001, 0x8000000080008081, 0x8000000000008009,
        0x000000000000008a, 0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
        0x000000008000808b, 0x800000000000008b, 0x8000000000008089, 0x8000000000008003,
        0x8000000000008002, 0x8000000000000080, 0x000000000000800a, 0x800000008000000a,
        0x8000000080008081, 0x8000000000008080, 0x0000000080000001, 0x8000000080008008};
    constexpr std::array<int, 25> rotations{
        0, 1, 62, 28, 27, 36, 44, 6, 55, 20, 3, 10, 43, 25, 39, 41, 45, 15, 21, 8, 18, 2, 61, 56, 14};
    for (auto const constant : constants) {
        std::array<uint64_t, 5> columns{};
        for (size_t x = 0; x < 5; ++x) {
            for (size_t y = 0; y < 5; ++y) columns[x] ^= state[x + 5 * y];
        }
        std::array<uint64_t, 25> permuted{};
        for (size_t x = 0; x < 5; ++x) {
            auto const delta = columns[(x + 4) % 5] ^ std::rotl(columns[(x + 1) % 5], 1);
            for (size_t y = 0; y < 5; ++y) {
                auto const index = x + 5 * y;
                permuted[y + 5 * ((2 * x + 3 * y) % 5)] = std::rotl(state[index] ^ delta, rotations[index]);
            }
        }
        for (size_t x = 0; x < 5; ++x) {
            for (size_t y = 0; y < 5; ++y) {
                state[x + 5 * y] = permuted[x + 5 * y] ^
                    ((~permuted[(x + 1) % 5 + 5 * y]) & permuted[(x + 2) % 5 + 5 * y]);
            }
        }
        state[0] ^= constant;
    }
}

} // namespace

hash_digest sha3_256_hash(byte_span data) {
    // The rate of SHA3-256: 1600 bits less twice the 256-bit output.
    constexpr size_t rate = 136;
    std::array<uint64_t, 25> state{};
    auto const absorb = [&state](uint8_t byte, size_t offset) {
        state[offset / 8] ^= uint64_t(byte) << (8 * (offset % 8));
    };
    size_t offset = 0;
    for (auto const byte : data) {
        absorb(byte, offset);
        if (++offset == rate) {
            keccak_f1600(state);
            offset = 0;
        }
    }
    // The SHA-3 suffix 01 and pad10*1 (FIPS 202 sections 6.1 and 5.1). When
    // one byte is left in the block, both land in it.
    absorb(0x06, offset);
    absorb(0x80, rate - 1);
    keccak_f1600(state);
    hash_digest hash;
    for (size_t i = 0; i < hash.size(); ++i) {
        hash[i] = uint8_t(state[i / 8] >> (8 * (i % 8)));
    }
    return hash;
}

// Original implementation (kept for benchmarks):
// data_chunk sha256_hash_chunk(byte_span data) {
//     data_chunk hash(hash_size);
//     SHA256_(data.data(), data.size(), hash.data());
//     return hash;
// }

hash_digest sha256_hash(byte_span first, byte_span second) {
    hash_digest hash;
    CSHA256()
        .Write(first.data(), first.size())
        .Write(second.data(), second.size())
        .Finalize(hash.data());
    return hash;
}

// Original implementation (kept for benchmarks):
// hash_digest sha256_hash(byte_span first, byte_span second) {
//     hash_digest hash;
//     SHA256CTX context;
//     SHA256Init(&context);
//     SHA256Update(&context, first.data(), first.size());
//     SHA256Update(&context, second.data(), second.size());
//     SHA256Final(&context, hash.data());
//     return hash;
// }

hash_digest bitcoin_hash(byte_span data) {
    return sha256_hash(sha256_hash(data));
}

// #ifdef KTH_CURRENCY_LTC
// hash_digest litecoin_hash(byte_span data) {
//     hash_digest hash;
//     scrypt_1024_1_1_256(reinterpret_cast<char const*>(data.data()),
//                         reinterpret_cast<char*>(hash.data()));
//     return hash;
// }
// #endif //KTH_CURRENCY_LTC

short_hash bitcoin_short_hash(byte_span data) {
    return ripemd160_hash(sha256_hash(data));
}

short_hash ripemd160_hash(byte_span data) {
    short_hash hash;
    RMD160(data.data(), data.size(), hash.data());
    return hash;
}

data_chunk ripemd160_hash_chunk(byte_span data) {
    data_chunk hash(short_hash_size);
    RMD160(data.data(), data.size(), hash.data());
    return hash;
}

short_hash sha1_hash(byte_span data) {
    short_hash hash;
    SHA1_(data.data(), data.size(), hash.data());
    return hash;
}

data_chunk sha1_hash_chunk(byte_span data) {
    data_chunk hash(short_hash_size);
    SHA1_(data.data(), data.size(), hash.data());
    return hash;
}

hash_digest hmac_sha256_hash(byte_span data, byte_span key) {
    hash_digest hash;
    HMACSHA256(data.data(), data.size(), key.data(), key.size(), hash.data());
    return hash;
}

long_hash sha512_hash(byte_span data) {
    long_hash hash;
    SHA512_(data.data(), data.size(), hash.data());
    return hash;
}

long_hash hmac_sha512_hash(byte_span data, byte_span key) {
    long_hash hash;
    HMACSHA512(data.data(), data.size(), key.data(), key.size(), hash.data());
    return hash;
}

long_hash pkcs5_pbkdf2_hmac_sha512(byte_span passphrase, byte_span salt, size_t iterations) {
    long_hash hash;
    auto const result = pkcs5_pbkdf2(passphrase.data(), passphrase.size(),
        salt.data(), salt.size(), hash.data(), hash.size(), iterations);

    if (result != 0) {
        throw std::bad_alloc();
    }

    return hash;
}

static
void handle_script_result(int result) {
    if (result == 0) {
        return;
    }

    switch (errno) {
        case EFBIG:
            throw std::length_error("scrypt parameter too large");
        case EINVAL:
            throw std::runtime_error("scrypt invalid argument");
        case ENOMEM:
            throw std::length_error("scrypt address space");
        default:
            throw std::bad_alloc();
    }
}

data_chunk scrypt(byte_span data, byte_span salt, uint64_t N, uint32_t p, uint32_t r, size_t length) {
    data_chunk output(length);
    auto const result = crypto_scrypt(data.data(), data.size(), salt.data(),
        salt.size(), N, r, p, output.data(), output.size());
    handle_script_result(result);
    return output;
}

} // namespace kth
