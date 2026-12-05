// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_DOMAIN_WALLET_OUTPUT_SCRIPT_HPP
#define KTH_DOMAIN_WALLET_OUTPUT_SCRIPT_HPP

#include <cstddef>

#include <kth/domain/chain/script.hpp>
#include <kth/domain/chain/token_data.hpp>
#include <kth/domain/wallet/payment_address.hpp>
#include <kth/infrastructure/math/hash.hpp>

// What the transaction builders of the wallet need to pay an address: the
// script of the output, and the size of the output for the fee.

namespace kth::domain::wallet {

// The script of an output that pays `address`: P2PKH for a public key hash,
// P2SH for a 20-byte script hash and P2SH32 for a 32-byte one. An address
// holds no other kind: its 32-byte hash is always a script hash.
inline
chain::script output_script(payment_address const& address) {
    using chain::script;

    if (address.hash_span().size() == hash_size) {
        return script{script::to_pay_script_hash_32_pattern(address.hash32())};
    }
    auto const version = address.version();
    auto const pays_script = version == payment_address::mainnet_p2sh
        || version == payment_address::testnet_p2sh;
    return script{pays_script
        ? script::to_pay_script_hash_pattern(address.hash20())
        : script::to_pay_public_key_hash_pattern(address.hash20())};
}

// The serialized size of an output that pays `address` and carries `token`:
// 34 bytes for P2PKH without a token, 32 for P2SH and 44 for P2SH32. A token
// adds its prefix byte and its payload, which the output keeps in its script.
inline
size_t output_size(payment_address const& address, chain::token_data_opt const& token) {
    size_t script_size = output_script(address).serialized_size(false);
    if (token.has_value()) {
        script_size += 1 + chain::token::encoding::serialized_size(*token);
    }
    size_t const script_size_varint = script_size < 253 ? 1 : 3;
    return 8 + script_size_varint + script_size;
}

} // namespace kth::domain::wallet

#endif // KTH_DOMAIN_WALLET_OUTPUT_SCRIPT_HPP
