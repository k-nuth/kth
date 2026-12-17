// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// CUDA runtime for the GPU kernel: one thread per signature, the G comb
// table staged in shared memory per block, pinned host staging buffers and
// private streams. Device buffers grow on demand and are kept. A batch is
// laid out, uploaded, verified and downloaded chunk by chunk, the chunks
// alternating between streams, so the host work and the copies of one chunk
// overlap the kernels of the others.

#include <cuda_runtime.h>

#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>

#include "gpu_backend.hpp"
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
#include "kernel_slhdsa.h"
#endif

namespace {

// 64, 128 and 256 threads per block, and register caps for 3 or 4 blocks
// per SM, were measured within 3% of each other.
constexpr int block_size = 128;

__global__ void verify_kernel(gpu_raw_input const* __restrict__ in, unsigned char* __restrict__ out,
                              u32 const* __restrict__ g_global, u32 n, u32 schnorr) {
    __shared__ u32 g[GPU_G_WORDS];
    for (u32 i = threadIdx.x; i < GPU_G_WORDS; i += blockDim.x) g[i] = g_global[i];
    __syncthreads();
    u32 const i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    out[i] = static_cast<unsigned char>(gpu_verify_one(in + i, g, schnorr));
}

__global__ void field_test_kernel(gpu_field_test_in const* __restrict__ in, gpu_field_test_out* __restrict__ out, u32 n) {
    u32 const i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) gpu_field_test_one(in + i, out + i);
}

__global__ void sha256d64_kernel(u32 const* __restrict__ in, u32* __restrict__ out, u32 n) {
    u32 const i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) gpu_sha256d_pair(in + 16 * i, in + 16 * i + 8, out + 8 * i);
}

// One level of a merkle tree: n hashes in, (n + 1) / 2 out. Several threads can
// find two equal siblings at once, so the flag is set with an atomic operation.
__global__ void merkle_level_kernel(u32 const* __restrict__ in, u32* __restrict__ out, u32* mutated, u32 n) {
    u32 const i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= (n + 1) / 2) return;
    if (gpu_merkle_node(in, n, i, out)) atomicOr(mutated, 1u);
}

// One thread per message, whatever its length.
__global__ void sha256d_messages_kernel(u32 const* __restrict__ data, u64 const* __restrict__ offsets,
                                        u32 const* __restrict__ sizes, u32* __restrict__ out, u32 n) {
    u32 const i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) gpu_sha256d_message(data, offsets[i], sizes[i], out + 8 * i);
}

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
// One thread per signature. Every thread reads its own record and nothing is
// shared, so the size of a block does not matter.
__global__ void slhdsa128s_kernel(u32 const* __restrict__ records, std::uint8_t* __restrict__ out, u32 n) {
    u32 const i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) out[i] = std::uint8_t(gpu_slhdsa128s_verify_one(records + std::size_t(i) * SLH_RECORD_WORDS));
}

// A batch of SLH-DSA signatures goes to the device in parts of this many
// records at most, about 130 MB each, and several of them are in flight at
// once, each with its buffers and its stream: the host lays out one while the
// device verifies the others. A thread of the device takes some milliseconds
// for its 2,200 compressions however many run beside it, so the device is
// only full with many of them in flight; the host buffers are pinned, so what
// is in flight is not to grow with the batch. Measured on a batch of 1,048,576
// (RTX 5070 Ti): 2 parts of 16,384 verify 2.3 million signatures a second, 4
// parts 3.3 million, 4 parts of 32,768 3.4 million, 4 of 8,192 2.7 million.
constexpr std::size_t slhdsa_part = 16384;
constexpr int slhdsa_slots = 4;
#endif

// A batch goes to the device in chunks: the first is small, so the device
// starts early; each next one is as large as all before it, up to
// max_chunk, so a large batch takes few launches. Returns the end of the
// chunk that starts at begin.
constexpr std::size_t min_chunk = 4096;
constexpr std::size_t max_chunk = 65536;
std::size_t chunk_end(std::size_t begin, std::size_t n) {
    std::size_t const size = begin < min_chunk ? min_chunk : (begin < max_chunk ? begin : max_chunk);
    return n - begin <= size ? n : begin + size;
}

