// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_BLOCKCHAIN_BATCH_DIAGNOSTICS_HPP
#define KTH_BLOCKCHAIN_BATCH_DIAGNOSTICS_HPP

#include <kth/blockchain/validate/batch_validate.hpp>

namespace kth::blockchain::detail {

struct batch_validation_failure {
    code reason;
    std::optional<size_t> block;
};

// On success, report the number of transactions whose scripts were reused.
[[nodiscard]] KB_API
std::expected<size_t, batch_validation_failure> validate_block_batch(
    block_chain& chain,
    settings const& settings,
    domain::config::network network,
    std::vector<block_const_ptr> const& blocks,
    std::span<hash_list const> txids,
    size_t start_height,
    database::header_abla_record const* unpublished_parent);

} // namespace kth::blockchain::detail

#endif // KTH_BLOCKCHAIN_BATCH_DIAGNOSTICS_HPP
