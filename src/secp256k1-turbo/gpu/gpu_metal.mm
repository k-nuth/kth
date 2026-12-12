// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Metal runtime for the GPU kernel (Apple GPUs). The kernel source is
// embedded and compiled by the system Metal compiler on first use; buffers
// use the shared storage mode of the unified memory, so no copies are made.
// A batch is one dispatch: there is no copy to overlap, laying it out takes
// about 1% of the kernel time, and split into chunks (one command buffer
// each) the tail of every chunk left the GPU partly idle, 3% overall.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "gpu_backend.hpp"

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
#include "kernel_slhdsa.h"
#endif

namespace {

constexpr NSUInteger metal_threadgroup = 64;

char const* const kernel_source =
#include "kernel_metal_source.inc"
;

struct context {
    id<MTLBuffer> in = nil;
    id<MTLBuffer> out = nil;
    std::size_t capacity = 0;
    // Hashing: two buffers of hashes that take turns as input and output, and
    // the word the merkle kernel reports equal siblings in.
    id<MTLBuffer> hash_a = nil;
    id<MTLBuffer> hash_b = nil;
    id<MTLBuffer> hash_flag = nil;
    std::size_t hash_capacity = 0;   // bytes of hash_a; hash_b holds half
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
    // SLH-DSA: the records and the verdicts of a part of a batch, twice, so
    // that one part is laid out while the device verifies the one before.
    id<MTLBuffer> slh_records[2] = {nil, nil};
    id<MTLBuffer> slh_out[2] = {nil, nil};
    size_t slh_capacity = 0;    // records of each part
#endif
    bool busy = false;
};

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
// A batch of SLH-DSA goes to the device in parts of this many signatures, 32 MB
// of records each: a part is one command buffer, and a short one keeps the
// device answering to whatever else draws on it.
constexpr size_t slhdsa_part = 4096;
#endif

constexpr int context_count = 4;

struct state {
    bool ok = false;
    std::string name;
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLComputePipelineState> pipeline = nil;
    id<MTLComputePipelineState> field_test = nil;
    id<MTLComputePipelineState> sha256d64 = nil;
    id<MTLComputePipelineState> merkle_level = nil;
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
    id<MTLComputePipelineState> slhdsa128s = nil;
#endif
    id<MTLBuffer> g = nil;
    context ctx[context_count];
    std::mutex m;
    std::condition_variable cv;
};

bool reserve(state& s, context& c, std::size_t n) {
    if (n <= c.capacity) return true;
    std::size_t cap = c.capacity ? c.capacity : 1024;
    while (cap < n) cap *= 2;
    c.in = [s.device newBufferWithLength:cap * sizeof(gpu_raw_input) options:MTLResourceStorageModeShared];
    c.out = [s.device newBufferWithLength:cap options:MTLResourceStorageModeShared];
    if (c.in == nil || c.out == nil) { c.capacity = 0; return false; }
    c.capacity = cap;
    return true;
}

bool reserve_hashes(state& s, context& c, std::size_t bytes) {
    if (bytes <= c.hash_capacity) return true;
    std::size_t cap = c.hash_capacity ? c.hash_capacity : 65536;
    while (cap < bytes) cap *= 2;
    c.hash_a = [s.device newBufferWithLength:cap options:MTLResourceStorageModeShared];
    c.hash_b = [s.device newBufferWithLength:cap / 2 options:MTLResourceStorageModeShared];
    if (c.hash_flag == nil) c.hash_flag = [s.device newBufferWithLength:sizeof(u32) options:MTLResourceStorageModeShared];
    if (c.hash_a == nil || c.hash_b == nil || c.hash_flag == nil) { c.hash_capacity = 0; return false; }
    c.hash_capacity = cap;
    return true;
}

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
bool reserve_slhdsa(state& s, context& c, size_t records) {
    if (records <= c.slh_capacity) return true;
    size_t cap = c.slh_capacity ? c.slh_capacity : 256;
    while (cap < records) cap *= 2;
    c.slh_capacity = 0;
    for (int slot = 0; slot < 2; ++slot) {
        c.slh_records[slot] = [s.device newBufferWithLength:cap * SLH_RECORD_BYTES options:MTLResourceStorageModeShared];
        c.slh_out[slot] = [s.device newBufferWithLength:cap options:MTLResourceStorageModeShared];
        if (c.slh_records[slot] == nil || c.slh_out[slot] == nil) return false;
    }
    c.slh_capacity = cap;
    return true;
}
#endif

context& acquire(state& s) {
    std::unique_lock<std::mutex> lock(s.m);
    for (;;) {
        for (context& c : s.ctx) if (!c.busy) { c.busy = true; return c; }
        s.cv.wait(lock);
    }
}
void release(state& s, context& c) {
    { std::lock_guard<std::mutex> lock(s.m); c.busy = false; }
    s.cv.notify_one();
}

void init(state& st) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (dev == nil) return;
        st.device = dev;
        st.name = [[dev name] UTF8String];
        NSError* err = nil;
        MTLCompileOptions* opts = [MTLCompileOptions new];
        // Tuning aid: KTH_SECP256K1_TURBO_METAL_DEFINES="A=1,B=2" defines macros for the kernel.
        if (char const* defs = std::getenv("KTH_SECP256K1_TURBO_METAL_DEFINES")) {
            NSMutableDictionary* macros = [NSMutableDictionary new];
            for (NSString* kv in [[NSString stringWithUTF8String:defs] componentsSeparatedByString:@","]) {
                NSArray* parts = [kv componentsSeparatedByString:@"="];
                if ([parts count] == 2) macros[parts[0]] = parts[1];
            }
            opts.preprocessorMacros = macros;
        }
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kernel_source] options:opts error:&err];
        if (lib == nil) {
            st.name += " (kernel compile failed: ";
            st.name += err ? [[err localizedDescription] UTF8String] : "?";
            st.name += ")";
            return;
        }
        id<MTLFunction> fn = [lib newFunctionWithName:@"verify_kernel"];
        if (fn == nil) return;
        st.pipeline = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (st.pipeline == nil) return;
        id<MTLFunction> ft = [lib newFunctionWithName:@"field_test_kernel"];
        if (ft != nil) st.field_test = [dev newComputePipelineStateWithFunction:ft error:&err];
        id<MTLFunction> d64 = [lib newFunctionWithName:@"sha256d64_kernel"];
        if (d64 != nil) st.sha256d64 = [dev newComputePipelineStateWithFunction:d64 error:&err];
        id<MTLFunction> lvl = [lib newFunctionWithName:@"merkle_level_kernel"];
        if (lvl != nil) st.merkle_level = [dev newComputePipelineStateWithFunction:lvl error:&err];
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
        id<MTLFunction> slh = [lib newFunctionWithName:@"slhdsa128s_kernel"];
        if (slh != nil) st.slhdsa128s = [dev newComputePipelineStateWithFunction:slh error:&err];
