// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/capi/domain/chain/sighash_cache.h>

#include <kth/capi/conversions.hpp>
#include <kth/capi/helpers.hpp>
#include <kth/domain/chain/sighash_cache.hpp>

// File-local alias so `kth::cpp_ref<T>(...)` and friends don't
// spell out the full qualified C++ name at every call site.
namespace {
using cpp_t = kth::domain::chain::sighash_cache;
} // namespace

// ---------------------------------------------------------------------------
extern "C" {

// Constructors

kth_sighash_cache_mut_t kth_domain_chain_sighash_cache_construct(kth_transaction_const_t tx) {
    KTH_PRECONDITION(tx != nullptr);
    auto const& tx_cpp = kth::cpp_ref<kth::domain::chain::transaction>(tx);
    return kth::make_owned<cpp_t>(tx_cpp);
}


// Destructor

void kth_domain_chain_sighash_cache_destruct(kth_sighash_cache_mut_t self) {
    kth::del<cpp_t>(self);
}


// Getters

kth_transaction_const_t kth_domain_chain_sighash_cache_tx(kth_sighash_cache_const_t self) {
    KTH_PRECONDITION(self != nullptr);
    return &(kth::cpp_ref<cpp_t>(self).tx());
}


// Operations

kth_hash_t kth_domain_chain_sighash_cache_inpoints_hash(kth_sighash_cache_mut_t self) {
    KTH_PRECONDITION(self != nullptr);
    return kth::to_hash_t(kth::cpp_ref<cpp_t>(self).inpoints_hash());
}

kth_hash_t kth_domain_chain_sighash_cache_sequences_hash(kth_sighash_cache_mut_t self) {
    KTH_PRECONDITION(self != nullptr);
    return kth::to_hash_t(kth::cpp_ref<cpp_t>(self).sequences_hash());
}

kth_hash_t kth_domain_chain_sighash_cache_outputs_hash(kth_sighash_cache_mut_t self) {
    KTH_PRECONDITION(self != nullptr);
    return kth::to_hash_t(kth::cpp_ref<cpp_t>(self).outputs_hash());
}

kth_hash_t kth_domain_chain_sighash_cache_utxos_hash(kth_sighash_cache_mut_t self) {
    KTH_PRECONDITION(self != nullptr);
    return kth::to_hash_t(kth::cpp_ref<cpp_t>(self).utxos_hash());
}

} // extern "C"
