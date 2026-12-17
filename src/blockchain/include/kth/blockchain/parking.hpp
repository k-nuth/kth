// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_BLOCKCHAIN_PARKING_HPP
#define KTH_BLOCKCHAIN_PARKING_HPP

#include <cstdint>

#include <kth/blockchain/define.hpp>
#include <kth/database/header_index.hpp>
#if defined(KTH_CURRENCY_BCH)
#include <kth/domain/chain/block_ticks.hpp>
#endif

namespace kth::blockchain::parking {

// Deep-reorg parking (BCHN -parkdeepreorg / -automaticunparking).
//
// Greater cumulative work is not, by itself, enough to move the node onto
// another branch. A branch that would rewind more than one block from the
// *validated* chain is "parked": it stays in the index, keeps accumulating
// work, and only activates once it clears the threshold below. This is what
// stops a node from following a short-lived heavier fork, and it is why an
// attacker needs a sustained majority rather than a momentary work lead.
//
// BCHN parks a block at AcceptBlock and clears the flag in FindMostWorkChain.
// KTH is header-first: the decision is recomputed from chain work every time a
// branch is evaluated as a reorg candidate, so there is no park bit to persist
// and no unpark step — a branch that clears the threshold is simply not parked
// on that evaluation.
//
// Heights and indices here are those of the *validated* chain (BCHN's m_chain),
// not the header tip. A branch that forks above the validated tip rewinds no
// validated block, so it is never parked: switching to it costs nothing.

using index_t = database::header_index::index_t;

// BCHN AcceptBlock: park iff activating the branch would rewind more than one
// block, i.e. `pindexFork->nHeight + 1 < m_chain.Height()`.
[[nodiscard]]
constexpr bool is_deep_reorg(int32_t fork_height, int32_t validated_tip_height) {
    return fork_height + 1 < validated_tip_height;
}

// Work a parked branch must exceed to activate (BCHN FindMostWorkChain's
// `requiredWork`): the validated tip's work plus, again, everything the
// validated chain gained since the fork — twice the post-fork work.
//
// For forks one to three blocks deep the penalty matches BCHN v29.2.0
// (validation.cpp FindMostWorkChain):
//   - depth 1: half of the tip block's work             (W_1 >> 1)
//   - depth 2: half of the first block after the fork   (W_1 >> 1)
//   - depth 3: half of the first two blocks after fork  ((W_1 + W_2) >> 1)
//   - depth >= 4: all work gained since the fork        (D)
//
// `fork_idx` must be an ancestor of `validated_tip_idx`; both must be valid.
[[nodiscard]]
uint256_t required_work(database::header_index const& index,
                        index_t fork_idx,
                        index_t validated_tip_idx);

#if defined(KTH_CURRENCY_BCH)
// CHIP-2025-03 v1.3.0 tick-scaled parking constants.
inline constexpr uint64_t lock_in_ticks = 2400;
inline constexpr unsigned int sub_cap_shift = 3;

// Post-activation parking penalty P for a defending span [fork_work, tip_work]
// of `tick_depth` ticks:
//   - tick_depth < 2400:  P = (tip_work - fork_work) >> 3  (floor(D / 8))
//   - tick_depth >= 2400: P = tip_work - fork_work         (D)
// Precondition: tip_work >= fork_work.
[[nodiscard]]
uint256_t penalty(uint256_t const& tip_work,
                  uint256_t const& fork_work,
                  uint64_t tick_depth);

// Post-activation automatic-unparking threshold: tip_work + penalty(...).
// A competing branch unparks iff branch_work > required_work(...).
[[nodiscard]]
uint256_t required_work(uint256_t const& tip_work,
                        uint256_t const& fork_work,
                        uint64_t tick_depth);

// After the defending branch connects H_a + 1 (height(tip) > H_a), applies the
// CHIP-2025-03 v1.3.0 two-arm tick-scaled ratio (D >> 3 for tick_depth < 2400,
// D for tick_depth >= 2400). While the defending tip is at or below H_a (or
// the schedule is uniform), retains the legacy count-keyed penalty above.
// The owner supplies the defending branch's schedule; the competing branch
// never determines the penalty.
[[nodiscard]]
uint256_t required_work(database::header_index const& index,
                        index_t fork_idx,
                        index_t validated_tip_idx,
                        domain::chain::block_ticks const& schedule);
#endif

} // namespace kth::blockchain::parking

#endif // KTH_BLOCKCHAIN_PARKING_HPP
