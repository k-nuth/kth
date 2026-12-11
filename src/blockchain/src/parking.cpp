// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/blockchain/parking.hpp>

#include <algorithm>

#include <kth/infrastructure/utility/assert.hpp>

namespace kth::blockchain::parking {

using database::header_index;

uint256_t required_work(header_index const& index,
                        index_t fork_idx,
                        index_t validated_tip_idx) {

    // Preconditions, enforced in release too: everything below reads the index by
    // these values and subtracts one work from the other. A null or out-of-range
    // index is an out-of-bounds read, and a fork that is not on the tip's chain
    // makes the subtraction wrap — a threshold no branch can ever clear, or one
    // every branch clears. Neither is something to carry on from quietly.
    KTH_CONTRACT(fork_idx != header_index::null_index);
    KTH_CONTRACT(validated_tip_idx != header_index::null_index);
    KTH_CONTRACT(fork_idx < index.size());
    KTH_CONTRACT(validated_tip_idx < index.size());
    KTH_CONTRACT(index.get_height(fork_idx) <= index.get_height(validated_tip_idx));
    KTH_CONTRACT(index.get_ancestor(validated_tip_idx, index.get_height(fork_idx)) == fork_idx);

    auto const fork_work = index.get_chain_work(fork_idx);
    auto const tip_work = index.get_chain_work(validated_tip_idx);

    // The general rule: twice what the validated chain gained since the fork.
    auto const full = tip_work + (tip_work - fork_work);

    auto const depth = index.get_height(validated_tip_idx) - index.get_height(fork_idx);
    if (depth < 1 || depth > 3) {
        return full;
    }

    // Shallow fork (BCHN v29.2.0 FindMostWorkChain, validation.cpp:2691):
    //   case 3: case 2: pindexExtraPow = pindexExtraPow->pprev; [[fallthrough]];
    //   case 1: requiredWork += (pindexExtraPow->nChainWork - fork_work) >> 1;
    // Depth 1 charges W_1 >> 1, depth 2 charges W_1 >> 1, and depth 3 walks
    // back only one block (tip->pprev), charging (W_1 + W_2) >> 1.
    auto extra_idx = validated_tip_idx;
    if (depth == 2 || depth == 3) {
        extra_idx = index.get_parent_index(extra_idx);
        if (extra_idx == header_index::null_index) {
            // Broken ancestry: charge the full penalty rather than let a branch
            // through on a threshold computed from a chain we cannot walk.
            return full;
        }
    }

    return tip_work + ((index.get_chain_work(extra_idx) - fork_work) >> 1);
}

#if defined(KTH_CURRENCY_BCH)
uint256_t penalty(uint256_t const& tip_work,
                  uint256_t const& fork_work,
                  uint64_t tick_depth) {
    KTH_CONTRACT(tip_work >= fork_work);
    uint256_t defending_work = tip_work - fork_work;
    if (tick_depth < lock_in_ticks) {
        defending_work >>= sub_cap_shift;
    }
    return defending_work;
}

uint256_t required_work(uint256_t const& tip_work,
                        uint256_t const& fork_work,
                        uint64_t tick_depth) {
    return tip_work + penalty(tip_work, fork_work, tick_depth);
}

uint256_t required_work(header_index const& index,
                        index_t fork_idx,
                        index_t validated_tip_idx,
                        domain::chain::block_ticks const& schedule) {
    KTH_CONTRACT(fork_idx != header_index::null_index);
    KTH_CONTRACT(validated_tip_idx != header_index::null_index);
    KTH_CONTRACT(fork_idx < index.size());
    KTH_CONTRACT(validated_tip_idx < index.size());
    auto const tip_height = index.get_height(validated_tip_idx);
    auto const fork_height = index.get_height(fork_idx);
    KTH_CONTRACT(fork_height <= tip_height);
    KTH_CONTRACT(index.get_ancestor(validated_tip_idx, fork_height) == fork_idx);

    // CHIP-2025-03 v1.3.0: the tick-scaled ratio applies once H_a + 1 is part
    // of the defending branch (height(def) >= H_a + 1). While the defending
    // tip is still at or below H_a (or the schedule is uniform), retain the
    // legacy count-keyed penalty.
    if (schedule.schedule().empty() || uint64_t(tip_height) <= schedule.schedule().front().height) {
        return required_work(index, fork_idx, validated_tip_idx);
    }
    auto const tick_depth = schedule.height_to_tick(uint64_t(tip_height))
                          - schedule.height_to_tick(uint64_t(fork_height));
    uint256_t const tip_work = index.get_chain_work(validated_tip_idx);
    uint256_t const fork_work = index.get_chain_work(fork_idx);
    return required_work(tip_work, fork_work, tick_depth);
}
#endif

} // namespace kth::blockchain::parking