// Streams per batch. The chunks of a batch are independent; on separate
// streams the small first ones run side by side instead of each waiting
// for the previous one's last thread (with two streams a 16,384-signature
// batch was 25% slower; more than four gained nothing).
constexpr int stream_count = 4;
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
static_assert(slhdsa_slots <= stream_count);
#endif

// One set of buffers and streams; several of them let the batches of
// several host threads overlap on the device.
struct context {
    cudaStream_t streams[stream_count] = {};
    gpu_raw_input* d_in = nullptr;
    unsigned char* d_out = nullptr;
    gpu_raw_input* h_in = nullptr;  // pinned
    unsigned char* h_out = nullptr; // pinned
    std::size_t capacity = 0;
    // Hashing: two device buffers of hashes that take turns as input and
    // output, the word the merkle kernel reports equal siblings in, and a
    // pinned staging buffer.
    u32* d_hash_a = nullptr;
    u32* d_hash_b = nullptr;
    u32* d_hash_flag = nullptr;
    unsigned char* h_hash = nullptr;   // pinned
    std::size_t hash_capacity = 0;     // bytes of d_hash_a and h_hash; d_hash_b holds half
    // Messages of any length: their bytes one after another, where each
    // starts and how long it is, and a hash out for each. The host buffers are
    // pinned.
    u32* d_msg_data = nullptr;
    u64* d_msg_offsets = nullptr;
    u32* d_msg_sizes = nullptr;
    u32* d_msg_out = nullptr;
    unsigned char* h_msg_data = nullptr;
    u64* h_msg_offsets = nullptr;
    u32* h_msg_sizes = nullptr;
    unsigned char* h_msg_out = nullptr;
    std::size_t msg_data_capacity = 0;  // bytes
    std::size_t msg_capacity = 0;       // messages
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
    // SLH-DSA: records in and verdicts out, for each part in flight. The host
    // buffers are pinned.
    u32* d_slh_records[slhdsa_slots] = {};
    std::uint8_t* d_slh_out[slhdsa_slots] = {};
    std::uint8_t* h_slh_records[slhdsa_slots] = {};
    std::uint8_t* h_slh_out[slhdsa_slots] = {};
    std::size_t slh_capacity = 0;       // records of each part
#endif
    bool busy = false;
};

constexpr int context_count = 4;

struct state {
    bool ok = false;
    std::string name;
    u32* d_g = nullptr;
    context ctx[context_count];
    std::mutex m;
    std::condition_variable cv;
};

bool reserve(context& c, std::size_t n) {
    if (n <= c.capacity) return true;
    std::size_t cap = c.capacity ? c.capacity : 1024;
    while (cap < n) cap *= 2;
    if (c.d_in) cudaFree(c.d_in);
    if (c.d_out) cudaFree(c.d_out);
    if (c.h_in) cudaFreeHost(c.h_in);
    if (c.h_out) cudaFreeHost(c.h_out);
    c.d_in = nullptr; c.d_out = nullptr; c.h_in = nullptr; c.h_out = nullptr;
    c.capacity = 0;
    if (cudaMalloc(&c.d_in, cap * sizeof(gpu_raw_input)) != cudaSuccess) return false;
    if (cudaMalloc(&c.d_out, cap) != cudaSuccess) return false;
    if (cudaHostAlloc(&c.h_in, cap * sizeof(gpu_raw_input), cudaHostAllocDefault) != cudaSuccess) return false;
    if (cudaHostAlloc(&c.h_out, cap, cudaHostAllocDefault) != cudaSuccess) return false;
    c.capacity = cap;
    return true;
}

bool reserve_hashes(context& c, std::size_t bytes) {
    if (bytes <= c.hash_capacity) return true;
    std::size_t cap = c.hash_capacity ? c.hash_capacity : 65536;
    while (cap < bytes) cap *= 2;
    if (c.d_hash_a) cudaFree(c.d_hash_a);
    if (c.d_hash_b) cudaFree(c.d_hash_b);
    if (c.h_hash) cudaFreeHost(c.h_hash);
    c.d_hash_a = nullptr; c.d_hash_b = nullptr; c.h_hash = nullptr;
    c.hash_capacity = 0;
    if (c.d_hash_flag == nullptr && cudaMalloc(&c.d_hash_flag, sizeof(u32)) != cudaSuccess) return false;
    if (cudaMalloc(&c.d_hash_a, cap) != cudaSuccess) return false;
    if (cudaMalloc(&c.d_hash_b, cap / 2) != cudaSuccess) return false;
    if (cudaHostAlloc(&c.h_hash, cap, cudaHostAllocDefault) != cudaSuccess) return false;
    c.hash_capacity = cap;
    return true;
}

