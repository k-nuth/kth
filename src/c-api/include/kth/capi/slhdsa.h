// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_CAPI_SLHDSA_H_
#define KTH_CAPI_SLHDSA_H_

// SLH-DSA-SHA2-128s signatures (NIST FIPS 205). Only in a build with the
// option hybrid_signatures.

#include <stdint.h>

#include <kth/capi/primitives.h>
#include <kth/capi/visibility.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KTH_SLHDSA128S_SEED_SIZE 16
#define KTH_SLHDSA128S_PUBLIC_KEY_SIZE 32
#define KTH_SLHDSA128S_SECRET_KEY_SIZE 64
#define KTH_SLHDSA128S_SIGNATURE_SIZE 7856
#define KTH_SLHDSA128S_MAX_CONTEXT_SIZE 255

typedef struct kth_slhdsa128s_seed_t {
    uint8_t data[KTH_SLHDSA128S_SEED_SIZE];
} kth_slhdsa128s_seed_t;

typedef struct kth_slhdsa128s_public_key_t {
    uint8_t data[KTH_SLHDSA128S_PUBLIC_KEY_SIZE];
} kth_slhdsa128s_public_key_t;

typedef struct kth_slhdsa128s_secret_key_t {
    uint8_t data[KTH_SLHDSA128S_SECRET_KEY_SIZE];
} kth_slhdsa128s_secret_key_t;

typedef struct kth_slhdsa128s_signature_t {
    uint8_t data[KTH_SLHDSA128S_SIGNATURE_SIZE];
} kth_slhdsa128s_signature_t;

// The key pair of three seeds, which have to come from a cryptographic random
// generator. Always writes both outputs.
KTH_EXPORT
void kth_slhdsa128s_generate_key_pair(kth_slhdsa128s_secret_key_t* out_secret_key, kth_slhdsa128s_public_key_t* out_public_key,
    kth_slhdsa128s_seed_t secret_seed, kth_slhdsa128s_seed_t secret_prf, kth_slhdsa128s_seed_t public_seed);

// The deterministic signature of `message` under `secret_key`, bound to
// `context` (NULL with a size of 0 for none). Writes `out_signature` and
// returns true.
//
// Returns false and writes nothing for a context longer than
// KTH_SLHDSA128S_MAX_CONTEXT_SIZE, and for a secret key whose public half is
// not the one of its secret half.
KTH_EXPORT
kth_bool_t kth_slhdsa128s_sign(kth_slhdsa128s_signature_t* out_signature, kth_slhdsa128s_secret_key_t secret_key,
    uint8_t const* message, kth_size_t message_size,
    uint8_t const* context, kth_size_t context_size);

// The same with `randomness` mixed in: a signature that differs each time,
// from fresh random bytes.
KTH_EXPORT
kth_bool_t kth_slhdsa128s_sign_hedged(kth_slhdsa128s_signature_t* out_signature, kth_slhdsa128s_secret_key_t secret_key,
    uint8_t const* message, kth_size_t message_size,
    uint8_t const* context, kth_size_t context_size,
    kth_slhdsa128s_seed_t randomness);

// Whether `signature` is the signature of `message` under `public_key`, bound
// to `context`. False for a public key or a signature of another size, and
// for a context longer than KTH_SLHDSA128S_MAX_CONTEXT_SIZE.
KTH_EXPORT
kth_bool_t kth_slhdsa128s_verify(uint8_t const* public_key, kth_size_t public_key_size,
    uint8_t const* signature, kth_size_t signature_size,
    uint8_t const* message, kth_size_t message_size,
    uint8_t const* context, kth_size_t context_size);

#ifdef __cplusplus
} // extern "C"
#endif

#endif /* KTH_CAPI_SLHDSA_H_ */
