// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Host side of the GPU backends: input layout, the shared G table in device
// layout, and the entry points of the CUDA and Metal runtimes. Every runtime
// call returns false on failure (no device, driver error), in which case the
// caller verifies the batch on the CPU instead.

#ifndef KTH_SECP256K1_TURBO_GPU_BACKEND_HPP
#define KTH_SECP256K1_TURBO_GPU_BACKEND_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "kernel_core.h"

namespace secp256k1_turbo {

struct signature_input;

namespace gpu {

// Lays out one signature for the kernel (the same for ECDSA and Schnorr):
// byte-order conversion and the structural checks on the key encoding.
void fill_raw_input(signature_input const& in, gpu_raw_input& out);

// The G comb table as the kernel reads it (GPU_G_WORDS words, limb-major).
std::uint32_t const* g_table_words();

// The kernel compiled for the host (reference and fallback for the tests).
std::uint32_t verify_one_host(gpu_raw_input const& in, bool schnorr);

// The device-side field self-test (tests only).
void field_test_host(gpu_field_test_in const& in, gpu_field_test_out& out);

// The hashing kernels compiled for the host (reference for the tests).
// Double SHA-256 of n 64-byte inputs, 32 bytes out each.
void sha256d64_host(std::uint8_t const* in, std::size_t n, std::uint8_t* out);
// Merkle root of n >= 1 hashes; *mutated says whether two equal siblings were
// hashed at any level.
void merkle_root_host(std::uint8_t const* hashes, std::size_t n, std::uint8_t* root, bool* mutated);

// Double SHA-256 of n messages of any length: message i is sizes[i] bytes at
// data + offsets[i], and its hash goes to out + 32 * i.
void sha256d_messages_host(std::uint8_t const* data, std::size_t data_size, std::uint64_t const* offsets,
                           std::uint32_t const* sizes, std::size_t n, std::uint8_t* out);

// SLH-DSA-SHA2-128s (kernel_slhdsa.h). A record is what the kernel reads for
// one signature: the public key (32 bytes), the message (32) and the signature
// (7,856), one after another.
constexpr std::size_t slhdsa128s_record_size = 32 + 32 + 7856;
// The kernel compiled for the host (reference for the tests): 1 when the
// signature of the record verifies.
std::uint32_t slhdsa128s_verify_host(std::uint8_t const* record);
// The same from the output of H_msg, 30 bytes, in place of the message of the
// record: every step of a verification but the hash of the message, for the
// vectors whose message is not of 32 bytes.
std::uint32_t slhdsa128s_verify_digest_host(std::uint8_t const* record, std::uint8_t const* digest30);
// fill(dst, begin, end) must lay out the records of [begin, end) one after
// another from dst.
using slhdsa128s_fill_fn = std::function<void(std::uint8_t* dst, std::size_t begin, std::size_t end)>;

// A merkle tree is hashed in 32-bit indices on the device.
constexpr std::size_t max_hashes = std::size_t(1) << 27;

// The runtimes hand the caller their own input buffer (pinned or shared
// memory) to fill, so a batch is written once: fill(dst, begin, end) must
// lay out entries [begin, end) at dst[begin] .. dst[end - 1].
using fill_fn = std::function<void(gpu_raw_input* dst, std::size_t begin, std::size_t end)>;

#if defined(KTH_SECP256K1_TURBO_HAVE_CUDA)
bool cuda_available();
std::string cuda_device_name();
// Verdicts (0 or 1) to out[0] .. out[n - 1].
bool cuda_verify(std::size_t n, bool schnorr, fill_fn const& fill, std::uint8_t* out);
bool cuda_field_test(gpu_field_test_in const* in, std::size_t n, gpu_field_test_out* out);
// Double SHA-256 of n 64-byte inputs to out (32 bytes each).
bool cuda_sha256d64(std::uint8_t const* in, std::size_t n, std::uint8_t* out);
// Merkle root of n >= 1 hashes, every level on the device.
bool cuda_merkle_root(std::uint8_t const* hashes, std::size_t n, std::uint8_t* root, bool* mutated);
// Double SHA-256 of n messages of any length: message i is sizes[i] bytes at
// messages[i]. False, with nothing written, also when every context is busy.
bool cuda_sha256d_messages(std::uint8_t const* const* messages, std::uint32_t const* sizes, std::size_t n,
                           std::uint8_t* out);
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
// Verdicts (0 or 1) of n SLH-DSA-SHA2-128s signatures to out[0] .. out[n - 1].
bool cuda_slhdsa128s_verify(std::size_t n, slhdsa128s_fill_fn const& fill, std::uint8_t* out);
#endif
#endif

#if defined(KTH_SECP256K1_TURBO_HAVE_METAL)
bool metal_available();
std::string metal_device_name();
bool metal_verify(std::size_t n, bool schnorr, fill_fn const& fill, std::uint8_t* out);
bool metal_field_test(gpu_field_test_in const* in, std::size_t n, gpu_field_test_out* out);
bool metal_sha256d64(std::uint8_t const* in, std::size_t n, std::uint8_t* out);
bool metal_merkle_root(std::uint8_t const* hashes, std::size_t n, std::uint8_t* root, bool* mutated);
#if defined(KTH_SECP256K1_TURBO_HAVE_SLHDSA)
// Verdicts (0 or 1) of n SLH-DSA-SHA2-128s signatures to out[0] .. out[n - 1].
bool metal_slhdsa128s_verify(size_t n, slhdsa128s_fill_fn const& fill, uint8_t* out);
#endif
#endif

} // namespace gpu
} // namespace secp256k1_turbo

#endif
