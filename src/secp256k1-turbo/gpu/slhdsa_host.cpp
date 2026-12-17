// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The SLH-DSA kernel compiled for the host: what the tests check against the
// CPU verifier on every machine, and the devices against it where there is
// one.

#include <cstring>
#include <memory>

#include "gpu_backend.hpp"
#include "kernel_slhdsa.h"

namespace secp256k1_turbo::gpu {

static_assert(slhdsa128s_record_size == SLH_RECORD_BYTES);

std::uint32_t slhdsa128s_verify_host(std::uint8_t const* record) {
    // The kernel reads words.
    auto words = std::make_unique<u32[]>(SLH_RECORD_WORDS);
    std::memcpy(words.get(), record, SLH_RECORD_BYTES);
    return gpu_slhdsa128s_verify_one(words.get());
}

std::uint32_t slhdsa128s_verify_digest_host(std::uint8_t const* record, std::uint8_t const* digest30) {
    auto words = std::make_unique<u32[]>(SLH_RECORD_WORDS);
    std::memcpy(words.get(), record, SLH_RECORD_BYTES);
    // The digest as SHA-256 leaves it: big-endian words.
    u32 digest[8] = {};
    for (int i = 0; i < 30; ++i) digest[i >> 2] |= u32(digest30[i]) << (24 - 8 * (i & 3));
    return gpu_slhdsa128s_verify_digest(words.get(), digest);
}

} // namespace secp256k1_turbo::gpu
