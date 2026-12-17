// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/blockchain/populate/populate_transaction.hpp>

#include <cstddef>
#include <cstdint>
#include <utility>

#include <kth/blockchain/define.hpp>
#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain.hpp>

namespace kth::blockchain {

using namespace kd::chain;

#define NAME "populate_transaction"

// Database access is limited to calling populate_base.

populate_transaction::populate_transaction(executor_type executor, size_t threads, block_chain const& chain)
    : populate_base(std::move(executor), threads, chain)
{}

code populate_transaction::populate(domain::chain::transaction const& tx, domain::chain::chain_state const& state) const {
    // Chain state is for the next block, so always > 0.
    KTH_ASSERT(state.height() > 0);
    auto const chain_height = state.height() - 1u;
    auto const median_time_past = state.median_time_past();

    //*************************************************************************
    // CONSENSUS:
    // It is OK for us to restrict *pool* transactions to those that do not
    // collide with any in the chain (as well as any in the pool) as collision
    // will result in monetary destruction and we don't want to facilitate it.
    // We must allow collisions in *block* validation if that is configured as
    // otherwise will will not follow the chain when a collision is mined.
    // Knuth does not look for a confirmed duplicate of a pool transaction.
    //*************************************************************************

    for (auto const& input : tx.inputs()) {
        // Tx-validation path: allow unconfirmed (mempool) parents.
        if (auto const ec = populate_prevout(chain_height, input.previous_output(), false, median_time_past)) {
            // A store that did not answer. Returning success here and letting the
            // empty prevout cache speak would hand the validator a verdict about
            // the transaction built from a failure of this node.
            return ec;
        }
    }

    return error::success;
}

} // namespace kth::blockchain
