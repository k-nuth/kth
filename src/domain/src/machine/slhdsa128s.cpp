// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/domain/machine/slhdsa128s.hpp>

#if defined(KTH_CURRENCY_BCH)

#include <kth/domain/machine/sig_schemes.hpp>

// Vendored pq-code-package/slhdsa-c (NIST FIPS 205), SHA-2 subset, as vendored
// by BCHN's CHIP-2026-06 prototype. See slhdsa/KTH-VENDORING.md.
#include "slhdsa/slh_dsa.h"

namespace kth::domain::machine {

bool verify_slhdsa128s_message(byte_span native_pubkey, byte_span signature, byte_span message, byte_span context) {
    if (native_pubkey.size() != sig_schemes::slhdsa128s_pubkey_size ||
        signature.size() != sig_schemes::slhdsa128s_signature_size ||
        context.size() > 255) {
        return false;
    }
    return slh_verify(message.data(), message.size(),
                      signature.data(), signature.size(),
                      context.empty() ? nullptr : context.data(), context.size(),
                      native_pubkey.data(), &slh_dsa_sha2_128s) == 1;
}

bool verify_slhdsa128s(byte_span native_pubkey, byte_span signature, hash_digest const& digest) {
    return verify_slhdsa128s_message(native_pubkey, signature, byte_span{digest.data(), digest.size()}, {});
}

} // namespace kth::domain::machine

#endif // KTH_CURRENCY_BCH