bool reserve_messages(context& c, std::size_t bytes, std::size_t messages) {
    if (bytes > c.msg_data_capacity) {
        std::size_t cap = c.msg_data_capacity ? c.msg_data_capacity : (std::size_t(1) << 20);
        while (cap < bytes) cap *= 2;
        if (c.d_msg_data) cudaFree(c.d_msg_data);
        if (c.h_msg_data) cudaFreeHost(c.h_msg_data);
        c.d_msg_data = nullptr; c.h_msg_data = nullptr;
        c.msg_data_capacity = 0;
        if (cudaMalloc(&c.d_msg_data, cap) != cudaSuccess) return false;
        if (cudaHostAlloc(&c.h_msg_data, cap, cudaHostAllocDefault) != cudaSuccess) return false;
        c.msg_data_capacity = cap;
    }
    if (messages > c.msg_capacity) {
        std::size_t cap = c.msg_capacity ? c.msg_capacity : 4096;
        while (cap < messages) cap *= 2;
        if (c.d_msg_offsets) cudaFree(c.d_msg_offsets);
        if (c.d_msg_sizes) cudaFree(c.d_msg_sizes);
        if (c.d_msg_out) cudaFree(c.d_msg_out);
        if (c.h_msg_offsets) cudaFreeHost(c.h_msg_offsets);
        if (c.h_msg_sizes) cudaFreeHost(c.h_msg_sizes);
        if (c.h_msg_out) cudaFreeHost(c.h_msg_out);
        c.d_msg_offsets = nullptr; c.d_msg_sizes = nullptr; c.d_msg_out = nullptr;
        c.h_msg_offsets = nullptr; c.h_msg_sizes = nullptr; c.h_msg_out = nullptr;
        c.msg_capacity = 0;
        if (cudaMalloc(&c.d_msg_offsets, cap * sizeof(u64)) != cudaSuccess) return false;
        if (cudaMalloc(&c.d_msg_sizes, cap * sizeof(u32)) != cudaSuccess) return false;
        if (cudaMalloc(&c.d_msg_out, cap * 32) != cudaSuccess) return false;
        if (cudaHostAlloc(&c.h_msg_offsets, cap * sizeof(u64), cudaHostAllocDefault) != cudaSuccess) return false;
        if (cudaHostAlloc(&c.h_msg_sizes, cap * sizeof(u32), cudaHostAllocDefault) != cudaSuccess) return false;
        if (cudaHostAlloc(&c.h_msg_out, cap * 32, cudaHostAllocDefault) != cudaSuccess) return false;
        c.msg_capacity = cap;
    }
    return true;
}

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
bool reserve_slhdsa(context& c, std::size_t records) {
    if (records <= c.slh_capacity) return true;
    std::size_t cap = c.slh_capacity ? c.slh_capacity : 256;
    while (cap < records) cap *= 2;
    for (int slot = 0; slot < slhdsa_slots; ++slot) {
        if (c.d_slh_records[slot]) cudaFree(c.d_slh_records[slot]);
        if (c.d_slh_out[slot]) cudaFree(c.d_slh_out[slot]);
        if (c.h_slh_records[slot]) cudaFreeHost(c.h_slh_records[slot]);
        if (c.h_slh_out[slot]) cudaFreeHost(c.h_slh_out[slot]);
        c.d_slh_records[slot] = nullptr; c.d_slh_out[slot] = nullptr;
        c.h_slh_records[slot] = nullptr; c.h_slh_out[slot] = nullptr;
    }
    c.slh_capacity = 0;
    for (int slot = 0; slot < slhdsa_slots; ++slot) {
        if (cudaMalloc(&c.d_slh_records[slot], cap * SLH_RECORD_BYTES) != cudaSuccess) return false;
        if (cudaMalloc(&c.d_slh_out[slot], cap) != cudaSuccess) return false;
        if (cudaHostAlloc(&c.h_slh_records[slot], cap * SLH_RECORD_BYTES, cudaHostAllocDefault) != cudaSuccess) return false;
        if (cudaHostAlloc(&c.h_slh_out[slot], cap, cudaHostAllocDefault) != cudaSuccess) return false;
    }
    c.slh_capacity = cap;
    return true;
}
#endif

