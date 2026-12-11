// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/blockchain/validate/validate_header.hpp>

#include <algorithm>
#include <expected>
#include <optional>

#include <spdlog/spdlog.h>

#include <kth/blockchain/header_index.hpp>
#include <kth/blockchain/settings.hpp>
#include <kth/domain.hpp>
#include <kth/domain/chain/faster_blocks.hpp>
#include <kth/infrastructure/utility/timer.hpp>

namespace kth::blockchain {

using namespace kth::domain::chain;
using namespace kth::infrastructure::config;

validate_header::validate_header(settings const& settings, domain::config::network network)
    : settings_(settings)
    , checkpoints_(settings.checkpoints_sorted)
    , configured_flags_(settings.enabled_flags())
    , network_(network)
    , retarget_(network != domain::config::network::regtest)
{}

// Context-free validation
// -----------------------------------------------------------------------------

code validate_header::check(domain::chain::header const& header) const {
    // Delegate to header's check() which validates:
    // 1. Proof of work (hash <= target derived from bits)
    // 2. Timestamp not too far in future (2 hours)
    auto const hash = domain::chain::hash(header);
    return header.check(hash, retarget_);
}

// Chain-context validation
// -----------------------------------------------------------------------------

code validate_header::accept(domain::chain::header const& header, size_t height,
                             hash_digest const& previous) const {
    // Validate chain continuity
    if (header.previous_block_hash() != previous) {
        spdlog::warn("[validate_header] accept() Missing parent at height {}: header.prev_hash={}, expected={}",
            height, encode_hash(header.previous_block_hash()), encode_hash(previous));
        return error::store_block_missing_parent;
    }

    auto const hash = domain::chain::hash(header);

    // Validate against checkpoints
    if (is_checkpoint_conflict(hash, height)) {
        return error::checkpoints_failed;
    }

    return error::success;
}

// Combined validation
// -----------------------------------------------------------------------------

code validate_header::validate(domain::chain::header const& header, size_t height,
                               hash_digest const& previous) const {
    // If under checkpoint, we can skip PoW validation (trusted headers)
    // This is a significant optimization during IBD
    if (!is_under_checkpoint(height)) {
        auto const ec = check(header);
        if (ec) {
            return ec;
        }
    }

    return accept(header, height, previous);
}

// Checkpoint helpers
// -----------------------------------------------------------------------------

bool validate_header::is_checkpoint_conflict(hash_digest const& hash, size_t height) const {
    // Check if there's a checkpoint at this height
    auto const it = std::find_if(checkpoints_.begin(), checkpoints_.end(),
        [height](checkpoint const& cp) {
            return cp.height() == height;
        });

    // If checkpoint exists at this height, hash must match
    if (it != checkpoints_.end()) {
        if (hash != it->hash()) {
            spdlog::warn("[validate_header] Checkpoint conflict at height {}: "
                "received hash {} but expected {}",
                height, encode_hash(hash), encode_hash(it->hash()));
            return true;
        }
    }

    return false;
}

bool validate_header::is_under_checkpoint(size_t height) const {
    return !settings_.full_validation && height <= last_checkpoint_height();
}

bool validate_header::is_checkpoint_height(size_t height) const {
    return std::any_of(checkpoints_.begin(), checkpoints_.end(),
        [height](checkpoint const& cp) {
            return cp.height() == height;
        });
}

std::optional<hash_digest> validate_header::checkpoint_hash(size_t height) const {
    auto const it = std::find_if(checkpoints_.begin(), checkpoints_.end(),
        [height](checkpoint const& cp) {
            return cp.height() == height;
        });

    if (it != checkpoints_.end()) {
        return it->hash();
    }

    return std::nullopt;
}

size_t validate_header::last_checkpoint_height() const {
    if (checkpoints_.empty()) {
        return 0;
    }

    // Checkpoints are sorted, so last one has highest height
    return checkpoints_.back().height();
}

// =============================================================================
// Full validation with header_index
// =============================================================================

// Precondition: map.bits.high (and version.high, timestamp.high) must equal
// the height of parent_idx. This function traverses backwards from parent_idx,
// so the map ranges must start at the parent's height.
// (When C++26 is available, replace with contract: pre(map.bits.high == index.get_height(parent_idx)))
std::expected<chain_state::data, code> validate_header::collect_historical_data(
    chain_state::map const& map,
    header_index::index_t parent_idx,
    header_index const& index) const {

    KTH_ASSERT(parent_idx == header_index::null_index ||
               map.bits.high == static_cast<size_t>(index.get_height(parent_idx)));

    chain_state::data data{};

    // Resize all containers
    data.bits.ordered.resize(map.bits.count);
    data.version.ordered.resize(map.version.count);
    data.timestamp.ordered.resize(map.timestamp.count);

    // Calculate maximum steps needed
    auto const max_count = std::max({map.bits.count, map.version.count, map.timestamp.count});

    if (max_count == 0) {
        return data;
    }

    // Single traversal collecting all data types
    auto idx = parent_idx;
    for (size_t step = 0; step < max_count && idx != header_index::null_index; ++step) {
        // Collect bits if still needed (store in reverse order)
        if (step < map.bits.count) {
            data.bits.ordered[map.bits.count - 1 - step] = index.get_bits(idx);
        }

        // Collect versions if still needed
        if (step < map.version.count) {
            data.version.ordered[map.version.count - 1 - step] = index.get_version(idx);
        }

        // Collect timestamps if still needed
        if (step < map.timestamp.count) {
            data.timestamp.ordered[map.timestamp.count - 1 - step] = index.get_timestamp(idx);
        }

        idx = index.get_parent_index(idx);
    }

    // Verify we collected enough data
    if (idx == header_index::null_index) {
        // Check if we collected all required data
        auto const parent_height = index.get_height(parent_idx);
        if (parent_height + 1 < int32_t(max_count)) {
            spdlog::warn("[validate_header] collect_historical_data: insufficient chain depth, "
                "need {} but only have {}", max_count, parent_height + 1);
            return std::unexpected(error::operation_failed);
        }
    }

    // Collect retarget timestamp if needed (separate lookup via skip pointers)
    if (map.timestamp_retarget != chain_state::map::unrequested) {
        auto const retarget_height = int32_t(map.timestamp_retarget);
        auto retarget_idx = index.get_ancestor(parent_idx, retarget_height);

        if (retarget_idx == header_index::null_index) {
            spdlog::warn("[validate_header] collect_historical_data: could not find retarget ancestor at height {}",
                retarget_height);
            return std::unexpected(error::operation_failed);
        }

#if defined(KTH_CURRENCY_LTC)
        // Litecoin uses (retarget - 1) for some reason
        if (retarget_height > 0) {
            retarget_idx = index.get_parent_index(retarget_idx);
        }
#endif
        data.timestamp.retarget = index.get_timestamp(retarget_idx);
    }

    return data;
}

#if defined(KTH_CURRENCY_BCH)
chain_state::assert_anchor_block_info_t validate_header::get_asert_anchor_block() const {
    using namespace kth::domain;

    auto const height = network_map(network_
                                , mainnet_asert_anchor_block_height
                                , testnet_asert_anchor_block_height
                                , size_t(0)
                                , testnet4_asert_anchor_block_height
                                , scalenet_asert_anchor_block_height
                                , chipnet_asert_anchor_block_height
                                );

    auto const ancestor_time = network_map(network_
                                , mainnet_asert_anchor_block_ancestor_time
                                , testnet_asert_anchor_block_ancestor_time
                                , size_t(0)
                                , testnet4_asert_anchor_block_ancestor_time
                                , scalenet_asert_anchor_block_ancestor_time
                                , chipnet_asert_anchor_block_ancestor_time
                                );

    uint32_t const bits = network_map(network_
                                , mainnet_asert_anchor_block_bits
                                , testnet_asert_anchor_block_bits
                                , size_t(0)
                                , testnet4_asert_anchor_block_bits
                                , scalenet_asert_anchor_block_bits
                                , chipnet_asert_anchor_block_bits
                                );

    return {height, ancestor_time, bits};
}
#endif // KTH_CURRENCY_BCH

std::expected<chain_state::ptr, code> validate_header::chain_state_at(
    header const& header,
    hash_digest const& hash,
    size_t height,
    header_index::index_t parent_idx,
    header_index const& index,
    domain::chain::abla::state const* abla_state) const {

    auto data_result = build_chain_state_data(height, header, hash, parent_idx, index);
    if ( ! data_result) {
        return std::unexpected(data_result.error());
    }

#if defined(KTH_CURRENCY_BCH)
    // The state of THIS block, from the pipeline; otherwise the placeholder
    // build_chain_state_data left.
    if (abla_state) {
        data_result->abla_state = *abla_state;
    }
    auto const anchor = get_asert_anchor_block();
    return std::make_shared<chain_state>(
        std::move(*data_result),
        configured_flags_,
        checkpoints_,
        network_,
        anchor,
        settings_.asert_half_life,
        settings_.abla_config,
        cantor_t(settings_.cantor_activation_time),
        peano_t(settings_.peano_activation_time));
#else
    return std::make_shared<chain_state>(
        std::move(*data_result),
        configured_flags_,
        checkpoints_,
        network_);
#endif
}

std::expected<chain_state::data, code> validate_header::build_chain_state_data(
    size_t height,
    domain::chain::header const& header,
    hash_digest const& hash,
    header_index::index_t parent_idx,
    header_index const& index) const {

    if (height == 0) {
        spdlog::warn("[validate_header] build_chain_state_data: height 0 is not valid");
        return std::unexpected(error::operation_failed);
    }

    // Get the map that defines what data we need to collect
    auto const map = chain_state::get_map(height, checkpoints_, configured_flags_, network_);

    if (height == 32256) {
        spdlog::warn("[validate_header] DEBUG height 32256: map.bits.count={}, map.bits.high={}, "
            "map.timestamp.count={}, map.timestamp_retarget={}, configured_flags_={:#x}, "
            "parent_idx={}, parent_height={}",
            map.bits.count, map.bits.high,
            map.timestamp.count, map.timestamp_retarget, configured_flags_,
            parent_idx, index.get_height(parent_idx));
    }

    // Collect historical data from header_index (single traversal)
    auto result = collect_historical_data(map, parent_idx, index);
    if (!result) {
        return std::unexpected(result.error());
    }

    auto& data = *result;

    // Set metadata
    data.height = height;
    data.hash = hash;

    // Set self values from the header being validated
    data.bits.self = header.bits();
    data.version.self = header.version();
    data.timestamp.self = header.timestamp();

    // Handle collision hash (for duplicate tx hash detection)
    if (map.allow_collisions_height != chain_state::map::unrequested) {
        auto const collision_idx = index.get_ancestor(parent_idx, int32_t(map.allow_collisions_height));
        data.allow_collisions_hash = (collision_idx != header_index::null_index)
            ? index.get_hash(collision_idx)
            : null_hash;
    } else {
        data.allow_collisions_hash = null_hash;
    }

#if ! defined(KTH_CURRENCY_BCH)
    // BIP9 bit0/bit1 hashes
    if (map.bip9_bit0_height != chain_state::map::unrequested) {
        auto const bip9_idx = index.get_ancestor(parent_idx, int32_t(map.bip9_bit0_height));
        data.bip9_bit0_hash = (bip9_idx != header_index::null_index)
            ? index.get_hash(bip9_idx)
            : null_hash;
    } else {
        data.bip9_bit0_hash = null_hash;
    }

    if (map.bip9_bit1_height != chain_state::map::unrequested) {
        auto const bip9_idx = index.get_ancestor(parent_idx, int32_t(map.bip9_bit1_height));
        data.bip9_bit1_hash = (bip9_idx != header_index::null_index)
            ? index.get_hash(bip9_idx)
            : null_hash;
    } else {
        data.bip9_bit1_hash = null_hash;
    }
#endif

#if defined(KTH_CURRENCY_BCH)
    // ABLA state - the header index has none. A PLACEHOLDER at the initial
    // values: header validation reads nothing from it, and a caller that needs
    // the limit passes the state of the block to chain_state_at (abla_pipeline.hpp).
    data.abla_state = domain::chain::abla::state(settings_.abla_config, static_max_block_size(network_));

    // CHIP-2025-03: where this branch reached the activation time. Read from
    // the ancestors of THIS block, so two branches that diverge before the
    // activation each get their own H_a.
    if (chain_state::is_faster_blocks_activated(chain_state::median_time_past(data), cantor_t(settings_.cantor_activation_time))) {
        auto const found = domain::chain::find_faster_blocks_activation_height(
            height - 1, settings_.cantor_activation_time,
            [&](size_t h) -> std::optional<uint32_t> {
                auto const idx = index.get_ancestor(parent_idx, int32_t(h));
                if (idx == header_index::null_index) {
                    return std::nullopt;
                }
                return index.get_timestamp(idx);
            });
        if ( ! found) {
            spdlog::warn("[validate_header] build_chain_state_data: could not locate the faster-blocks "
                "activation height below {}", height);
            return std::unexpected(error::operation_failed);
        }
        data.faster_blocks_activation_height = *found;
    }
#endif

    return data;
}

code validate_header::accept_full(domain::chain::header const& header,
                                  hash_digest const& hash,
                                  size_t height,
                                  header_index::index_t parent_idx,
                                  header_index const& index,
                                  bool enforce_ftl,
                                  std::optional<int64_t> now) const {
    // Basic chain continuity check
    if (parent_idx != header_index::null_index) {
        auto const parent_hash = index.get_hash(parent_idx);
        if (header.previous_block_hash() != parent_hash) {
            spdlog::warn("[validate_header] Missing parent at height {}: header.prev_hash={}, expected parent_hash={}, parent_idx={}",
                height, encode_hash(header.previous_block_hash()), encode_hash(parent_hash), parent_idx);
            return error::store_block_missing_parent;
        }
    } else if (height != 0) {
        // Non-genesis block without parent
        spdlog::warn("[validate_header] Missing parent at height {}: no parent_idx but height != 0", height);
        return error::store_block_missing_parent;
    }

    // Build the chain_state for this height. Reuse chain_state_at instead of
    // duplicating build_chain_state_data + the (BCH-parameter-heavy) construction,
    // so a new consensus parameter only has to be wired in one place.
    auto state_result = chain_state_at(header, hash, height, parent_idx, index);
    if ( ! state_result) {
        spdlog::error("[validate_header] accept_full: failed to build chain_state for height {}", height);
        return state_result.error();
    }
    chain_state const& state = **state_result;

    // Now perform the full header validation using chain_state
    // This is equivalent to header_basis::accept()

    // 1. Difficulty check
    if (state.work_required() == 0 || header.bits() != state.work_required()) {
        spdlog::debug("[validate_header] accept_full: incorrect PoW at height {}: "
            "header bits={:#x}, required={:#x}",
            height, header.bits(), state.work_required());
        return error::incorrect_proof_of_work;
    }

    // 2. Checkpoint conflict check
    if (state.is_checkpoint_conflict(hash)) {
        return error::checkpoints_failed;
    }

    // 3. Checkpoint anchors grant skipping only in optimized mode.
    if (!settings_.full_validation && state.is_under_checkpoint()) {
        return error::success;
    }

    // 4. Version check
    if (header.version() < state.minimum_version()) {
        spdlog::debug("[validate_header] accept_full: old version at height {}: "
            "header version={}, minimum={}",
            height, header.version(), state.minimum_version());
        return error::old_version_block;
    }

    // 5. Median time past check
    if (header.timestamp() <= state.median_time_past()) {
        spdlog::debug("[validate_header] accept_full: timestamp too early at height {}: "
            "header timestamp={}, MTP={}",
            height, header.timestamp(), state.median_time_past());
        return error::timestamp_too_early;
    }

#if defined(KTH_CURRENCY_BCH)
    // 6. Future time limit (CHIP-2025-03 v1.3.0): post-activation tightens the
    // upper bound to now + 720 with transition floor min(now + 7200, mtp_prev + 1)
    // when mtp_prev > now + 720, using the node's own local clock. Stored headers
    // reloaded at startup pass enforce_ftl = false to retain the 2-hour check.
    if (enforce_ftl) {
        auto const local_now = now.value_or(static_cast<int64_t>(zulu_time()));
        auto const max_time = domain::chain::max_block_time(
            state.is_faster_blocks_active(),
            static_cast<int64_t>(state.median_time_past()),
            local_now);
        if (static_cast<int64_t>(header.timestamp()) > max_time) {
            spdlog::debug("[validate_header] accept_full: futuristic timestamp at height {}: "
                "header timestamp={}, max_time={} (MTP={}, now={})",
                height, header.timestamp(), max_time, state.median_time_past(), local_now);
            return error::futuristic_timestamp;
        }
    }
#else
    (void)enforce_ftl;
    (void)now;
#endif

    return error::success;
}

// =============================================================================
// Static validation functions (pure, no side effects)
// =============================================================================

code validate_header::accept_header(
    domain::chain::header const& header,
    hash_digest const& hash,
    domain::chain::chain_state const& state,
    bool enforce_ftl,
    std::optional<int64_t> now) {

    // 1. Difficulty check
    if (state.work_required() == 0 || header.bits() != state.work_required()) {
        return error::incorrect_proof_of_work;
    }

    // 2. Checkpoint conflict check
    if (state.is_checkpoint_conflict(hash)) {
        return error::checkpoints_failed;
    }

    // 3. Under checkpoint - skip remaining checks
    if (state.is_under_checkpoint()) {
        return error::success;
    }

    // 4. Version check
    if (header.version() < state.minimum_version()) {
        return error::old_version_block;
    }

    // 5. Median time past check
    if (header.timestamp() <= state.median_time_past()) {
        return error::timestamp_too_early;
    }

#if defined(KTH_CURRENCY_BCH)
    // 6. Future time limit (CHIP-2025-03 v1.3.0).
    if (enforce_ftl) {
        auto const local_now = now.value_or(static_cast<int64_t>(zulu_time()));
        auto const max_time = domain::chain::max_block_time(
            state.is_faster_blocks_active(),
            static_cast<int64_t>(state.median_time_past()),
            local_now);
        if (static_cast<int64_t>(header.timestamp()) > max_time) {
            return error::futuristic_timestamp;
        }
    }
#else
    (void)enforce_ftl;
    (void)now;
#endif

    return error::success;
}

} // namespace kth::blockchain
