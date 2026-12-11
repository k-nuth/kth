// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_DOMAIN_CHAIN_FASTER_BLOCKS_HPP
#define KTH_DOMAIN_CHAIN_FASTER_BLOCKS_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace kth::domain::chain {

// CHIP-2025-03 activation discovery.
//
// H_a is the first block of a branch whose own median time past reaches the
// activation time. The next block is the first one at the 60-tick interval.
//
// On a valid chain every block's timestamp exceeds the MTP of its parent, which
// makes the MTP non-decreasing along the chain, so "first height with
// MTP >= time" is a monotone predicate and can be bisected instead of walked.
// The lookup is injected so the same search serves the header index, the
// pooled branch and the persisted chain; nothing is cached between calls.

inline constexpr size_t faster_blocks_mtp_span = 11;

// Median (modulo-2 selection, as consensus defines it) of the up to 11
// timestamps ending at `height`. `timestamp_at(height)` yields nullopt when the
// height cannot be read.
template <typename TimestampAt>
[[nodiscard]] constexpr
std::optional<uint32_t> median_time_past_at(size_t height, TimestampAt&& timestamp_at)
        noexcept(noexcept(timestamp_at(height))) {
    std::array<uint32_t, faster_blocks_mtp_span> window{};
    size_t const count = std::min(height + 1, faster_blocks_mtp_span);
    for (size_t i = 0; i < count; ++i) {
        auto const ts = timestamp_at(height - i);
        if ( ! ts) {
            return std::nullopt;
        }
        window[i] = *ts;
    }
    std::sort(window.begin(), window.begin() + count);
    return window[count / 2];
}

// The same median for a block named by identity instead of by height, such as
// one off the active chain: walks `node` and its ancestors. `timestamp_of(node)`
// yields its timestamp; `parent_of(node)` yields nullopt past genesis.
template <typename Node, typename TimestampOf, typename ParentOf>
[[nodiscard]] constexpr
uint32_t median_time_past_of(Node node, TimestampOf&& timestamp_of, ParentOf&& parent_of)
        noexcept(noexcept(timestamp_of(node)) && noexcept(parent_of(node))
            && std::is_nothrow_copy_constructible_v<Node>) {
    std::array<uint32_t, faster_blocks_mtp_span> window{};
    size_t count = 0;
    std::optional<Node> at = node;
    while (at) {
        window[count++] = timestamp_of(*at);
        if (count == faster_blocks_mtp_span) {
            break;
        }
        at = parent_of(*at);
    }
    std::sort(window.begin(), window.begin() + count);
    return window[count / 2];
}

// Precondition (checked): the MTP at `parent_height` reaches `activation_time`.
// Returns nullopt when it does not, or when a timestamp cannot be read.
template <typename TimestampAt>
std::optional<size_t> find_faster_blocks_activation_height(
        size_t parent_height, uint64_t activation_time, TimestampAt&& timestamp_at) {
    auto reached = [&](size_t height) -> std::optional<bool> {
        auto const mtp = median_time_past_at(height, timestamp_at);
        if ( ! mtp) {
            return std::nullopt;
        }
        return uint64_t(*mtp) >= activation_time;
    };

    auto const top = reached(parent_height);
    if ( ! top || ! *top) {
        return std::nullopt;
    }

    size_t lo = 0;
    size_t hi = parent_height;
    while (lo < hi) {
        size_t const mid = lo + (hi - lo) / 2;
        auto const r = reached(mid);
        if ( ! r) {
            return std::nullopt;
        }
        if (*r) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return lo;
}

// CHIP-2025-03 v1.3.0 Future Time Limit (FTL).
//
// Pre-activation (height <= H_a):       now + 7200 (2 hours)
// Post-activation (height >= H_a + 1):
//   if mtp_prev > now + 720:            min(now + 7200, mtp_prev + 1)
//   otherwise:                          now + 720 (12 minutes)
//
// A header timestamp `t` is acceptable iff `t > mtp_prev && t <= max_block_time(...)`.
// `now` MUST be the validating node's own local clock in Unix seconds (never
// adjusted by peer reports).
inline constexpr int64_t legacy_max_future_block_time = 2 * 60 * 60;
inline constexpr int64_t faster_blocks_max_future_block_time = 12 * 60;

[[nodiscard]] constexpr
int64_t max_block_time(bool faster_blocks_active, int64_t mtp_prev, int64_t now) noexcept {
    int64_t const legacy_limit = now + legacy_max_future_block_time;
    if ( ! faster_blocks_active) {
        return legacy_limit;
    }
    int64_t const limit = now + faster_blocks_max_future_block_time;
    if (mtp_prev > limit) {
        return std::min(legacy_limit, mtp_prev + 1);
    }
    return limit;
}

[[nodiscard]] constexpr
bool is_timestamp_acceptable(bool faster_blocks_active, int64_t mtp_prev,
                             int64_t now, int64_t timestamp) noexcept {
    return timestamp > mtp_prev &&
           timestamp <= max_block_time(faster_blocks_active, mtp_prev, now);
}

[[nodiscard]] constexpr
int64_t valid_timestamp_count(bool faster_blocks_active, int64_t mtp_prev,
                              int64_t now) noexcept {
    int64_t const max_time = max_block_time(faster_blocks_active, mtp_prev, now);
    return max_time > mtp_prev ? max_time - mtp_prev : 0;
}

} // namespace kth::domain::chain

#endif // KTH_DOMAIN_CHAIN_FASTER_BLOCKS_HPP
