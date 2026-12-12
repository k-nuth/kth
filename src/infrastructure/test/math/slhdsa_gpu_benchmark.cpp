// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// How many SLH-DSA-SHA2-128s signatures are verified in a second: by this
// library on one core, and by the GPU a batch at a time.
//
//   kth_infrastructure_bench_slhdsa_gpu [signatures [batch [seconds [host threads]]]]
//
// `signatures` distinct signatures are made first, each of its own key and
// message, one in eight damaged; a batch names them in turn. They have to be
// many more than the 32 threads of a warp of the device: signatures that are
// all the same walk the same chains and are verified faster than real ones.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include <kth/infrastructure/math/slhdsa.hpp>

#include <secp256k1_turbo/batch_verify.hpp>
#include <secp256k1_turbo/gpu_slhdsa128s.hpp>

using namespace kth;
namespace gpu_slhdsa128s = secp256k1_turbo::gpu_slhdsa128s;

namespace {

constexpr size_t message_size = 32;

struct sample {
    slhdsa128s::public_key_bytes public_key;
    std::array<uint8_t, message_size> message;
    slhdsa128s::signature_bytes signature;
    bool valid;
};

sample make_sample(size_t index) {
    uint64_t x = 0x9e3779b97f4a7c15ULL * (index + 1);
    auto const next = [&] {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        return uint8_t(x >> 24);
    };
    std::array<uint8_t, slhdsa128s::seed_size> secret_seed, secret_prf, public_seed;
    sample out{};
    std::ranges::generate(secret_seed, next);
    std::ranges::generate(secret_prf, next);
    std::ranges::generate(public_seed, next);
    std::ranges::generate(out.message, next);
    auto const keys = slhdsa128s::generate_key_pair(secret_seed, secret_prf, public_seed);
    out.public_key = keys.public_key;
    auto const signature = slhdsa128s::sign(keys.secret_key, out.message);
    if ( ! signature) std::abort();
    out.signature = *signature;
    out.valid = index % 8 != 7;
    if ( ! out.valid) out.signature[(index * 131) % out.signature.size()] ^= 0x01;
    return out;
}

double seconds_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

size_t argument(int argc, char** argv, int at, size_t fallback) {
    if (argc <= at) return fallback;
    auto const value = std::strtoull(argv[at], nullptr, 10);
    return value == 0 ? fallback : size_t(value);
}

} // namespace

int main(int argc, char** argv) {
    auto const distinct = argument(argc, argv, 1, 512);
    auto const batch = argument(argc, argv, 2, 262144);
    auto const seconds = double(argument(argc, argv, 3, 10));
    // The threads that lay out a batch for the device; not given, the library
    // picks them.
    if (argc > 4) secp256k1_turbo::set_host_threads(argument(argc, argv, 4, 0));

    // Signing is the slow part of this program: every core takes its share.
    std::vector<sample> samples(distinct);
    {
        auto const workers = std::max<size_t>(1, std::thread::hardware_concurrency());
        std::vector<std::thread> pool;
        for (size_t w = 0; w < workers; ++w) {
            pool.emplace_back([&, w] {
                for (size_t i = w; i < distinct; i += workers) samples[i] = make_sample(i);
            });
        }
        for (auto& thread : pool) thread.join();
    }
    std::printf("%zu distinct signatures, one in eight damaged\n", distinct);

    // One core.
    {
        size_t verified = 0;
        size_t wrong = 0;
        auto const start = std::chrono::steady_clock::now();
        while (seconds_since(start) < 2.0) {
            for (auto const& s : samples) {
                wrong += slhdsa128s::verify(s.public_key, s.signature, s.message) != s.valid ? 1 : 0;
                ++verified;
            }
        }
        auto const elapsed = seconds_since(start);
        std::printf("cpu, one core: %.0f verifications/s (%.1f us each), %zu wrong verdicts\n",
                    double(verified) / elapsed, 1e6 * elapsed / double(verified), wrong);
        if (wrong != 0) return 1;
    }

    if ( ! gpu_slhdsa128s::available()) {
        std::printf("gpu: no device\n");
        return 0;
    }
    std::vector<gpu_slhdsa128s::signature_input> inputs(batch);
    for (size_t i = 0; i < batch; ++i) {
        auto const& s = samples[i % distinct];
        inputs[i] = {s.public_key.data(), s.message.data(), s.signature.data()};
    }
    std::vector<uint8_t> results(batch);
    // The first batch pays for the buffers of the device.
    if ( ! gpu_slhdsa128s::verify(inputs, results)) {
        std::printf("gpu: the device failed\n");
        return 1;
    }
    size_t verified = 0;
    size_t wrong = 0;
    auto const start = std::chrono::steady_clock::now();
    while (seconds_since(start) < seconds) {
        if ( ! gpu_slhdsa128s::verify(inputs, results)) {
            std::printf("gpu: the device failed\n");
            return 1;
        }
        for (size_t i = 0; i < batch; ++i) wrong += (results[i] == 1) != samples[i % distinct].valid ? 1 : 0;
        verified += batch;
    }
    auto const elapsed = seconds_since(start);
    std::printf("gpu, %s, batches of %zu: %.0f verifications/s over %.1f s, %zu verified, %zu wrong verdicts\n",
                gpu_slhdsa128s::device_name().c_str(), batch, double(verified) / elapsed, elapsed, verified, wrong);
    return wrong == 0 ? 0 : 1;
}