void init(state& st) {
    int count = 0;
    if (cudaGetDeviceCount(&count) != cudaSuccess || count == 0) { cudaGetLastError(); return; }
    cudaDeviceProp prop;
    if (cudaGetDeviceProperties(&prop, 0) != cudaSuccess) return;
    st.name = prop.name;
    if (cudaSetDevice(0) != cudaSuccess) return;
    for (context& c : st.ctx) {
        for (cudaStream_t& stream : c.streams) {
            if (cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking) != cudaSuccess) return;
        }
    }
    if (cudaMalloc(&st.d_g, GPU_G_WORDS * sizeof(u32)) != cudaSuccess) return;
    if (cudaMemcpy(st.d_g, secp256k1_turbo::gpu::g_table_words(), GPU_G_WORDS * sizeof(u32), cudaMemcpyHostToDevice) != cudaSuccess) return;
    st.ok = true;
}

state& get_state() {
    static state s;
    static std::once_flag once;
    std::call_once(once, [] { init(s); });
    return s;
}

// Waits for a free context.
context& acquire(state& s) {
    std::unique_lock<std::mutex> lock(s.m);
    for (;;) {
        for (context& c : s.ctx) if (!c.busy) { c.busy = true; return c; }
        s.cv.wait(lock);
    }
}
// A free context, or none: for work that has somewhere else to go.
context* try_acquire(state& s) {
    std::lock_guard<std::mutex> lock(s.m);
    for (context& c : s.ctx) if (!c.busy) { c.busy = true; return &c; }
    return nullptr;
}
void release(state& s, context& c) {
    { std::lock_guard<std::mutex> lock(s.m); c.busy = false; }
    s.cv.notify_one();
}

} // namespace

