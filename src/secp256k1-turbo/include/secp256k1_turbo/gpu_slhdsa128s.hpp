// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Verification of SLH-DSA-SHA2-128s signatures (NIST FIPS 205) on the GPU, a
// batch at a time, one thread of the device per signature.
//
// What it verifies is slh_verify (Algorithm 24) of a message of 32 bytes with
// an empty context: the signatures of a script, whose message is a hash. A
// verification is some 2,200 compressions of SHA-256 and nothing else, which
// is the work a GPU does best.
//
// It runs on the device the other kernels of this library use. A build has it
// when it has both the signatures of two schemes (KTH_WITH_HYBRID_SIGNATURES)
// and the CUDA or the Metal runtime; in any other build, and when no device is
// found, available() is false and verify() does nothing.

#ifndef KTH_SECP256K1_TURBO_GPU_SLHDSA128S_HPP
#define KTH_SECP256K1_TURBO_GPU_SLHDSA128S_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace secp256k1_turbo::gpu_slhdsa128s {

inline constexpr std::size_t public_key_size = 32;
inline constexpr std::size_t message_size = 32;
inline constexpr std::size_t signature_size = 7856;

// One signature to verify: where its three parts are, each of the size above.
struct signature_input {
    std::uint8_t const* public_key;
    std::uint8_t const* message;
    std::uint8_t const* signature;
};

// A device is present and its runtime started.
bool available();
// Its name ("" when unavailable).
std::string device_name();

// The number of signatures from which a batch goes to the device, 0 when the
// device is not to be used (there is none, or it was turned off). A launch
// lasts some milliseconds however few signatures it holds, the time one thread
// of the device takes for one of them, so below some tens of signatures one
// core is faster. The environment variable
// KTH_SECP256K1_TURBO_GPU_SLHDSA_MIN_BATCH sets the initial value, and "off"
// or 0, like set_min_batch(0), tells callers never to use the device.
std::size_t min_batch();
void set_min_batch(std::size_t n);

// results[i] = 1 if inputs[i] is a valid signature, 0 otherwise.
// results.size() must be >= inputs.size().
//
// False when the work was not done: the build has no runtime for it, no device
// was found, or the device failed. What `results` holds is then of no use, and
// the caller verifies on the CPU.
//
// A batch goes to the device in parts, laid out by the host threads of
// set_host_threads() (batch_verify.hpp) while the device verifies the part
// before. A launch has a fixed cost and a signature is 7,856 bytes to carry,
// so the device pays from some hundreds of signatures on.
bool verify(std::span<signature_input const> inputs, std::span<std::uint8_t> results);

} // namespace secp256k1_turbo::gpu_slhdsa128s

#endif
