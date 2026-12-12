// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <secp256k1_turbo/gpu_slhdsa128s.hpp>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA) && (defined(KTH_SECP256K1_TURBO_HAVE_CUDA) || defined(KTH_SECP256K1_TURBO_HAVE_METAL))
#define KTH_SECP256K1_TURBO_SLHDSA_ON_DEVICE 1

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

#if defined(KTH_SECP256K1_TURBO_SLHDSA_ON_DEVICE)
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

namespace {

constexpr std::size_t disabled = std::numeric_limits<std::size_t>::max();
// Not set: the default, when there is a device.
constexpr std::size_t by_device = disabled - 1;

// The batch from which the device is ahead of the core that would otherwise
// verify it (see the README for the measurements). With CUDA one core takes
// some 90 microseconds a signature and a launch lasts about 4 milliseconds.
// With Metal a core takes some 55 and a launch about 9 milliseconds.
constexpr size_t cuda_min_batch = 64;
constexpr size_t metal_min_batch = 256;

size_t device_min_batch() {
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA) && defined(KTH_SECP256K1_TURBO_HAVE_CUDA)
    if (gpu::cuda_available()) return cuda_min_batch;
#endif
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA) && defined(KTH_SECP256K1_TURBO_HAVE_METAL)
    if (gpu::metal_available()) return metal_min_batch;
#endif
    return 0;
}

std::size_t initial_min_batch() {
    char const* s = std::getenv("KTH_SECP256K1_TURBO_GPU_SLHDSA_MIN_BATCH");
    if (s == nullptr || *s == '\0') return by_device;
    if (std::strcmp(s, "off") == 0) return disabled;
    char* end = nullptr;
    unsigned long long const v = std::strtoull(s, &end, 10);
    if (end == s || *end != '\0' || v == 0) return disabled;
    return std::size_t(v);
}

std::atomic<std::size_t> min_batch_value{initial_min_batch()};

} // namespace

bool available() {
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA) && defined(KTH_SECP256K1_TURBO_HAVE_CUDA)
    if (gpu::cuda_available()) return true;
#endif
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA) && defined(KTH_SECP256K1_TURBO_HAVE_METAL)
    if (gpu::metal_available()) return true;
#endif
    return false;
}

std::string device_name() {
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA) && defined(KTH_SECP256K1_TURBO_HAVE_CUDA)
    if (gpu::cuda_available()) return gpu::cuda_device_name();
#endif
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA) && defined(KTH_SECP256K1_TURBO_HAVE_METAL)
    if (gpu::metal_available()) return gpu::metal_device_name();
#endif
    return {};
}

std::size_t min_batch() {
    std::size_t const n = min_batch_value.load(std::memory_order_relaxed);
    if (n == disabled) return 0;
    if (n != by_device) return n;
    return device_min_batch();
}

void set_min_batch(std::size_t n) {
    min_batch_value.store(n == 0 ? disabled : n, std::memory_order_relaxed);
}

bool verify(std::span<signature_input const> inputs, std::span<std::uint8_t> results) {
#if defined(KTH_SECP256K1_TURBO_SLHDSA_ON_DEVICE)
    if (results.size() < inputs.size() || !available()) return false;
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
#if defined(KTH_SECP256K1_TURBO_HAVE_CUDA)
    if (gpu::cuda_available()) return gpu::cuda_slhdsa128s_verify(inputs.size(), fill, results.data());
#endif
#if defined(KTH_SECP256K1_TURBO_HAVE_METAL)
    if (gpu::metal_available()) return gpu::metal_slhdsa128s_verify(inputs.size(), fill, results.data());
#endif
    return false;
#else
    (void)inputs; (void)results;
    return false;
#endif
}

} // namespace secp256k1_turbo::gpu_slhdsa128s