namespace secp256k1_turbo::gpu {

bool cuda_available() { return get_state().ok; }
std::string cuda_device_name() { return get_state().name; }

bool cuda_verify(std::size_t n, bool schnorr, fill_fn const& fill, std::uint8_t* out) {
    state& s = get_state();
    if (!s.ok) return false;
    if (n == 0) return true;
    context& c = acquire(s);
    bool ok = reserve(c, n);
    // A failed call stops the enqueuing; the streams are drained before
    // the context is released either way.
    int k = 0;
    for (std::size_t begin = 0; ok && begin < n; ++k) {
        std::size_t const end = chunk_end(begin, n);
        std::size_t const count = end - begin;
        cudaStream_t const stream = c.streams[k % stream_count];
        fill(c.h_in, begin, end);
        ok = cudaMemcpyAsync(c.d_in + begin, c.h_in + begin, count * sizeof(gpu_raw_input), cudaMemcpyHostToDevice, stream) == cudaSuccess;
        if (ok) {
            u32 const blocks = static_cast<u32>((count + block_size - 1) / block_size);
            verify_kernel<<<blocks, block_size, 0, stream>>>(c.d_in + begin, c.d_out + begin, s.d_g, static_cast<u32>(count), schnorr ? 1u : 0u);
            ok = cudaGetLastError() == cudaSuccess &&
                 cudaMemcpyAsync(c.h_out + begin, c.d_out + begin, count, cudaMemcpyDeviceToHost, stream) == cudaSuccess;
        }
        begin = end;
    }
    for (cudaStream_t stream : c.streams) {
        if (cudaStreamSynchronize(stream) != cudaSuccess) ok = false;
    }
    if (ok) std::memcpy(out, c.h_out, n);
    release(s, c);
    return ok;
}

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
bool cuda_slhdsa128s_verify(std::size_t n, slhdsa128s_fill_fn const& fill, std::uint8_t* out) {
    state& s = get_state();
    if (!s.ok) return false;
    if (n == 0) return true;
    context& c = acquire(s);
    std::size_t const part = n < slhdsa_part ? n : slhdsa_part;
    bool ok = reserve_slhdsa(c, part);
    // The part each slot has in flight, if any.
    std::size_t in_flight_begin[slhdsa_slots] = {};
    std::size_t in_flight_count[slhdsa_slots] = {};
    // Waits for the part of a slot and takes its verdicts. The stream is
    // drained also after a failure, before the context is released.
    auto const collect = [&](int slot) {
        if (in_flight_count[slot] == 0) return;
        if (cudaStreamSynchronize(c.streams[slot]) != cudaSuccess) ok = false;
        if (ok) std::memcpy(out + in_flight_begin[slot], c.h_slh_out[slot], in_flight_count[slot]);
        in_flight_count[slot] = 0;
    };
    int k = 0;
    for (std::size_t begin = 0; ok && begin < n; ++k) {
        int const slot = k % slhdsa_slots;
        collect(slot);
        if (!ok) break;
        std::size_t const count = n - begin < part ? n - begin : part;
        cudaStream_t const stream = c.streams[slot];
        fill(c.h_slh_records[slot], begin, begin + count);
        ok = cudaMemcpyAsync(c.d_slh_records[slot], c.h_slh_records[slot], count * SLH_RECORD_BYTES, cudaMemcpyHostToDevice, stream) == cudaSuccess;
        if (ok) {
            u32 const blocks = u32((count + block_size - 1) / block_size);
            slhdsa128s_kernel<<<blocks, block_size, 0, stream>>>(c.d_slh_records[slot], c.d_slh_out[slot], u32(count));
            ok = cudaGetLastError() == cudaSuccess &&
                 cudaMemcpyAsync(c.h_slh_out[slot], c.d_slh_out[slot], count, cudaMemcpyDeviceToHost, stream) == cudaSuccess;
        }
        // In flight even when a call failed: what was enqueued is waited for.
        in_flight_begin[slot] = begin;
        in_flight_count[slot] = count;
        begin += count;
    }
    for (int slot = 0; slot < slhdsa_slots; ++slot) collect(slot);
    release(s, c);
    return ok;
}
#endif

bool cuda_field_test(gpu_field_test_in const* in, std::size_t n, gpu_field_test_out* out) {
    state& s = get_state();
    if (!s.ok || n == 0) return s.ok;
    gpu_field_test_in* d_in = nullptr;
    gpu_field_test_out* d_out = nullptr;
    bool ok = cudaMalloc(&d_in, n * sizeof(gpu_field_test_in)) == cudaSuccess &&
              cudaMalloc(&d_out, n * sizeof(gpu_field_test_out)) == cudaSuccess &&
              cudaMemcpy(d_in, in, n * sizeof(gpu_field_test_in), cudaMemcpyHostToDevice) == cudaSuccess;
    if (ok) {
        field_test_kernel<<<static_cast<u32>((n + 127) / 128), 128>>>(d_in, d_out, static_cast<u32>(n));
        ok = cudaGetLastError() == cudaSuccess && cudaDeviceSynchronize() == cudaSuccess &&
             cudaMemcpy(out, d_out, n * sizeof(gpu_field_test_out), cudaMemcpyDeviceToHost) == cudaSuccess;
    }
    if (d_in) cudaFree(d_in);
    if (d_out) cudaFree(d_out);
    return ok;
}

bool cuda_sha256d64(std::uint8_t const* in, std::size_t n, std::uint8_t* out) {
    state& s = get_state();
    if (!s.ok || n > max_hashes) return false;
    if (n == 0) return true;
    context& c = acquire(s);
    cudaStream_t const stream = c.streams[0];
    bool ok = reserve_hashes(c, 64 * n);
    if (ok) {
        std::memcpy(c.h_hash, in, 64 * n);
        ok = cudaMemcpyAsync(c.d_hash_a, c.h_hash, 64 * n, cudaMemcpyHostToDevice, stream) == cudaSuccess;
    }
    if (ok) {
        u32 const blocks = static_cast<u32>((n + block_size - 1) / block_size);
        sha256d64_kernel<<<blocks, block_size, 0, stream>>>(c.d_hash_a, c.d_hash_b, static_cast<u32>(n));
        ok = cudaGetLastError() == cudaSuccess &&
             cudaMemcpyAsync(c.h_hash, c.d_hash_b, 32 * n, cudaMemcpyDeviceToHost, stream) == cudaSuccess;
    }
    if (cudaStreamSynchronize(stream) != cudaSuccess) ok = false;
    if (ok) std::memcpy(out, c.h_hash, 32 * n);
    release(s, c);
    return ok;
}

bool cuda_sha256d_messages(std::uint8_t const* const* messages, std::uint32_t const* sizes, std::size_t n,
                           std::uint8_t* out) {
    state& s = get_state();
    if (!s.ok || n > max_hashes) return false;
    if (n == 0) return true;
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < n; ++i) bytes += sizes[i];
    // The kernel reads whole words and may read one past a message.
    std::size_t const padded = (bytes + 3) / 4 * 4 + 8;

