// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_BLOCKCHAIN_POPULATE_TRANSACTION_HPP
#define KTH_BLOCKCHAIN_POPULATE_TRANSACTION_HPP

#include <cstddef>

#include <kth/blockchain/define.hpp>
#include <kth/blockchain/populate/populate_base.hpp>
#include <kth/domain.hpp>

namespace kth::blockchain {

// Forward declaration (already in populate_base.hpp, but explicit for clarity)
struct block_chain;

/// This class is NOT thread safe.
struct KB_API populate_transaction : populate_base {
public:

    populate_transaction(executor_type executor, size_t threads, block_chain const& chain);

    /// Populate the previous output of every input of `tx`, in input order,
    /// against the chain `state` describes (the state of the next block) and
    /// the mempool. The caller is the one task that validates transactions.
    [[nodiscard]]
    code populate(domain::chain::transaction const& tx, domain::chain::chain_state const& state) const;
};

} // namespace kth::blockchain

#endif