#endif
        st.queue = [dev newCommandQueue];
        if (st.queue == nil) return;
        st.g = [dev newBufferWithBytes:secp256k1_turbo::gpu::g_table_words() length:GPU_G_WORDS * sizeof(u32) options:MTLResourceStorageModeShared];
        if (st.g == nil) return;
        st.ok = true;
    }
}

state& get_state() {
    static state s;
    static std::once_flag once;
    std::call_once(once, [] { init(s); });
    return s;
}

} // namespace

namespace secp256k1_turbo::gpu {

bool metal_available() { return get_state().ok; }
std::string metal_device_name() { return get_state().name; }

bool metal_verify(std::size_t n, bool schnorr, fill_fn const& fill, std::uint8_t* out) {
    state& s = get_state();
    if (!s.ok) return false;
    if (n == 0) return true;
    context& c = acquire(s);
    bool ok = reserve(s, c, n);
    if (ok) @autoreleasepool {
        fill(static_cast<gpu_raw_input*>([c.in contents]), 0, n);
        id<MTLCommandBuffer> cmd = [s.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:s.pipeline];
        [enc setBuffer:c.in offset:0 atIndex:0];
        [enc setBuffer:c.out offset:0 atIndex:1];
        [enc setBuffer:s.g offset:0 atIndex:2];
        u32 const nn = static_cast<u32>(n);
        u32 const sch = schnorr ? 1u : 0u;
        [enc setBytes:&nn length:sizeof(nn) atIndex:3];
        [enc setBytes:&sch length:sizeof(sch) atIndex:4];
        static NSUInteger const tg_env = [] { char const* e = std::getenv("KTH_SECP256K1_TURBO_METAL_TG"); return e ? NSUInteger(std::atoi(e)) : NSUInteger(0); }();
        NSUInteger tg = [s.pipeline maxTotalThreadsPerThreadgroup];
        NSUInteger const want = tg_env ? tg_env : metal_threadgroup;
        if (tg > want) tg = want;
        [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        ok = [cmd status] == MTLCommandBufferStatusCompleted;
        if (ok) std::memcpy(out, [c.out contents], n);
    }
    release(s, c);
    return ok;
}

bool metal_field_test(gpu_field_test_in const* in, std::size_t n, gpu_field_test_out* out) {
    state& s = get_state();
    if (!s.ok || s.field_test == nil) return false;
    if (n == 0) return true;
    @autoreleasepool {
        id<MTLBuffer> bin = [s.device newBufferWithBytes:in length:n * sizeof(gpu_field_test_in) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bout = [s.device newBufferWithLength:n * sizeof(gpu_field_test_out) options:MTLResourceStorageModeShared];
        if (bin == nil || bout == nil) return false;
        id<MTLCommandBuffer> cmd = [s.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:s.field_test];
        [enc setBuffer:bin offset:0 atIndex:0];
        [enc setBuffer:bout offset:0 atIndex:1];
        u32 const nn = static_cast<u32>(n);
        [enc setBytes:&nn length:sizeof(nn) atIndex:2];
        [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if ([cmd status] != MTLCommandBufferStatusCompleted) return false;
        std::memcpy(out, [bout contents], n * sizeof(gpu_field_test_out));
    }
    return true;
}

bool metal_sha256d64(std::uint8_t const* in, std::size_t n, std::uint8_t* out) {
    state& s = get_state();
    if (!s.ok || s.sha256d64 == nil || n > max_hashes) return false;
    if (n == 0) return true;
    context& c = acquire(s);
    bool ok = reserve_hashes(s, c, 64 * n);
    if (ok) @autoreleasepool {
        std::memcpy([c.hash_a contents], in, 64 * n);
        id<MTLCommandBuffer> cmd = [s.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:s.sha256d64];
        [enc setBuffer:c.hash_a offset:0 atIndex:0];
        [enc setBuffer:c.hash_b offset:0 atIndex:1];
        u32 const nn = static_cast<u32>(n);
        [enc setBytes:&nn length:sizeof(nn) atIndex:2];
        NSUInteger tg = [s.sha256d64 maxTotalThreadsPerThreadgroup];
        if (tg > metal_threadgroup) tg = metal_threadgroup;
        [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        ok = [cmd status] == MTLCommandBufferStatusCompleted;
        if (ok) std::memcpy(out, [c.hash_b contents], 32 * n);
    }
    release(s, c);
    return ok;
}

bool metal_merkle_root(std::uint8_t const* hashes, std::size_t n, std::uint8_t* root, bool* mutated) {
    state& s = get_state();
    if (!s.ok || s.merkle_level == nil || n == 0 || n > max_hashes) return false;
    context& c = acquire(s);
    bool ok = reserve_hashes(s, c, 32 * n);
    if (ok) @autoreleasepool {
        std::memcpy([c.hash_a contents], hashes, 32 * n);
        std::memset([c.hash_flag contents], 0, sizeof(u32));
        // Every level is one dispatch of the same command buffer; the two
        // buffers swap roles from one level to the next.
        id<MTLCommandBuffer> cmd = [s.queue commandBuffer];
        id<MTLBuffer> level = c.hash_a;
        id<MTLBuffer> above = c.hash_b;
        NSUInteger tg = [s.merkle_level maxTotalThreadsPerThreadgroup];
        if (tg > metal_threadgroup) tg = metal_threadgroup;
        for (std::size_t count = n; count > 1; count = (count + 1) / 2) {
            id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
            [enc setComputePipelineState:s.merkle_level];
            [enc setBuffer:level offset:0 atIndex:0];
            [enc setBuffer:above offset:0 atIndex:1];
            [enc setBuffer:c.hash_flag offset:0 atIndex:2];
            u32 const nn = static_cast<u32>(count);
            [enc setBytes:&nn length:sizeof(nn) atIndex:3];
            [enc dispatchThreads:MTLSizeMake((count + 1) / 2, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
            [enc endEncoding];
            std::swap(level, above);
        }
        [cmd commit];
        [cmd waitUntilCompleted];
        ok = [cmd status] == MTLCommandBufferStatusCompleted;
        if (ok) {
            std::memcpy(root, [level contents], 32);
            u32 flag = 0;
            std::memcpy(&flag, [c.hash_flag contents], sizeof(flag));
            if (mutated != nullptr) *mutated = flag != 0;
        }
    }
    release(s, c);
    return ok;
}

#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
bool metal_slhdsa128s_verify(size_t n, slhdsa128s_fill_fn const& fill, uint8_t* out) {
    state& s = get_state();
    if (!s.ok || s.slhdsa128s == nil) return false;
    if (n == 0) return true;
    context& c = acquire(s);
    bool ok = reserve_slhdsa(s, c, n < slhdsa_part ? n : slhdsa_part);
    if (ok) @autoreleasepool {
        NSUInteger tg = [s.slhdsa128s maxTotalThreadsPerThreadgroup];
        if (tg > metal_threadgroup) tg = metal_threadgroup;
        // The part the device is verifying, if any: its verdicts are taken
        // once the next part is laid out and on its way.
        id<MTLCommandBuffer> in_flight = nil;
        size_t in_flight_begin = 0;
        size_t in_flight_count = 0;
        int in_flight_slot = 0;
        auto const collect = [&] {
            if (in_flight == nil) return;
            [in_flight waitUntilCompleted];
            if ([in_flight status] != MTLCommandBufferStatusCompleted) ok = false;
            if (ok) std::memcpy(out + in_flight_begin, [c.slh_out[in_flight_slot] contents], in_flight_count);
            in_flight = nil;
        };
        int slot = 0;
        for (size_t begin = 0; begin < n && ok; begin += slhdsa_part) {
            size_t const count = n - begin < slhdsa_part ? n - begin : slhdsa_part;
            // The buffers are of the memory the device shares: the records
            // are written where the kernel reads them.
            fill(static_cast<uint8_t*>([c.slh_records[slot] contents]), begin, begin + count);
            id<MTLCommandBuffer> cmd = [s.queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
            [enc setComputePipelineState:s.slhdsa128s];
            [enc setBuffer:c.slh_records[slot] offset:0 atIndex:0];
            [enc setBuffer:c.slh_out[slot] offset:0 atIndex:1];
            u32 const nn = u32(count);
            [enc setBytes:&nn length:sizeof(nn) atIndex:2];
            [enc dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
            [enc endEncoding];
            [cmd commit];
            collect();
            in_flight = cmd;
            in_flight_begin = begin;
            in_flight_count = count;
            in_flight_slot = slot;
            slot ^= 1;
        }
        collect();
    }
    release(s, c);
    return ok;
}
#endif

} // namespace secp256k1_turbo::gpu
