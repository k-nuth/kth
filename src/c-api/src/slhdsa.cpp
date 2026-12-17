// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/capi/slhdsa.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <kth/capi/helpers.hpp>
#include <kth/infrastructure/math/slhdsa.hpp>
#include <kth/infrastructure/utility/data.hpp>

namespace {

namespace slhdsa = kth::slhdsa128s;

static_assert(KTH_SLHDSA128S_SEED_SIZE == slhdsa::seed_size);
static_assert(KTH_SLHDSA128S_PUBLIC_KEY_SIZE == slhdsa::public_key_size);
static_assert(KTH_SLHDSA128S_SECRET_KEY_SIZE == slhdsa::secret_key_size);
static_assert(KTH_SLHDSA128S_SIGNATURE_SIZE == slhdsa::signature_size);
static_assert(KTH_SLHDSA128S_MAX_CONTEXT_SIZE == slhdsa::max_context_size);

// A buffer of `size` bytes; none for a size of 0, whatever the pointer.
kth::byte_span bytes(uint8_t const* data, kth_size_t size) {
    return size == 0 ? kth::byte_span{} : kth::byte_span{data, size_t(size)};
}

kth_bool_t write(kth_slhdsa128s_signature_t* out, std::optional<slhdsa::signature_bytes> const& signature) {
    if ( ! signature) {
        return kth::bool_to_int(false);
    }
    std::copy(signature->begin(), signature->end(), out->data);
    return kth::bool_to_int(true);
}

} // namespace

extern "C" {

void kth_slhdsa128s_generate_key_pair(kth_slhdsa128s_secret_key_t* out_secret_key, kth_slhdsa128s_public_key_t* out_public_key,
    kth_slhdsa128s_seed_t secret_seed, kth_slhdsa128s_seed_t secret_prf, kth_slhdsa128s_seed_t public_seed) {
    KTH_PRECONDITION(out_secret_key != nullptr);
    KTH_PRECONDITION(out_public_key != nullptr);
    auto const keys = slhdsa::generate_key_pair(
        slhdsa::seed{secret_seed.data}, slhdsa::seed{secret_prf.data}, slhdsa::seed{public_seed.data});
    std::copy(keys.secret_key.begin(), keys.secret_key.end(), out_secret_key->data);
    std::copy(keys.public_key.begin(), keys.public_key.end(), out_public_key->data);
}

kth_bool_t kth_slhdsa128s_sign(kth_slhdsa128s_signature_t* out_signature, kth_slhdsa128s_secret_key_t secret_key,
    uint8_t const* message, kth_size_t message_size,
    uint8_t const* context, kth_size_t context_size) {
    KTH_PRECONDITION(out_signature != nullptr);
    KTH_PRECONDITION(message != nullptr || message_size == 0);
    KTH_PRECONDITION(context != nullptr || context_size == 0);
    return write(out_signature, slhdsa::sign(
        std::span<uint8_t const, slhdsa::secret_key_size>{secret_key.data},
        bytes(message, message_size), bytes(context, context_size)));
}

kth_bool_t kth_slhdsa128s_sign_hedged(kth_slhdsa128s_signature_t* out_signature, kth_slhdsa128s_secret_key_t secret_key,
    uint8_t const* message, kth_size_t message_size,
    uint8_t const* context, kth_size_t context_size,
    kth_slhdsa128s_seed_t randomness) {
    KTH_PRECONDITION(out_signature != nullptr);
    KTH_PRECONDITION(message != nullptr || message_size == 0);
    KTH_PRECONDITION(context != nullptr || context_size == 0);
    return write(out_signature, slhdsa::sign(
        std::span<uint8_t const, slhdsa::secret_key_size>{secret_key.data},
        bytes(message, message_size), bytes(context, context_size),
        slhdsa::seed{randomness.data}));
}

kth_bool_t kth_slhdsa128s_verify(uint8_t const* public_key, kth_size_t public_key_size,
    uint8_t const* signature, kth_size_t signature_size,
    uint8_t const* message, kth_size_t message_size,
    uint8_t const* context, kth_size_t context_size) {
    KTH_PRECONDITION(public_key != nullptr || public_key_size == 0);
    KTH_PRECONDITION(signature != nullptr || signature_size == 0);
    KTH_PRECONDITION(message != nullptr || message_size == 0);
    KTH_PRECONDITION(context != nullptr || context_size == 0);
    return kth::bool_to_int(slhdsa::verify(
        bytes(public_key, public_key_size), bytes(signature, signature_size),
        bytes(message, message_size), bytes(context, context_size)));
}

} // extern "C"
