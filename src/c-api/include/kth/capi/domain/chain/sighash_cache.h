// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_CAPI_DOMAIN_CHAIN_SIGHASH_CACHE_H_
#define KTH_CAPI_DOMAIN_CHAIN_SIGHASH_CACHE_H_

#include <stdint.h>

#include <kth/capi/primitives.h>
#include <kth/capi/visibility.h>

typedef void* kth_sighash_cache_mut_t;
typedef void const* kth_sighash_cache_const_t;

#ifdef __cplusplus
extern "C" {
#endif

// Constructors

/**
 * @return Owned `kth_sighash_cache_mut_t`. Caller must release with `kth_domain_chain_sighash_cache_destruct`.
 * @param tx Borrowed input. Not copied: the resulting object keeps a reference, so `tx` must outlive it and must not change meanwhile.
 */
KTH_EXPORT KTH_OWNED
kth_sighash_cache_mut_t kth_domain_chain_sighash_cache_construct(kth_transaction_const_t tx);


// Destructor

/** No-op if `self` is null. */
KTH_EXPORT
void kth_domain_chain_sighash_cache_destruct(kth_sighash_cache_mut_t self);


// Getters

/** @return Borrowed `kth_transaction_const_t` view into `self`. Do not destruct; the parent object retains ownership. Invalidated by any mutation of `self`. */
KTH_EXPORT
kth_transaction_const_t kth_domain_chain_sighash_cache_tx(kth_sighash_cache_const_t self);


// Operations

KTH_EXPORT
kth_hash_t kth_domain_chain_sighash_cache_inpoints_hash(kth_sighash_cache_mut_t self);

KTH_EXPORT
kth_hash_t kth_domain_chain_sighash_cache_sequences_hash(kth_sighash_cache_mut_t self);

KTH_EXPORT
kth_hash_t kth_domain_chain_sighash_cache_outputs_hash(kth_sighash_cache_mut_t self);

KTH_EXPORT
kth_hash_t kth_domain_chain_sighash_cache_utxos_hash(kth_sighash_cache_mut_t self);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // KTH_CAPI_DOMAIN_CHAIN_SIGHASH_CACHE_H_