    context* const taken = try_acquire(s);
    if (taken == nullptr) return false;
    context& c = *taken;
    cudaStream_t const stream = c.streams[0];
    bool ok = reserve_messages(c, padded, n);
    if (ok) {
        // Gathered into the pinned buffer one after another: each message is
        // copied once, and that copy is the only work the host does per message.
        std::size_t at = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (sizes[i] != 0) std::memcpy(c.h_msg_data + at, messages[i], sizes[i]);
            c.h_msg_offsets[i] = at;
            c.h_msg_sizes[i] = sizes[i];
            at += sizes[i];
        }
        std::memset(c.h_msg_data + bytes, 0, padded - bytes);
        ok = cudaMemcpyAsync(c.d_msg_data, c.h_msg_data, padded, cudaMemcpyHostToDevice, stream) == cudaSuccess &&
             cudaMemcpyAsync(c.d_msg_offsets, c.h_msg_offsets, n * sizeof(u64), cudaMemcpyHostToDevice, stream) == cudaSuccess &&
             cudaMemcpyAsync(c.d_msg_sizes, c.h_msg_sizes, n * sizeof(u32), cudaMemcpyHostToDevice, stream) == cudaSuccess;
    }
    if (ok) {
        u32 const blocks = static_cast<u32>((n + block_size - 1) / block_size);
        sha256d_messages_kernel<<<blocks, block_size, 0, stream>>>(c.d_msg_data, c.d_msg_offsets, c.d_msg_sizes,
                                                                   c.d_msg_out, static_cast<u32>(n));
        ok = cudaGetLastError() == cudaSuccess &&
             cudaMemcpyAsync(c.h_msg_out, c.d_msg_out, 32 * n, cudaMemcpyDeviceToHost, stream) == cudaSuccess;
    }
    if (cudaStreamSynchronize(stream) != cudaSuccess) ok = false;
    if (ok) std::memcpy(out, c.h_msg_out, 32 * n);
    release(s, c);
    return ok;
}

bool cuda_merkle_root(std::uint8_t const* hashes, std::size_t n, std::uint8_t* root, bool* mutated) {
    state& s = get_state();
    if (!s.ok || n == 0 || n > max_hashes) return false;
    context& c = acquire(s);
    cudaStream_t const stream = c.streams[0];
    bool ok = reserve_hashes(c, 32 * n);
    if (ok) {
        std::memcpy(c.h_hash, hashes, 32 * n);
        ok = cudaMemcpyAsync(c.d_hash_a, c.h_hash, 32 * n, cudaMemcpyHostToDevice, stream) == cudaSuccess &&
             cudaMemsetAsync(c.d_hash_flag, 0, sizeof(u32), stream) == cudaSuccess;
    }
    // Every level is one launch on the same stream; the two buffers swap
    // roles from one level to the next. Only the root comes back.
    u32* level = c.d_hash_a;
    u32* above = c.d_hash_b;
    for (std::size_t count = n; ok && count > 1; count = (count + 1) / 2) {
        std::size_t const nodes = (count + 1) / 2;
        u32 const blocks = static_cast<u32>((nodes + block_size - 1) / block_size);
        merkle_level_kernel<<<blocks, block_size, 0, stream>>>(level, above, c.d_hash_flag, static_cast<u32>(count));
        ok = cudaGetLastError() == cudaSuccess;
        u32* const next = above;
        above = level;
        level = next;
    }
    if (ok) {
        ok = cudaMemcpyAsync(c.h_hash, level, 32, cudaMemcpyDeviceToHost, stream) == cudaSuccess &&
             cudaMemcpyAsync(c.h_hash + 32, c.d_hash_flag, sizeof(u32), cudaMemcpyDeviceToHost, stream) == cudaSuccess;
    }
    if (cudaStreamSynchronize(stream) != cudaSuccess) ok = false;
    if (ok) {
        std::memcpy(root, c.h_hash, 32);
        u32 flag = 0;
        std::memcpy(&flag, c.h_hash + 32, sizeof(flag));
        if (mutated != nullptr) *mutated = flag != 0;
    }
    release(s, c);
    return ok;
}

} // namespace secp256k1_turbo::gpu
