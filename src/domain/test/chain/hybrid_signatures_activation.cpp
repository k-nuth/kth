// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <kth/domain/chain/block.hpp>
#include <kth/domain/chain/chain_state.hpp>
#include <kth/domain/constants/bch.hpp>
#include <kth/domain/machine/script_flags.hpp>

using namespace kth;
using namespace kd;

namespace {

using domain::machine::script_flags;

// A date no network uses, so the tests do not read as a schedule.
constexpr uint32_t activation = 1'900'000'000;

// `chain_state::activation` is protected; the test reaches it through a
// pass-through subclass instead of widening the production API.
struct chain_state_test_access : chain::chain_state {
    using chain::chain_state::activation;
};

// The data of a block whose eleven ancestors all carry `time`, so its median
// time past is `time`.
chain::chain_state::data data_with_mtp(uint32_t time) {
    chain::chain_state::data values{};
    values.height = 1'000'000;
    values.hash = null_hash;
    values.allow_collisions_hash = null_hash;
    values.bits.self = 0x1d00ffff;
    values.version.self = 4;
    values.timestamp.self = time;
    values.timestamp.retarget = time;
    values.bits.ordered.assign(11, 0x1d00ffff);
    values.version.ordered.assign(11, 4);
    values.timestamp.ordered.assign(11, time);
    return values;
}

bool takes_compound_keys(domain::script_flags_t flags) {
    return chain::script::is_enabled(flags, script_flags::bch_hybrid_signatures);
}

domain::script_flags_t flags_at(uint32_t mtp, hybrid_signatures_t date) {
    return chain_state_test_access::activation(data_with_mtp(mtp), domain::to_flags(domain::machine::upgrade::bch_leibniz),
        domain::config::network::mainnet, bch_cantor_activation_time, date).flags;
}

chain::chain_state state_at(uint32_t mtp, hybrid_signatures_t date) {
    static chain::chain_state::checkpoints const none{};
    auto values = data_with_mtp(mtp);
    auto const cfg = chain::abla::default_config(32'000'000, false);
    values.abla_state = chain::abla::state(cfg, 0);
    return chain::chain_state(std::move(values), std::to_underlying(script_flags::retarget), none,
        domain::config::network::mainnet,
        {mainnet_asert_anchor_block_height, mainnet_asert_anchor_block_ancestor_time, mainnet_asert_anchor_block_bits},
        2u * 24 * 60 * 60, cfg, cantor_t{UINT64_MAX}, date);
}

} // namespace

TEST_CASE("compound keys start at the block whose median time past reaches the date", "[hybrid signatures][activation]") {
    CHECK_FALSE(takes_compound_keys(flags_at(activation - 1, hybrid_signatures_t{activation})));
    CHECK(takes_compound_keys(flags_at(activation, hybrid_signatures_t{activation})));
    CHECK(takes_compound_keys(flags_at(activation + 1, hybrid_signatures_t{activation})));
}

TEST_CASE("compound keys have no date unless one is given", "[hybrid signatures][activation]") {
    auto const latest = std::numeric_limits<uint32_t>::max();

    SECTION("a state built without one never takes them") {
        static chain::chain_state::checkpoints const none{};
        auto values = data_with_mtp(latest);
        auto const cfg = chain::abla::default_config(32'000'000, false);
        values.abla_state = chain::abla::state(cfg, 0);
        chain::chain_state const state(std::move(values), std::to_underlying(script_flags::retarget), none,
            domain::config::network::mainnet,
            {mainnet_asert_anchor_block_height, mainnet_asert_anchor_block_ancestor_time, mainnet_asert_anchor_block_bits},
            2u * 24 * 60 * 60, cfg, cantor_t{UINT64_MAX});
        CHECK_FALSE(state.is_hybrid_signatures_enabled());
        CHECK(state.hybrid_signatures_activation_time() == bch_hybrid_signatures_never);
    }
    SECTION("the date that means never is not reached by the latest median time past") {
        CHECK_FALSE(takes_compound_keys(flags_at(latest, bch_hybrid_signatures_never)));
    }
}

TEST_CASE("compound keys are apart from the upgrade of May 2027", "[hybrid signatures][activation]") {
    auto const cantor = uint32_t(std::to_underlying(bch_cantor_activation_time));

    // The upgrade active and no date for the compound keys.
    auto const upgraded = flags_at(cantor, bch_hybrid_signatures_never);
    CHECK(chain::script::is_enabled(upgraded, script_flags::bch_2027_may));
    CHECK_FALSE(takes_compound_keys(upgraded));

    // The compound keys active before the upgrade.
    auto const early = flags_at(cantor - 1, hybrid_signatures_t{cantor - 1});
    CHECK_FALSE(chain::script::is_enabled(early, script_flags::bch_2027_may));
    CHECK(takes_compound_keys(early));
}

TEST_CASE("a chain state tells whether its block takes compound keys", "[hybrid signatures][activation]") {
    CHECK_FALSE(state_at(activation - 1, hybrid_signatures_t{activation}).is_hybrid_signatures_enabled());

    auto const state = state_at(activation, hybrid_signatures_t{activation});
    CHECK(state.is_hybrid_signatures_enabled());
    CHECK(takes_compound_keys(state.enabled_flags()));
    CHECK(state.hybrid_signatures_activation_time() == hybrid_signatures_t{activation});
}

TEST_CASE("the state of the next block keeps the date", "[hybrid signatures][activation]") {
    auto const parent = state_at(activation, hybrid_signatures_t{activation});

    chain::block const block(chain::header{4, null_hash, null_hash, activation, 0x1d00ffff, 0}, {});
    auto const next = chain::chain_state::from_pool_ptr(parent, block);

    REQUIRE(next);
    CHECK(next->hybrid_signatures_activation_time() == hybrid_signatures_t{activation});
    CHECK(next->is_hybrid_signatures_enabled());
}
