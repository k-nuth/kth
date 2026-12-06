// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <secp256k1_turbo/gpu_slhdsa128s.hpp>

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA) && defined(KTH_SECP256K1_TURBO_HAVE_CUDA)
#define KTH_SECP256K1_TURBO_SLHDSA_ON_CUDA 1

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include <secp256k1_turbo/batch_verify.hpp>

#include "../gpu/gpu_backend.hpp"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#endif

namespace secp256k1_turbo::gpu_slhdsa128s {

#if defined(KTH_SECP256K1_TURBO_SLHDSA_ON_CUDA)
namespace {

// Fewer records than this are not worth a thread of their own: a record is
// about 8 kB to copy.
constexpr std::size_t records_per_thread = 256;

#if defined(__SSE2__)
// `size` bytes, a multiple of 16, to a destination aligned to 16, written past
// the cache. The buffer a batch is laid out in is read next by the device and
// not by this processor, and it is larger than the caches: an ordinary copy
// would first bring into them every line it is about to overwrite, which is
// one more pass over memory, and memory is what limits a large batch.
void copy_past_cache(std::uint8_t* dst, std::uint8_t const* src, std::size_t size) {
    for (std::size_t at = 0; at < size; at += 16) {
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst + at),
                         _mm_loadu_si128(reinterpret_cast<__m128i const*>(src + at)));
    }
}
#endif

void lay_out(signature_input const* inputs, std::uint8_t* dst, std::size_t count) {
#if defined(__SSE2__)
    static_assert(public_key_size % 16 == 0 && message_size % 16 == 0 && signature_size % 16 == 0);
    if (reinterpret_cast<std::uintptr_t>(dst) % 16 == 0) {
        for (std::size_t i = 0; i < count; ++i) {
            std::uint8_t* const record = dst + i * gpu::slhdsa128s_record_size;
            copy_past_cache(record, inputs[i].public_key, public_key_size);
            copy_past_cache(record + public_key_size, inputs[i].message, message_size);
            copy_past_cache(record + public_key_size + message_size, inputs[i].signature, signature_size);
        }
        // What was written that way is in order for others from here on.
        _mm_sfence();
        return;
    }
#endif
    for (std::size_t i = 0; i < count; ++i) {
        std::uint8_t* const record = dst + i * gpu::slhdsa128s_record_size;
        std::memcpy(record, inputs[i].public_key, public_key_size);
        std::memcpy(record + public_key_size, inputs[i].message, message_size);
        std::memcpy(record + public_key_size + message_size, inputs[i].signature, signature_size);
    }
}

} // namespace
#endif

bool available() {
#if defined(KTH_SECP256K1_TURBO_SLHDSA_ON_CUDA)
    return gpu::cuda_available();
#else
    return false;
#endif
}

std::string device_name() {
#if defined(KTH_SECP256K1_TURBO_SLHDSA_ON_CUDA)
    if (gpu::cuda_available()) return gpu::cuda_device_name();
#endif
    return {};
}

bool verify(std::span<signature_input const> inputs, std::span<std::uint8_t> results) {
#if defined(KTH_SECP256K1_TURBO_SLHDSA_ON_CUDA)
    if (results.size() < inputs.size() || !gpu::cuda_available()) return false;
    std::size_t threads = host_threads();
    if (threads == 0) threads = std::min<std::size_t>(8, std::max<std::size_t>(1, std::thread::hardware_concurrency() / 2));

    // The records of [begin, end), one after another from dst: the copy of a
    // part is shared out among the host threads.
    gpu::slhdsa128s_fill_fn const fill = [&](std::uint8_t* dst, std::size_t begin, std::size_t end) {
        std::size_t const count = end - begin;
        std::size_t const workers = std::min(threads, std::max<std::size_t>(1, count / records_per_thread));
        if (workers == 1) {
            lay_out(inputs.data() + begin, dst, count);
            return;
        }
        std::vector<std::thread> pool;
        pool.reserve(workers - 1);
        std::size_t const share = (count + workers - 1) / workers;
        for (std::size_t lo = share; lo < count; lo += share) {
            std::size_t const hi = std::min(count, lo + share);
            pool.emplace_back([&, lo, hi] {
                lay_out(inputs.data() + begin + lo, dst + lo * gpu::slhdsa128s_record_size, hi - lo);
            });
        }
        lay_out(inputs.data() + begin, dst, std::min(share, count));
        for (std::thread& t : pool) t.join();
    };
    return gpu::cuda_slhdsa128s_verify(inputs.size(), fill, results.data());
#else
    (void)inputs; (void)results;
    return false;
#endif
}

} // namespace secp256k1_turbo::gpu_slhdsa128s
