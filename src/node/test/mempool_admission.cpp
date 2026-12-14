// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <expected>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/use_future.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/bind_cancellation_slot.hpp>
#include <asio/cancellation_signal.hpp>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>
#include <kth/blockchain/populate/populate_base.hpp>

#include <kth/blockchain/pools/mempool.hpp>
#if defined(KTH_SIGVERIFY_TURBO_BATCH) && ! defined(__EMSCRIPTEN__)
#include <secp256k1_turbo/batch_verify.hpp>
#include <secp256k1_turbo/deferred.hpp>
#endif

#include "sync_harness.hpp"
#include "child_process_harness.hpp"
#include "tx_relay_harness.hpp"
#include <kth/blockchain/pools/mempool_limit.hpp>
#include <kth/node/detail/tx_relay.hpp>
#include <kth/node/handlers/chain_data.hpp>
#include <kth/node/detail/tx_announcements.hpp>
#include <kth/node/p2p_node.hpp>
#include <kth/domain/message/inventory.hpp>
#include <kth/domain/message/version.hpp>
#include <kth/domain/message/get_data.hpp>
#include <kth/domain/message/not_found.hpp>
#include <kth/domain/wallet/coin_selection.hpp>
#include <kth/domain/wallet/payment_address.hpp>
#if defined(KTH_CURRENCY_BCH)
#include "../../blockchain/test/transaction_size_fixture.hpp"
#include <kth/blockchain/validate/batch_validate.hpp>
#endif

using namespace kth;
using namespace kth::test;

// =============================================================================
// Validating a transaction, and admitting one
// =============================================================================
//
// These are two operations, and the difference between them used to be a flag:
// `organize` (now `submit_transaction`) read `transaction_validation::simulate`
// and returned early before the mempool, so the caller that wanted validation
// alone set the flag on a store entry and called the admitting path anyway.
// What a call did was decided somewhere other than the call.
//
// `transaction_validate` is the explicit path and always was. What is pinned
// here is that the two do different things through their own names — nothing
// else says so once the flag is gone.

namespace {

// Run one of the chain's coroutines where the node runs them: on the chain's own
// priority pool, which its threads are already servicing.
//
// The wait is unbounded on purpose. These coroutines hold the chain and the
// transaction by reference and cannot be cancelled, so a deadline here could
// only abandon one — and an abandoned coroutine would still be running when the
// fixture tears the chain down underneath it. A test that hangs is diagnosable;
// one that returns while its work continues into freed memory is not. Bounding
// how long a test may run is the harness's job, and CI's.
template <typename Make>
code run_on_chain(blockchain::block_chain& chain, Make make) {
    auto future = ::asio::co_spawn(chain.executor(),
        [make = std::move(make)]() -> ::asio::awaitable<code> {
            co_return co_await make();
        },
        ::asio::use_future);

    return future.get();
}

// A chain of `trunk_len` blocks built through the node's own connect path, so
// the UTXO set a transaction is validated against was written the way the node
// writes it.
struct admission_chain {
    test::chain_fixture fixture;
    std::vector<domain::chain::block> trunk;

    explicit admission_chain(char const* tag, uint32_t trunk_len, bool require_standard = true, size_t policy_size = 1'000'000,
                             std::function<void(blockchain::settings&)> const& configure = {})
        : fixture(tag)
    {
        REQUIRE(fixture.created());
        fixture.settings().accept_non_standard_transactions = ! require_standard;
#if defined(KTH_CURRENCY_BCH)
        fixture.settings().standardness.maximum_transaction_size = policy_size;
#endif
        if (configure) {
            configure(fixture.settings());
        }
        REQUIRE(fixture.start());

        auto const genesis = domain::chain::block::genesis_regtest();
        auto const base_time = uint32_t(zulu_time()) - (trunk_len + 30) * block_spacing;

        auto prev = genesis.hash();
        for (uint32_t h = 1; h <= trunk_len; ++h) {
            trunk.push_back(test::mine_block(prev, h, base_time + h * block_spacing, 0, {}, 0));
            prev = trunk.back().hash();
        }

        auto const added = fixture.organizer().add_headers(headers_of(trunk));
        REQUIRE(added.headers_added == trunk_len);
        persist_headers(fixture, trunk, 1);
        connect_bodies(fixture, trunk, 1);

        // No restart. The connect path publishes the chain state at the close of
        // every batch (#605), so the state a transaction is validated against is
        // the one this chain just reached — which is what a running node needs,
        // since a node cannot restart itself to stay correct.
        auto const view = fixture.chain().chain_view();
        REQUIRE(view);
        REQUIRE(view->state->height() == trunk_len + 1u);
        REQUIRE(view->tip_hash == trunk.back().hash());
    }

    blockchain::block_chain& chain() { return fixture.chain(); }

    // A signed spend of the coinbase of block 1, which has matured by the tip of
    // a hundred-block trunk.
    [[nodiscard]]
    domain::chain::transaction matured_spend(uint64_t fee) {
        auto const& coinbase = trunk.front().transactions().front();
        return test::spend_p2pkh(coinbase, 0, coinbase.outputs()[0].value() - fee,
                                 chain().chain_settings().enabled_flags());
    }
#if defined(KTH_CURRENCY_BCH)
    domain::chain::transaction p2sh_funding() {
        using namespace domain::chain;
        using domain::machine::operation;
        using domain::machine::opcode;
        // Re-sign after replacing the funding output.
        auto const redeem = data_chunk{0x51};
        auto const locking = script(script::to_pay_script_hash_pattern(bitcoin_short_hash(redeem)));
        auto const& cb = trunk.front().transactions().front();
        input::list ins{input{output_point{cb.hash(), 0}, script{}, 0xffffffff}};
        output::list outs{output{cb.outputs()[0].value() - 1000, locking, std::nullopt}};
        transaction unsigned_tx{1, 0, std::move(ins), std::move(outs)};
        unsigned_tx.inputs()[0].previous_output().validation.cache = cb.outputs()[0];
        auto sig = script::create_endorsement(miner_secret(), miner_script(), unsigned_tx, 0,
            uint8_t(infrastructure::machine::sighash_algorithm::forkid_all),
            chain().chain_settings().enabled_flags(), cb.outputs()[0].value());
        REQUIRE(sig);
        input::list signed_ins{input{output_point{cb.hash(), 0},
            script(script::to_pay_public_key_hash_pattern_unlocking(*sig, miner_public())), 0xffffffff}};
        return transaction{1, 0, std::move(signed_ins), output::list(unsigned_tx.outputs())};
    }
#endif
};

constexpr uint32_t trunk_len = 100;
constexpr uint64_t fee = 1000;

} // namespace

TEST_CASE("validating a transaction does not admit it to the mempool", "[mempool][admission]") {
    admission_chain built("validate_only", trunk_len);
    auto& chain = built.chain();

    auto const tx = std::make_shared<domain::message::transaction>(built.matured_spend(fee));
    REQUIRE(chain.mempool_ref().size() == 0);

    auto const ec = run_on_chain(chain, [&chain, tx] { return chain.transaction_validate(tx); });

    // Validation ran and the transaction passed it — otherwise the pool being
    // empty below would prove nothing, since a rejected transaction is not
    // admitted either.
    CHECK(ec == error::success);
    CHECK(chain.mempool_ref().size() == 0);
    CHECK_FALSE(chain.mempool_ref().contains(tx->hash()));
}

TEST_CASE("submitting a valid transaction admits it to the mempool", "[mempool][admission]") {
    admission_chain built("organize_admits", trunk_len);
    auto& chain = built.chain();

    auto const tx = std::make_shared<domain::message::transaction>(built.matured_spend(fee));
    REQUIRE(chain.mempool_ref().size() == 0);

    auto const ec = run_on_chain(chain, [&chain, tx] { return chain.submit_transaction(tx); });

    CHECK(ec == error::success);
    CHECK(chain.mempool_ref().size() == 1);
    CHECK(chain.mempool_ref().contains(tx->hash()));
}

// The relay's whole path against a real chain: a peer announces a transaction,
// the relay asks that peer for it, and what the peer sends goes through
// submit_transaction() into the mempool, as one sendrawtransaction would.
TEST_CASE("a transaction a peer announces is asked for and reaches the mempool",
          "[mempool][admission][tx_relay]") {
    using namespace kth::node::detail;
    admission_chain built("tx_relay_admission", trunk_len);
    auto& chain = built.chain();
    auto const tx = std::make_shared<domain::message::transaction const>(built.matured_spend(fee));

    ::asio::io_context ioc;
    auto const config = relay_settings();
    tx_relay_channels channels;
    tx_admission_channel admission{tx_admission_capacity};
    auto peer = connect(ioc, config, 1);

    // The chain is current, but the clock half of synchronized() reads this
    // regtest trunk as stale; the gate itself is controlled in tx_relay.cpp.
    tx_relay_view view{
        .synchronized = [] { return true; },
        .in_mempool = [&chain](hash_digest const& txid) { return chain.mempool_ref().contains(txid); },
        .tip = [&chain] { return chain.chain_view()->tip_hash; },
    };
    auto owner = ::asio::co_spawn(ioc, tx_relay_task(channels, std::move(view), admission,
        [&ioc](::asio::awaitable<void> task) { ::asio::co_spawn(ioc, std::move(task), ::asio::detached); }),
        ::asio::use_future);
    auto admitter = ::asio::co_spawn(ioc, tx_admission_task(admission,
        [&chain](domain::message::transaction::const_ptr pooled) {
            return ::asio::co_spawn(chain.executor(), chain.submit_transaction(std::move(pooled)), ::asio::use_awaitable);
        }, channels), ::asio::use_future);

    REQUIRE(channels.submit(tx_announced{peer.session, {tx->hash()}}));
    CHECK(contains(read_requests(ioc, peer, 2s), tx->hash()));

    REQUIRE(channels.submit(tx_received{1, tx}));
    auto const deadline = std::chrono::steady_clock::now() + 10s;
    while ( ! chain.mempool_ref().contains(tx->hash()) && std::chrono::steady_clock::now() < deadline) {
        ioc.restart();
        ioc.run_for(5ms);
    }
    CHECK(chain.mempool_ref().contains(tx->hash()));

    // Shutdown: closing the channel ends the owner, and the owner the admission.
    channels.close();
    while ((owner.wait_for(0s) != std::future_status::ready
            || admitter.wait_for(0s) != std::future_status::ready)
           && std::chrono::steady_clock::now() < deadline + 10s) {
        ioc.restart();
        ioc.run_for(5ms);
    }
    CHECK(owner.wait_for(0s) == std::future_status::ready);
    CHECK(admitter.wait_for(0s) == std::future_status::ready);
}

// Expiry counts from when the node first saw a transaction, as BCHN's does, so
// a restart must not reset it: mempool.dat records that time, and the reload
// used to admit every transaction as seen at the restart.
TEST_CASE("a reloaded transaction keeps its age and expires with its descendants",
          "[mempool][admission][expiry]") {
    admission_chain built("mempool_expiry", trunk_len);
    auto& chain = built.chain();
    auto const parent = built.matured_spend(fee);
    auto const child = test::spend_p2pkh(parent, 0, parent.outputs()[0].value() - fee,
        chain.chain_settings().enabled_flags());

    auto const now = uint64_t(zulu_time());
    auto const expiry = uint64_t(chain.chain_settings().mempool_expiry_hours) * 3600;
    REQUIRE(expiry > 0);
    auto const parent_seen = now - expiry - 3600;
    auto const child_seen = now - 60;
    std::vector<database::mempool_stored_tx> stored{
        {std::make_shared<domain::message::transaction>(parent), parent_seen},
        {std::make_shared<domain::message::transaction>(child), child_seen}};
    REQUIRE(database::store_mempool(built.fixture.dir() / "mempool.dat", std::move(stored)));
    auto const reloaded = ::asio::co_spawn(chain.executor(), chain.load_mempool_from_disk(),
        ::asio::use_future).get();
    REQUIRE(reloaded == 2);

    auto const parent_entry = chain.mempool_ref().entry(parent.hash());
    auto const child_entry = chain.mempool_ref().entry(child.hash());
    REQUIRE(parent_entry);
    REQUIRE(child_entry);
    CHECK(parent_entry->time_seen == parent_seen);
    CHECK(child_entry->time_seen == child_seen);

    auto const expire = [&](uint64_t seen_before) {
        return ::asio::co_spawn(chain.executor(), chain.mempool_expire(seen_before),
            ::asio::use_future).get();
    };

    // Nothing first seen within the period goes.
    CHECK(expire(parent_seen) == 0);
    CHECK(chain.mempool_ref().size() == 2);

    // The parent is past it; its child, seen a minute ago, goes with it.
    CHECK(expire(now - expiry) == 2);
    CHECK_FALSE(chain.mempool_ref().contains(parent.hash()));
    CHECK_FALSE(chain.mempool_ref().contains(child.hash()));
}

// What expiry removes, descendants included, no longer counts against the
// mempool's limit: otherwise an expired pool would still read as full.
TEST_CASE("expired transactions and their descendants leave the limit's usage",
          "[mempool][admission][expiry][limit]") {
    admission_chain built("mempool_expiry_usage", trunk_len);
    auto& chain = built.chain();
    auto const parent = built.matured_spend(fee);
    auto const child = test::spend_p2pkh(parent, 0, parent.outputs()[0].value() - fee,
        chain.chain_settings().enabled_flags());

    auto const now = uint64_t(zulu_time());
    std::vector<database::mempool_stored_tx> stored{
        {std::make_shared<domain::message::transaction>(parent), now - 7200},
        {std::make_shared<domain::message::transaction>(child), now - 60}};
    REQUIRE(database::store_mempool(built.fixture.dir() / "mempool.dat", std::move(stored)));
    REQUIRE(::asio::co_spawn(chain.executor(), chain.load_mempool_from_disk(),
        ::asio::use_future).get() == 2);
    REQUIRE(chain.mempool_usage() > 0);

    // Only the parent is old enough; the child goes as its descendant.
    REQUIRE(::asio::co_spawn(chain.executor(), chain.mempool_expire(now - 3600),
        ::asio::use_future).get() == 2);
    REQUIRE(chain.mempool_ref().size() == 0);
    CHECK(chain.mempool_usage() == 0);
}

namespace {

// A chain whose mempool holds one transaction first seen `age` seconds ago.
struct aged_pool {
    admission_chain built;
    domain::chain::transaction tx;

    aged_pool(char const* tag, uint64_t age)
        : built(tag, trunk_len)
        , tx(built.matured_spend(fee))
    {
        std::vector<database::mempool_stored_tx> stored{
            {std::make_shared<domain::message::transaction>(tx), uint64_t(zulu_time()) - age}};
        REQUIRE(database::store_mempool(built.fixture.dir() / "mempool.dat", std::move(stored)));
        REQUIRE(::asio::co_spawn(built.chain().executor(), built.chain().load_mempool_from_disk(),
            ::asio::use_future).get() == 1);
    }

    bool pooled() { return built.chain().mempool_ref().contains(tx.hash()); }
};

// The sweep on an executor of its own, as the orchestrator runs it beside the
// chain's.
struct sweep_runner {
    ::asio::io_context context;
    std::future<void> done;
    std::thread thread;

    sweep_runner(blockchain::block_chain& chain, std::chrono::seconds expiry,
                 std::chrono::steady_clock::duration period, std::stop_token stop)
        : done(::asio::co_spawn(context, chain.run_mempool_expiry(expiry, period, stop),
              ::asio::use_future))
        , thread([this] { context.run(); }) {}

    ~sweep_runner() {
        context.stop();
        thread.join();
    }

    bool ended_within(std::chrono::milliseconds limit) {
        return done.wait_for(limit) == std::future_status::ready;
    }
};

} // namespace

// The sweep the node runs: its own timer, not a caller, removes what aged out,
// and a stop wakes it from its wait.
TEST_CASE("the expiry sweep removes what aged out on its timer and ends when stopped",
          "[mempool][admission][expiry]") {
    aged_pool pool("expiry_sweep", 7200);
    REQUIRE(pool.pooled());

    std::stop_source stop;
    sweep_runner sweep(pool.built.chain(), std::chrono::hours(1), std::chrono::milliseconds(20),
        stop.get_token());
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (pool.pooled() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK_FALSE(pool.pooled());
    CHECK_FALSE(sweep.ended_within(std::chrono::milliseconds(0)));

    stop.request_stop();
    CHECK(sweep.ended_within(std::chrono::seconds(5)));
}

TEST_CASE("the expiry sweep keeps what is younger than the expiry",
          "[mempool][admission][expiry]") {
    aged_pool pool("expiry_sweep_young", 60);
    std::stop_source stop;
    {
        sweep_runner sweep(pool.built.chain(), std::chrono::hours(1), std::chrono::milliseconds(5),
            stop.get_token());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stop.request_stop();
        REQUIRE(sweep.ended_within(std::chrono::seconds(5)));
    }
    CHECK(pool.pooled());
}

// A stop that arrives first: the sweep neither waits a period nor expires.
TEST_CASE("the expiry sweep stopped before it begins expires nothing",
          "[mempool][admission][expiry]") {
    aged_pool pool("expiry_sweep_stopped", 7200);
    std::stop_source stop;
    stop.request_stop();
    {
        sweep_runner sweep(pool.built.chain(), std::chrono::hours(1), std::chrono::milliseconds(0),
            stop.get_token());
        REQUIRE(sweep.ended_within(std::chrono::seconds(5)));
    }
    CHECK(pool.pooled());
}

// A stop during a long wait wakes it: shutdown does not wait out the period.
TEST_CASE("a stop wakes the expiry sweep from its wait", "[mempool][admission][expiry]") {
    aged_pool pool("expiry_sweep_wake", 7200);
    std::stop_source stop;
    {
        sweep_runner sweep(pool.built.chain(), std::chrono::hours(1), std::chrono::hours(1),
            stop.get_token());
        CHECK_FALSE(sweep.ended_within(std::chrono::milliseconds(50)));
        stop.request_stop();
        REQUIRE(sweep.ended_within(std::chrono::seconds(5)));
    }
    CHECK(pool.pooled());
}

namespace {

// test_accept on the chain's own pool, as run_on_chain runs the others.
std::expected<size_t, code> test_accept_on_chain(blockchain::block_chain& chain,
                                                 transaction_const_ptr tx) {
    return ::asio::co_spawn(chain.executor(),
        [&chain, tx]() -> ::asio::awaitable<std::expected<size_t, code>> {
            co_return co_await chain.test_accept(tx);
        },
        ::asio::use_future).get();
}

} // namespace

TEST_CASE("testing acceptance neither admits nor announces", "[mempool][admission]") {
    admission_chain built("test_accept_only", trunk_len);
    auto& chain = built.chain();
    auto const channel = chain.subscribe_transaction();
    REQUIRE(channel);

    auto const tx = std::make_shared<domain::message::transaction>(built.matured_spend(fee));
    auto const tested = test_accept_on_chain(chain, tx);

    // It passed, so the empty pool below shows it was not admitted rather
    // than refused. A P2PKH spend counts its signature check.
    REQUIRE(tested.has_value());
    CHECK(*tested >= 1u);
    CHECK(chain.mempool_ref().size() == 0);
    bool published = false;
    while (channel->try_receive([&](std::error_code, transaction_const_ptr) { published = true; })) {}
    CHECK_FALSE(published);

    // Nothing left behind trips admission: the same transaction is admitted.
    CHECK(run_on_chain(chain, [&chain, tx] { return chain.submit_transaction(tx); }) == error::success);
    CHECK(chain.mempool_ref().contains(tx->hash()));
    chain.unsubscribe_transaction(channel);
}

TEST_CASE("testing acceptance applies the pool's first-seen rule", "[mempool][admission]") {
    admission_chain built("test_accept_first_seen", trunk_len);
    auto& chain = built.chain();

    auto const pooled = std::make_shared<domain::message::transaction>(built.matured_spend(fee));
    REQUIRE(run_on_chain(chain, [&chain, pooled] { return chain.submit_transaction(pooled); }) == error::success);

    // The pooled transaction itself.
    auto const again = test_accept_on_chain(chain, pooled);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error() == error::duplicate_transaction);

    // Another spend of the same coin. Valid on its own; the pooled spend came
    // first, so admission refuses it, and testing says so before admission does.
    auto const rival = std::make_shared<domain::message::transaction>(built.matured_spend(2 * fee));
    REQUIRE(rival->hash() != pooled->hash());
    auto const conflict = test_accept_on_chain(chain, rival);
    REQUIRE_FALSE(conflict.has_value());
    CHECK(conflict.error() == error::double_spend_mempool);
    CHECK(run_on_chain(chain, [&chain, rival] { return chain.submit_transaction(rival); }) == error::double_spend_mempool);

    // A spend of an output nothing holds.
    hash_digest unknown{};
    unknown[0] = 0x01;
    domain::chain::input::list ins;
    ins.emplace_back(domain::chain::output_point{unknown, 0}, domain::chain::script{}, 0xffffffffu);
    domain::chain::output::list outs;
    outs.emplace_back(1000u, test::miner_script(), domain::chain::token_data_opt{});
    outs.emplace_back(1000u, test::miner_script(), domain::chain::token_data_opt{});
    auto const orphan = std::make_shared<domain::message::transaction>(
        domain::chain::transaction{2u, 0u, std::move(ins), std::move(outs)});
    auto const missing = test_accept_on_chain(chain, orphan);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error() == error::missing_previous_output);

    CHECK(chain.mempool_ref().size() == 1);
}

// After a full pool evicted, admission asks the evicted rate plus BCHN's
// increment, per virtual byte, until blocks let it decay (BCHN "mempool min
// fee not met").
// The fee filter watch is woken when the minimum may have moved, and only
// then: an eviction raises it, and a block connected while it is above zero
// changes how it decays. A block with no minimum to decay rings nothing, so
// initial sync rings nothing for each of its blocks.
TEST_CASE("the mempool's fee events ring when its minimum may have moved, and only then",
          "[mempool][admission][limit][fee_filter]") {
    admission_chain built("mempool_fee_events", trunk_len);
    auto& chain = built.chain();
    auto& events = chain.mempool_fee_events();
    auto const rung = [&] {
        std::error_code ec;
        return bool(events.try_receive(ec));
    };

    chain.mempool_remove_for_block(built.trunk.back());
    CHECK_FALSE(rung());

    auto const pooled = std::make_shared<domain::message::transaction>(built.matured_spend(1000));
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(pooled); }) == error::success);
    CHECK_FALSE(rung());                         // admitted, nothing evicted

    REQUIRE(chain.mempool_trim(0) == 1);
    CHECK(rung());
    CHECK_FALSE(rung());

    auto const minimum = chain.mempool_minimum_fee_per_kb();
    REQUIRE(minimum > 0);
    CHECK(::asio::co_spawn(chain.executor(), chain.mempool_minimum_fee(), ::asio::use_future).get()
          == minimum);

    chain.mempool_remove_for_block(built.trunk.back());
    CHECK(rung());
}

TEST_CASE("after the mempool was full, admission asks its raised minimum fee",
          "[mempool][admission][limit]") {
    admission_chain built("mempool_minimum_fee", trunk_len);
    auto& chain = built.chain();
    using namespace domain::chain;

    // An admitted transaction, then evicted by a pool trimmed to nothing: the
    // minimum becomes its rate plus the increment.
    auto const pooled = std::make_shared<domain::message::transaction>(built.matured_spend(1000));
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(pooled); }) == error::success);
    auto const entry = chain.mempool_ref().entry(pooled->hash());
    REQUIRE(entry);
    auto const raised = blockchain::fee_per_kb(entry->fee, blockchain::virtual_size(entry->size, entry->sigchecks))
        + blockchain::mempool_full_fee_increment_per_kb;
    REQUIRE(chain.mempool_usage() > 0);
    REQUIRE(chain.mempool_trim(0) == 1);
    CHECK_FALSE(chain.mempool_ref().contains(pooled->hash()));
    CHECK(chain.mempool_usage() == 0);
    REQUIRE(chain.mempool_minimum_fee_per_kb() == raised);

    // Below it, refused: the evicted transaction cannot come straight back at
    // the price it was evicted at. Above it, a spend of the same coin enters.
    auto const cheap = std::make_shared<domain::message::transaction>(built.matured_spend(1000));
    REQUIRE(cheap->hash() == pooled->hash());
    REQUIRE(blockchain::fee_per_kb(1000, cheap->serialized_size(true)) < raised);
    CHECK(run_on_chain(chain, [&] { return chain.submit_transaction(cheap); }) == error::insufficient_fee);
    CHECK_FALSE(chain.mempool_ref().contains(cheap->hash()));

    auto const paying = std::make_shared<domain::message::transaction>(built.matured_spend(2000));
    REQUIRE(blockchain::fee_per_kb(2000, paying->serialized_size(true)) >= raised);
    CHECK(run_on_chain(chain, [&] { return chain.submit_transaction(paying); }) == error::success);
    CHECK(chain.mempool_ref().contains(paying->hash()));
}

// A pooled parent can leave the pool while its child is validated. Admission
// looks again when it records the child, and the test of it looks the same way.
TEST_CASE("testing acceptance refuses a transaction whose pooled parent has left", "[mempool][admission]") {
    admission_chain built("test_accept_parent_left", trunk_len);
    auto& chain = built.chain();
    auto const parent = built.matured_spend(fee);
    auto const child = std::make_shared<domain::message::transaction>(test::spend_p2pkh(
        parent, 0, parent.outputs()[0].value() - fee, chain.chain_settings().enabled_flags()));
    REQUIRE(run_on_chain(chain, [&] {
        return chain.submit_transaction(std::make_shared<domain::message::transaction>(parent));
    }) == error::success);

    // Validated while its parent is pooled: its prevout is marked as the
    // pool's, as it is when admission reaches the step that records it.
    auto const tested = test_accept_on_chain(chain, child);
    REQUIRE(tested.has_value());
    blockchain::mempool_entry const entry{child, child->fees(), uint32_t(child->serialized_size(true)),
        uint32_t(*tested), /*time_seen*/ 0};
    auto const commit = [&] {
        return ::asio::co_spawn(chain.executor(), chain.test_commit_validated_transaction(entry),
            ::asio::use_future).get();
    };
    CHECK(commit() == error::success);

    REQUIRE(chain.mempool_trim(0) == 1);
    CHECK(commit() == error::missing_previous_output);
    CHECK(chain.mempool_ref().size() == 0);
}

namespace {

// A signed spend of the first output of `prev_tx` into `count` equal outputs,
// paying `rate` satoshis per byte. The outputs are what gives it its weight in
// the pool: a few of these fill the smallest limit a node can be given.
transaction_const_ptr fan_out(domain::chain::transaction const& prev_tx, size_t count, uint64_t rate,
                              domain::script_flags_t flags) {
    auto const prev_value = prev_tx.outputs()[0].value();
    auto const build = [&](uint64_t fee_paid) {
        domain::chain::input::list inputs;
        inputs.emplace_back(domain::chain::output_point{prev_tx.hash(), 0}, domain::chain::script{}, 0xffffffffu);
        domain::chain::output::list outputs;
        outputs.reserve(count);
        auto const each = (prev_value - fee_paid) / count;
        for (size_t i = 0; i < count; ++i) {
            outputs.emplace_back(each, test::miner_script(), domain::chain::token_data_opt{});
        }
        domain::chain::transaction unsigned_tx(1, 0, std::move(inputs), std::move(outputs));
        unsigned_tx.inputs()[0].previous_output().validation.cache = prev_tx.outputs()[0];
        auto const sighash_type = uint8_t(infrastructure::machine::sighash_algorithm::forkid_all);
        auto const endorsement = domain::chain::script::create_endorsement(
            test::miner_secret(), test::miner_script(), unsigned_tx, 0, sighash_type, flags, prev_value);
        REQUIRE(endorsement);
        domain::chain::input::list signed_inputs;
        signed_inputs.emplace_back(domain::chain::output_point{prev_tx.hash(), 0},
            domain::chain::script(domain::chain::script::to_pay_public_key_hash_pattern_unlocking(
                *endorsement, test::miner_public())),
            0xffffffffu);
        auto signed_outputs = unsigned_tx.outputs();
        return domain::chain::transaction(1, 0, std::move(signed_inputs), std::move(signed_outputs));
    };
    // The fee does not change the size: every amount takes eight bytes.
    auto const size = build(0).serialized_size(true);
    return std::make_shared<domain::message::transaction>(build(rate * size));
}

// What the pool's limit counts for a transaction it has not seen yet.
uint64_t usage_of(transaction_const_ptr const& tx, uint64_t rate) {
    auto const size = tx->serialized_size(true);
    return blockchain::mempool_limit::entry_usage(
        blockchain::mempool_entry{tx, rate * size, uint32_t(size), 1, 0});
}

// Fills the pool with transactions that pay `rate` per byte until little room
// is left: whole fillers first, then one sized for what is left. How little
// depends on sizes that vary by a few bytes, so a test checks the room it
// needs. Spends the coinbases of blocks 0 to 6.
void fill_pool(admission_chain& built, uint64_t filler_rate) {
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const limit = chain.chain_settings().mempool_limit_bytes();
    auto const coinbase = [&](size_t block) -> domain::chain::transaction const& {
        return built.trunk[block].transactions().front();
    };
    auto const submit = [&](transaction_const_ptr const& tx) {
        return run_on_chain(chain, [&chain, tx] { return chain.submit_transaction(tx); });
    };

    size_t next = 0;
    auto const whole = fan_out(coinbase(next), 1500, filler_rate, flags);
    auto const whole_usage = usage_of(whole, filler_rate);
    REQUIRE(whole_usage < limit);
    REQUIRE(submit(whole) == error::success);
    ++next;
    while (chain.mempool_usage() + whole_usage <= limit) {
        REQUIRE(next < 7);
        REQUIRE(submit(fan_out(coinbase(next), 1500, filler_rate, flags)) == error::success);
        ++next;
    }
    REQUIRE(next < 7);
    auto const room = limit - chain.mempool_usage();
    // What a filler takes grows by the same amount with each output.
    auto const one = usage_of(fan_out(coinbase(next), 1, filler_rate, flags), filler_rate);
    auto const per_output = usage_of(fan_out(coinbase(next), 2, filler_rate, flags), filler_rate) - one;
    if (room >= one + per_output) {
        // The estimate first, then down to what fits.
        auto outputs = (room - one) / per_output;
        auto last = fan_out(coinbase(next), outputs, filler_rate, flags);
        while (usage_of(last, filler_rate) > room) {
            REQUIRE(outputs > 1);
            outputs -= 1 + (usage_of(last, filler_rate) - room) / per_output;
            last = fan_out(coinbase(next), outputs, filler_rate, flags);
        }
        REQUIRE(submit(last) == error::success);
    }
}

} // namespace

// A pool at its limit evicts the transaction that pays least per virtual byte,
// so admission refuses a newcomer that would be the one. Nothing has been
// evicted here, so the pool asks no minimum fee: what refuses the cheap
// newcomer is the pool being full, and the test of acceptance says so too.
TEST_CASE("testing acceptance refuses what a pool at its limit would evict", "[mempool][admission][limit]") {
    // Coinbases 1 to 10 have matured at the tip of this trunk.
    admission_chain built("test_accept_full_pool", trunk_len + 10, true, 1'000'000,
        [](blockchain::settings& settings) { settings.mempool_max_mb = 1; });
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const limit = chain.chain_settings().mempool_limit_bytes();
    REQUIRE(limit == 1'000'000u);
    auto const coinbase = [&](size_t block) -> domain::chain::transaction const& {
        return built.trunk[block].transactions().front();
    };
    auto const submit = [&](transaction_const_ptr const& tx) {
        return run_on_chain(chain, [&chain, tx] { return chain.submit_transaction(tx); });
    };
    constexpr uint64_t filler_rate = 3;

    // The newcomers, one output each.
    auto const cheap = fan_out(coinbase(8), 1, 2, flags);
    auto const paying = fan_out(coinbase(9), 1, 10, flags);
    // A signature is a byte longer or shorter from one to the next.
    auto const newcomer_usage = std::min(usage_of(cheap, 2), usage_of(paying, 10));

    fill_pool(built, filler_rate);
    auto const pooled = chain.mempool_ref().size();
    REQUIRE(chain.mempool_usage() <= limit);
    REQUIRE(chain.mempool_usage() + newcomer_usage > limit);
    // Nothing was evicted on the way: the pool asks no minimum fee.
    REQUIRE(chain.mempool_minimum_fee_per_kb() == 0);

    // The cheapest of a full pool: refused, as admission refuses it.
    auto const refused = test_accept_on_chain(chain, cheap);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == error::insufficient_fee);

    // One that pays more than what is pooled: a pooled one would leave instead.
    CHECK(test_accept_on_chain(chain, paying).has_value());

    // Testing changed nothing.
    CHECK(chain.mempool_ref().size() == pooled);
    CHECK(chain.mempool_minimum_fee_per_kb() == 0);

    // And admission answers the same for both.
    CHECK(submit(cheap) == error::insufficient_fee);
    CHECK_FALSE(chain.mempool_ref().contains(cheap->hash()));
}

// Admission asks a full pool's raised minimum only when it records the
// transaction, a step testing never reaches; testing asks it too, so the two
// give the same answer either side of it.
TEST_CASE("testing acceptance asks the pool's raised minimum fee", "[mempool][admission][limit]") {
    admission_chain built("test_accept_minimum_fee", trunk_len);
    auto& chain = built.chain();

    auto const pooled = std::make_shared<domain::message::transaction>(built.matured_spend(1000));
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(pooled); }) == error::success);
    REQUIRE(chain.mempool_trim(0) == 1);
    auto const raised = chain.mempool_minimum_fee_per_kb();
    REQUIRE(raised > 0);

    // Below it: testing refuses as admission does.
    auto const cheap = std::make_shared<domain::message::transaction>(built.matured_spend(1000));
    REQUIRE(blockchain::fee_per_kb(1000, cheap->serialized_size(true)) < raised);
    auto const refused = test_accept_on_chain(chain, cheap);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == error::insufficient_fee);
    CHECK(run_on_chain(chain, [&] { return chain.submit_transaction(cheap); }) == error::insufficient_fee);

    // Above it: testing passes and still admits nothing.
    auto const paying = std::make_shared<domain::message::transaction>(built.matured_spend(2000));
    REQUIRE(blockchain::fee_per_kb(2000, paying->serialized_size(true)) >= raised);
    CHECK(test_accept_on_chain(chain, paying).has_value());
    CHECK(chain.mempool_ref().size() == 0);
}

#if defined(KTH_CURRENCY_BCH)
namespace {

// What admission must answer for a serialized size: the consensus cap is
// unconditional. The default Knuth policy adds no size limit below it.
code expected_admission(uint32_t size) {
    if (size > 1000000) return error::transaction_size_limit;
    return error::success;
}

// True when the transaction was published to relay subscribers. The channel is
// the node's own announcement path; try_receive only observes what organize has
// already published, it does not wait.
bool announced(blockchain::block_chain::transaction_channel_ptr const& channel,
               hash_digest const& hash) {
    bool seen = false;
    while (channel->try_receive([&](std::error_code, transaction_const_ptr tx) {
        seen = seen || tx->hash() == hash;
    })) {}
    return seen;
}

template <typename Make>
size_t run_count_on_chain(blockchain::block_chain& chain, Make make) {
    return ::asio::co_spawn(chain.executor(),
        [make = std::move(make)]() -> ::asio::awaitable<size_t> { co_return co_await make(); },
        ::asio::use_future).get();
}

} // namespace

// Funding is P2SH OP_TRUE. No signature length or script resource limit can
// mask the serialized-size boundary, and every spendable output is P2PKH.
TEST_CASE("transaction size policy through real mempool admission", "[tx_size][admission]") {
    auto const require_standard = GENERATE(true, false);
    CAPTURE(require_standard);
    admission_chain built("size_admission", trunk_len, require_standard);
    auto& chain = built.chain();
    using namespace domain::chain;
    auto const funding = built.p2sh_funding();
    auto const funding_ptr = std::make_shared<domain::message::transaction>(funding);
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(funding_ptr); }) == error::success);

    auto const channel = chain.subscribe_transaction();
    REQUIRE(channel);

    for (auto size : {99999u, 100000u, 100001u, 999999u, 1000000u, 1000001u}) {
        auto tx = sized_transaction(size, false, output_point{funding.hash(), 0});
        REQUIRE(tx.serialized_size(true) == size);
        auto ptr = std::make_shared<domain::message::transaction>(tx);
        CAPTURE(size);
        auto const expected = expected_admission(size);

        // Validation only: same verdict, nothing admitted.
        CHECK(run_on_chain(chain, [&] { return chain.transaction_validate(ptr); }) == expected);
        CHECK_FALSE(chain.mempool_ref().contains(ptr->hash()));
        CHECK_FALSE(announced(channel, ptr->hash()));
    }

    // Refused sizes through the entry incoming relay uses: not pooled, not announced.
    for (auto size : {1000001u}) {
        auto tx = sized_transaction(size, false, output_point{funding.hash(), 0});
        auto ptr = std::make_shared<domain::message::transaction>(tx);
        CAPTURE(size);
        auto const expected = expected_admission(size);
        CHECK(run_on_chain(chain, [&] { return chain.submit_transaction(ptr); }) == expected);
        CHECK_FALSE(chain.mempool_ref().contains(ptr->hash()));
        CHECK_FALSE(announced(channel, ptr->hash()));
    }

    // Accepted: admitted and announced.
    auto const accepted_size = 1000000u;
    auto tx = sized_transaction(accepted_size, false, output_point{funding.hash(), 0});
    auto ptr = std::make_shared<domain::message::transaction>(tx);
    CAPTURE(accepted_size);
    CHECK(run_on_chain(chain, [&] { return chain.submit_transaction(ptr); }) == error::success);
    CHECK(chain.mempool_ref().contains(ptr->hash()));
    CHECK(announced(channel, ptr->hash()));
    chain.unsubscribe_transaction(channel);
}

// A persisted mempool is re-admitted through the same checks, so a file written
// under a looser policy (or a different node) cannot smuggle in a transaction
// the current rules refuse.
TEST_CASE("mempool.dat revalidation applies the transaction size rules", "[tx_size][admission]") {
    auto const require_standard = GENERATE(true, false);
    auto const size = GENERATE(100000u, 100001u, 1000001u);
    CAPTURE(require_standard, size);
    admission_chain built("size_persisted", trunk_len, require_standard);
    auto& chain = built.chain();
    using namespace domain::chain;
    auto const funding = built.p2sh_funding();
    auto const sized = sized_transaction(size, false, output_point{funding.hash(), 0});

    auto const now = uint32_t(zulu_time());
    std::vector<database::mempool_stored_tx> stored{
        {std::make_shared<domain::message::transaction>(funding), now},
        {std::make_shared<domain::message::transaction>(sized), now + 1}};
    REQUIRE(database::store_mempool(built.fixture.dir() / "mempool.dat", std::move(stored)));

    auto const admitted = run_count_on_chain(chain, [&] { return chain.load_mempool_from_disk(); });
    auto const sized_ok = expected_admission(size) == error::success;
    CHECK(admitted == (sized_ok ? 2u : 1u));
    CHECK(chain.mempool_ref().contains(funding.hash()));
    CHECK(chain.mempool_ref().contains(sized.hash()) == sized_ok);
}

TEST_CASE("fast block validation enforces the consensus transaction size cap", "[tx_size][blocks]") {
    chain_fixture fixture("size_fast");
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto& chain = fixture.chain();
    using namespace domain::chain;
    for (auto const size : {999999u, 1000000u, 1000001u}) {
        for (bool cb : {false, true}) {
            auto tx = sized_transaction(size, cb);
            auto normal_cb = coinbase_tx(1, 0, block::subsidy(1, false));
            block blk{header{}, cb ? transaction::list{tx} : transaction::list{normal_cb, tx}};
            blk = block{header{1, null_hash, blk.generate_merkle_root(), 0, 0, 0},
                        transaction::list(blk.transactions())};
            std::vector<std::shared_ptr<light_block const>> light{to_light(blk)};
            CAPTURE(size, cb);
            // validate_chunk reports success as a default (system category) code.
            auto const result = run_on_chain(chain, [&] { return chain.validate_chunk(light, 1); });
            if (size > 1000000) {
                CHECK(result == error::transaction_size_limit);
            } else {
                CHECK_FALSE(result);
            }
        }
    }
}

TEST_CASE("checkpoint fast organization enforces the consensus transaction size cap", "[tx_size][blocks][organize_fast]") {
    auto const accept_nonstandard = GENERATE(false, true);
    chain_fixture fixture("size_organize_fast");
    REQUIRE(fixture.created());
    fixture.settings().accept_non_standard_transactions = accept_nonstandard;
    REQUIRE(fixture.start());
    auto& chain = fixture.chain();
    using namespace domain::chain;
    for (auto const size : {999999u, 1000000u, 1000001u}) {
        for (bool cb : {false, true}) {
            auto tx = sized_transaction(size, cb);
            auto normal_cb = coinbase_tx(1, 0, block::subsidy(1, false));
            block candidate{header{}, cb ? transaction::list{tx} : transaction::list{normal_cb, tx}};
            candidate = block{header{1, null_hash, candidate.generate_merkle_root(), 0, 0, 0},
                              transaction::list(candidate.transactions())};
            auto const light = to_light(candidate);
            REQUIRE(light->is_valid_merkle_root());
            CAPTURE(size, cb);
            auto const expected = size > 1000000 ? code(error::transaction_size_limit) : code(error::success);
            CHECK(run_on_chain(chain, [&] { return chain.organize_fast(light, 1); }) == expected);
        }
    }
}

TEST_CASE("full block validation applies consensus size to otherwise valid transactions", "[tx_size][blocks]") {
    auto const size = GENERATE(999999u, 1000000u, 1000001u);
    auto const cb = GENERATE(false, true);
    admission_chain built("size_batch", trunk_len);
    auto& fixture = built.fixture;
    auto& chain = built.chain();
    auto const funding = built.p2sh_funding();
    auto funding_block = mine_block(built.trunk.back().hash(), 101,
        built.trunk.back().header().timestamp() + block_spacing, 0, {funding}, 1000);
    REQUIRE(fixture.organizer().add_headers({funding_block.header()}).headers_added == 1);
    persist_headers(fixture, {funding_block}, 101);
    connect_bodies(fixture, {funding_block}, 101);

    // A coinbase must carry the height-102 script to be otherwise valid.
    std::optional<domain::chain::script> cb_script;
    if (cb) cb_script = coinbase_script(102, 0);
    auto tx = sized_transaction(size, cb, domain::chain::output_point{funding.hash(), 0}, cb_script);
    auto const fees = cb ? 0 : funding.outputs()[0].value() - tx.total_output_value();
    auto blk = mine_block(funding_block.hash(), 102,
        funding_block.header().timestamp() + block_spacing, 0, cb ? std::vector<domain::chain::transaction>{}
                                                               : std::vector<domain::chain::transaction>{tx}, fees);
    if (cb) {
        // Re-mine with the large coinbase and its actual merkle root. Its value
        // is below the subsidy and its input script has a valid length.
        domain::chain::block candidate{blk.header(), {tx}};
        auto const merkle = candidate.generate_merkle_root();
        for (uint32_t nonce = 0; ; ++nonce) {
            domain::chain::header hdr{0x20000000, funding_block.hash(), merkle,
                blk.header().timestamp(), regtest_bits, nonce};
            if (hdr.is_valid_proof_of_work(domain::chain::hash(hdr), false)) {
                blk = domain::chain::block{hdr, {tx}};
                break;
            }
        }
    }
    REQUIRE(fixture.organizer().add_headers({blk.header()}).headers_added == 1);
    std::vector<block_const_ptr> blocks{std::make_shared<domain::message::block>(blk)};
    CAPTURE(size, cb);
    auto const expected = size > 1000000 ? code(error::transaction_size_limit) : code(error::success);
    CHECK(blockchain::validate_block_batch(chain, chain.chain_settings(),
        domain::config::network::regtest, blocks, 102) == expected);
}

TEST_CASE("Knuth policy mode controls local limits without bypassing consensus", "[tx_size][admission][standardness]") {
    auto const require_standard = GENERATE(true, false);
    admission_chain built("knuth_policy_mode", trunk_len, require_standard, 100000);
    auto& chain = built.chain();
    auto const funding = built.p2sh_funding();
    auto funding_ptr = std::make_shared<domain::message::transaction>(funding);
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(funding_ptr); }) == error::success);
    auto const tx = sized_transaction(100001, false, domain::chain::output_point{funding.hash(), 0});
    auto ptr = std::make_shared<domain::message::transaction>(tx);
    auto const channel = chain.subscribe_transaction();
    // Contextual consensus must win over an otherwise failing local policy.
    domain::chain::transaction bad_version{3, 0, domain::chain::input::list(tx.inputs()),
                                           domain::chain::output::list(tx.outputs())};
    auto bad = std::make_shared<domain::message::transaction>(bad_version);
    CHECK(run_on_chain(chain, [&] { return chain.submit_transaction(bad); }) == error::invalid_tx_version);
    CHECK_FALSE(chain.mempool_ref().contains(bad->hash()));
    CHECK_FALSE(announced(channel, bad->hash()));
    auto const expected = require_standard ? code(error::standardness_transaction_size) : code(error::success);
    CHECK(run_on_chain(chain, [&] { return chain.submit_transaction(ptr); }) == expected);
    CHECK(chain.mempool_ref().contains(ptr->hash()) == !require_standard);
    CHECK(announced(channel, ptr->hash()) == !require_standard);
    chain.unsubscribe_transaction(channel);
}

namespace {

// A signed spend of `prev`'s output 0 to `scripts`, paying `per_kb` satoshis
// per 1000 serialized bytes, rounded down. The size depends on the signature,
// and the signature on the fee, so it is signed until the two agree. A
// signature one byte shorter can lower the fee enough to lengthen it again;
// another lock time gives other signatures to settle with.
domain::chain::transaction paying(domain::chain::transaction const& prev,
                                  std::vector<domain::chain::script> const& scripts,
                                  uint64_t per_kb, domain::script_flags_t flags) {
    using namespace domain::chain;
    auto const prev_value = prev.outputs()[0].value();
    auto const sign = [&](uint64_t fee, uint32_t lock_time) {
        output::list outs;
        for (size_t i = 0; i + 1 < scripts.size(); ++i) {
            outs.emplace_back(10'000, scripts[i], std::nullopt);
        }
        outs.emplace_back(prev_value - 10'000 * (scripts.size() - 1) - fee, scripts.back(), std::nullopt);
        input::list ins{input{output_point{prev.hash(), 0}, script{}, 0xffffffff}};
        transaction unsigned_tx{1, lock_time, std::move(ins), outs};
        unsigned_tx.inputs()[0].previous_output().validation.cache = prev.outputs()[0];
        auto const sig = script::create_endorsement(miner_secret(), miner_script(), unsigned_tx, 0,
            uint8_t(infrastructure::machine::sighash_algorithm::forkid_all), flags, prev_value);
        REQUIRE(sig);
        input::list signed_ins{input{output_point{prev.hash(), 0},
            script(script::to_pay_public_key_hash_pattern_unlocking(*sig, miner_public())), 0xffffffff}};
        return transaction{1, lock_time, std::move(signed_ins), std::move(outs)};
    };
    for (uint32_t lock_time = 0; lock_time < 16; ++lock_time) {
        uint64_t fee = 0;
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto tx = sign(fee, lock_time);
            auto const wanted = tx.serialized_size(true) * per_kb / 1000;
            if (wanted == fee) {
                return tx;
            }
            fee = wanted;
        }
    }
    FAIL("the fee and the size did not settle");
    return {};
}

} // namespace

// The default price is BCHN's relay floor: 1000 satoshis per 1000 bytes, by
// size. The previous default, 0.1 satoshi per byte plus 100 satoshis per
// signature operation counted in the output scripts, refused a payment to three
// P2PKH outputs at the network's floor and admitted one to a script hash at a
// tenth of it.
TEST_CASE("the default price is the network's relay floor, by size", "[mempool][admission][fee]") {
    admission_chain built("relay_floor", trunk_len + 2);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const& first = built.trunk[0].transactions().front();
    auto const& second = built.trunk[1].transactions().front();
    using namespace domain::chain;
    auto const p2sh = script(script::to_pay_script_hash_pattern(bitcoin_short_hash(data_chunk{0x51})));

    auto const submit = [&](transaction const& tx) {
        auto const ptr = std::make_shared<domain::message::transaction>(tx);
        return run_on_chain(chain, [&] { return chain.submit_transaction(ptr); });
    };

    // Below the floor, refused whatever the outputs.
    CHECK(submit(paying(second, {p2sh}, 500, flags)) == error::insufficient_fee);
    CHECK(submit(paying(first, {miner_script(), miner_script(), miner_script()}, 999, flags))
        == error::insufficient_fee);

    // At the floor, admitted whatever the outputs.
    auto const payment = paying(first, {miner_script(), miner_script(), miner_script()}, 1000, flags);
    CHECK(payment.signature_operations(true, false) == 3);
    CHECK(submit(payment) == error::success);
    CHECK(submit(paying(second, {p2sh}, 1000, flags)) == error::success);
}

// An operator who sets a price per signature operation still gets it: on top
// of the floor, 100 satoshis for each CHECKSIG in the outputs.
TEST_CASE("an operator's price per signature operation still applies", "[mempool][admission][fee]") {
    admission_chain built("sigop_price", trunk_len + 2, true, 1'000'000,
        [](blockchain::settings& s) { s.sigop_fee_satoshis = 100.0f; });
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const& first = built.trunk[0].transactions().front();
    auto const& second = built.trunk[1].transactions().front();
    using namespace domain::chain;
    auto const p2sh = script(script::to_pay_script_hash_pattern(bitcoin_short_hash(data_chunk{0x51})));
    auto const three_p2pkh = std::vector<script>{miner_script(), miner_script(), miner_script()};

    auto const submit = [&](transaction const& tx) {
        auto const ptr = std::make_shared<domain::message::transaction>(tx);
        return run_on_chain(chain, [&] { return chain.submit_transaction(ptr); });
    };
    auto const fee = [](transaction const& tx, transaction const& prev) {
        return prev.outputs()[0].value() - tx.total_output_value();
    };

    // At the floor, three signature operations are 300 satoshis short.
    auto const at_floor = paying(first, three_p2pkh, 1000, flags);
    REQUIRE(at_floor.signature_operations(true, false) == 3);
    REQUIRE(fee(at_floor, first) < at_floor.serialized_size(true) + 300);
    CHECK(submit(at_floor) == error::insufficient_fee);

    // Paying for them, admitted.
    auto const priced = paying(first, three_p2pkh, 2500, flags);
    REQUIRE(fee(priced, first) >= priced.serialized_size(true) + 300);
    CHECK(submit(priced) == error::success);

    // With no signature operation, the floor is enough.
    auto const unpriced = paying(second, {p2sh}, 1000, flags);
    REQUIRE(unpriced.signature_operations(true, false) == 0);
    CHECK(submit(unpriced) == error::success);
}

#endif // KTH_CURRENCY_BCH

// A separate executable process lets the existing watchdog report a deadlock
// without abandoning any threads or forking a process with live Asio workers.
TEST_CASE("admission child: a suspended validation leaves the caller responsive", "[.admission-child]") {
    bool const cancel_waiter = GENERATE(false, true);
    bool const validate_only_waiter = GENERATE(false, true);
    watchdog guard(std::chrono::seconds(30), "concurrent transaction admission");
    {
        test::chain_fixture fixture("admission_deadlock");
        std::printf("ADMISSION-DIR:%s\n", fixture.dir().string().c_str());
        std::fflush(stdout);
        fixture.settings().cores = 1;
        REQUIRE(fixture.created());
        REQUIRE(fixture.start());
        auto& chain = fixture.chain();
        std::promise<void> worker_entered, release_worker;
        auto released = release_worker.get_future().share();
        ::asio::post(chain.executor(), [&] { worker_entered.set_value(); released.wait(); });
        worker_entered.get_future().get();
        auto make_tx = [](uint8_t tag) {
            hash_digest hash{}; hash[0] = tag;
            domain::chain::input::list inputs{domain::chain::input{
                domain::chain::output_point{hash, 0}, domain::chain::script{}, 0xffffffff}};
            domain::chain::output::list outputs{domain::chain::output{1000,
                domain::chain::script(domain::chain::script::to_pay_public_key_hash_pattern(short_hash{})), std::nullopt}};
            return std::make_shared<domain::message::transaction>(1, 0, std::move(inputs), std::move(outputs));
        };
        ::asio::io_context caller;
        auto first = ::asio::co_spawn(caller, chain.submit_transaction(make_tx(1)), ::asio::use_future);
        caller.poll_one();
        bool const suspended = first.wait_for(std::chrono::seconds(0)) == std::future_status::timeout;
        ::asio::cancellation_signal cancel;
        auto second = ::asio::co_spawn(caller,
            validate_only_waiter ? chain.transaction_validate(make_tx(2)) : chain.submit_transaction(make_tx(2)),
            ::asio::bind_cancellation_slot(cancel.slot(), ::asio::use_future));
        if (cancel_waiter) ::asio::post(caller, [&] { cancel.emit(::asio::cancellation_type::terminal); });
        auto third = ::asio::co_spawn(caller, chain.transaction_validate(make_tx(3)), ::asio::use_future);
        bool heartbeat = false;
        ::asio::post(caller, [&] { heartbeat = true; });
        // The second admission is queued before the first one's completion.
        release_worker.set_value();
        caller.restart();
        caller.run();
        CHECK(suspended);
        CHECK(heartbeat);
        CHECK(first.get() == error::missing_previous_output);
        auto const second_result = second.get();
        if (cancel_waiter) {
            CHECK(second_result == ::asio::error::operation_aborted);
            CHECK(second_result != error::service_stopped);
        } else {
            CHECK(second_result == error::missing_previous_output);
        }
        CHECK(third.get() == error::missing_previous_output);
    }
    announce_completion();
}

TEST_CASE("concurrent admission leaves a single caller executor responsive", "[mempool][admission][deadlock]") {
    auto const child = run_child("admission child: a suspended validation leaves the caller responsive");
    // Clean a fixture left behind by the intentionally killed RED control.
    size_t offset = 0;
    while ((offset = child.out.find("ADMISSION-DIR:", offset)) != std::string::npos) {
        offset += std::string_view("ADMISSION-DIR:").size();
        auto const end = child.out.find('\n', offset);
        std::filesystem::path const dir(child.out.substr(offset, end - offset));
        if (dir.parent_path() == std::filesystem::temp_directory_path() &&
            dir.filename().string().starts_with("kth_reorg_e2e_admission_deadlock_")) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
    require_clean_child(child);
}

TEST_CASE("a prevout newer than the validation height is not a storage fault", "[mempool][admission][snapshot]") {
    admission_chain built("newer_prevout", trunk_len);
    auto& chain = built.chain();
    auto const& parent = built.trunk.back().transactions().front();
    domain::chain::output_point point{parent.hash(), 0};
    auto const bounded = chain.get_utxo(point, trunk_len - 1);
    REQUIRE_FALSE(bounded);
    REQUIRE(bounded.error() == database::result_code::key_not_found);
    struct probe : blockchain::populate_base {
        probe(executor_type executor, size_t threads, blockchain::block_chain const& chain)
            : populate_base(std::move(executor), threads, chain) {}
        using blockchain::populate_base::populate_prevout;
    } populate(chain.executor(), 1, chain);
    CHECK(populate.populate_prevout(trunk_len - 1, point, true, 0) == error::success);
    CHECK_FALSE(point.validation.cache.is_valid());
    CHECK(populate.populate_prevout(trunk_len, point, true, 0) == error::success);
    CHECK(point.validation.cache.is_valid());
    // A real operational failure must still fail closed, not become absence.
    {
        auto window = chain.begin_utxo_write();
        REQUIRE(window);
        window->mark_mutating();
    }
    auto const failed_read = chain.get_utxo(point, trunk_len);
    REQUIRE_FALSE(failed_read);
    REQUIRE(failed_read.error() == database::result_code::recovery_required);
    CHECK(populate.populate_prevout(trunk_len, point, true, 0) == error::operation_failed);
}

TEST_CASE("admission refuses an obsolete chain publication", "[mempool][admission][snapshot]") {
    admission_chain built("commit_snapshot", trunk_len);
    auto& chain = built.chain();
    auto const old = chain.chain_view();
    auto const tx = std::make_shared<domain::message::transaction>(built.matured_spend(fee));
    REQUIRE(run_on_chain(chain, [&chain, tx] { return chain.transaction_validate(tx); }) == error::success);
    auto const next = test::mine_block(built.trunk.back().hash(), trunk_len + 1,
        built.trunk.back().header().timestamp() + block_spacing, 0, {}, 0);
    std::vector<domain::chain::block> blocks{next};
    REQUIRE(built.fixture.organizer().add_headers(headers_of(blocks)).headers_added == 1);
    persist_headers(built.fixture, blocks, trunk_len + 1);
    connect_bodies(built.fixture, blocks, trunk_len + 1);
    auto const entry = blockchain::mempool_entry{tx, fee, uint32_t(tx->serialized_size(true)), 1, 1};
    CHECK(chain.commit_validated_transaction(entry, old) == error::stale_chain);
    CHECK_FALSE(chain.mempool_ref().contains(tx->hash()));
    auto const current = chain.chain_view();
    REQUIRE(chain.begin_transition());
    CHECK(chain.commit_validated_transaction(entry, current) == error::stale_chain);
    chain.end_transition();
    CHECK(chain.commit_validated_transaction(entry, current) == error::success);
    CHECK(chain.mempool_ref().contains(tx->hash()));
}

namespace {

// A transaction organizer of its own over the fixture's chain, on an executor
// the test runs one handler at a time. The chain's own line runs on the
// chain's threads, where a test cannot stand between two of its steps; this
// one advances only when the test says so.
template <typename Organizer, size_t Workers = 2>
struct stepped_line_of {
    static constexpr size_t verifiers = Workers;

    ::asio::io_context context;
    prioritized_mutex mutex;
    Organizer organizer;

    explicit stepped_line_of(blockchain::block_chain& chain)
        : organizer(mutex, context.get_executor(), verifiers, chain.thread_pool(), chain, chain.chain_settings())
    {
        REQUIRE(organizer.start());
    }

    // Runs the line handler by handler until `reached`, or until it has
    // nothing ready.
    template <typename Reached>
    [[nodiscard]]
    bool step_until(Reached reached) {
        while ( ! reached()) {
            if (context.poll_one() == 0) {
                return reached();
            }
        }
        return true;
    }

    // Stops the line and runs what is left of it. True when every task that
    // was running on it has ended: the context has no work left.
    [[nodiscard]]
    bool stop_and_drain() {
        organizer.stop();
        context.poll();
        context.poll();
        return context.stopped();
    }
};

using stepped_line = stepped_line_of<blockchain::transaction_organizer>;

// An organizer whose next `failures` script checks throw, and whose line a
// test can end as a task that threw would.
struct failing_organizer : blockchain::transaction_organizer {
    using blockchain::transaction_organizer::transaction_organizer;
    using blockchain::transaction_organizer::line_failed;

    mutable std::atomic<size_t> failures{0};
    mutable std::atomic<size_t> checks_run{0};

    std::expected<size_t, code> run_script_check(blockchain::script_check const& check,
        domain::script_flags_t flags) const override {
        ++checks_run;
        if (failures.load() != 0) {
            --failures;
            throw std::runtime_error("forced");
        }
        return blockchain::transaction_organizer::run_script_check(check, flags);
    }
};

// Sequencing populates the previous outputs of a transaction, and with them
// the height each was created at, which is never zero; admission comes only
// after its scripts ran, in a later handler of the line. Scripts do not read
// the height, so a test may clear it to see the next sequencing.
bool sequenced(transaction_const_ptr const& tx) {
    return tx->inputs()[0].previous_output().validation.height != 0;
}

void forget_sequencing(transaction_const_ptr const& tx) {
    tx->inputs()[0].previous_output().validation.height = 0;
}

template <typename T>
bool ready(std::future<T>& result) {
    return result.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

} // namespace

TEST_CASE("admission revalidates once when a block arrives during validation", "[mempool][admission][snapshot]") {
    bool const invalidate_retry = GENERATE(false, true);
    admission_chain built("commit_retry", trunk_len);
    auto& chain = built.chain();
    auto const tx = std::make_shared<domain::message::transaction>(built.matured_spend(fee));
    stepped_line line(chain);
    auto result = ::asio::co_spawn(line.context, line.organizer.organize(tx, std::nullopt), ::asio::use_future);

    auto advance_to_validation = [&] {
        // Stop as soon as the owner has sequenced the transaction and lent its
        // scripts out, before the admission can run.
        forget_sequencing(tx);
        REQUIRE(line.step_until([&] { return sequenced(tx); }));
        REQUIRE_FALSE(ready(result));
    };
    auto connect_next = [&](uint32_t height) {
        auto const block = test::mine_block(built.trunk.back().hash(), height,
            built.trunk.back().header().timestamp() + block_spacing, 0, {}, 0);
        std::vector<domain::chain::block> blocks{block};
        REQUIRE(built.fixture.organizer().add_headers(headers_of(blocks)).headers_added == 1);
        persist_headers(built.fixture, blocks, height);
        connect_bodies(built.fixture, blocks, height);
        built.trunk.push_back(block);
    };

    advance_to_validation();
    connect_next(trunk_len + 1);
    if (invalidate_retry) {
        advance_to_validation();
        connect_next(trunk_len + 2);
    }
    REQUIRE(line.step_until([&] { return ready(result); }));
    CHECK(result.get() == (invalidate_retry ? error::stale_chain : error::success));
    CHECK(chain.mempool_ref().contains(tx->hash()) == !invalidate_retry);
    CHECK(line.stop_and_drain());
}

// The chain's own line: a transition in progress refuses the admission, the
// fresh validation is refused the same way, and the caller is told so. The
// line goes on to admit the same transaction once the transition is over.
TEST_CASE("a transition that outlasts the fresh validation refuses the admission as stale",
          "[mempool][admission][snapshot]") {
    admission_chain built("commit_stale_twice", trunk_len);
    auto& chain = built.chain();
    auto const tx = std::make_shared<domain::message::transaction>(built.matured_spend(fee));

    REQUIRE(chain.begin_transition());
    CHECK(run_on_chain(chain, [&chain, tx] { return chain.submit_transaction(tx); }) == error::stale_chain);
    CHECK_FALSE(chain.mempool_ref().contains(tx->hash()));
    chain.end_transition();

    CHECK(run_on_chain(chain, [&chain, tx] { return chain.submit_transaction(tx); }) == error::success);
    CHECK(chain.mempool_ref().contains(tx->hash()));
}

// =============================================================================
// The admission line
// =============================================================================
//
// Requests that arrive while the line is busy form one lot. These tests make
// that happen on purpose: the chain is given one thread, that thread is held,
// the requests are queued from the test's own executor, and only then is the
// thread released, so the owner finds all of them waiting.

namespace {

// A transaction spending outputs `indexes` of `parent`, each paid to the
// miner's key, into `outputs` equal outputs to the same key. With `forged`,
// that input is signed for a value its previous output does not have, so its
// signature is well formed and wrong.
domain::chain::transaction spend_outputs(domain::chain::transaction const& parent,
        std::vector<uint32_t> const& indexes, size_t outputs, uint64_t paid_fee,
        domain::script_flags_t flags, std::optional<size_t> forged) {
    using namespace domain::chain;
    uint64_t total = 0;
    input::list unsigned_inputs;
    for (auto const index : indexes) {
        total += parent.outputs()[index].value();
        unsigned_inputs.emplace_back(output_point{parent.hash(), index}, script{}, 0xffffffff);
    }
    output::list outs;
    for (size_t out = 0; out < outputs; ++out) {
        outs.emplace_back((total - paid_fee) / outputs, test::miner_script(), token_data_opt{});
    }
    transaction unsigned_tx(1, 0, std::move(unsigned_inputs), std::move(outs));
    for (size_t in = 0; in < indexes.size(); ++in) {
        unsigned_tx.inputs()[in].previous_output().validation.cache = parent.outputs()[indexes[in]];
    }

    input::list signed_inputs;
    for (size_t in = 0; in < indexes.size(); ++in) {
        auto const value = parent.outputs()[indexes[in]].value();
        auto const endorsement = script::create_endorsement(test::miner_secret(), test::miner_script(),
            unsigned_tx, uint32_t(in), uint8_t(infrastructure::machine::sighash_algorithm::forkid_all),
            flags, forged == in ? value - 1 : value);
        REQUIRE(endorsement);
        signed_inputs.emplace_back(output_point{parent.hash(), indexes[in]},
            script(script::to_pay_public_key_hash_pattern_unlocking(*endorsement, test::miner_public())),
            0xffffffff);
    }
    return transaction(1, 0, std::move(signed_inputs), output::list(unsigned_tx.outputs()));
}

// What a transaction with a signature that does not verify is refused with.
#if defined(WITH_CONSENSUS)
// The consensus library reports every script failure as invalid_script.
constexpr auto bad_signature = error::invalid_script;
#else
constexpr auto bad_signature = error::sig_nullfail;
#endif

transaction_const_ptr shared(domain::chain::transaction const& tx) {
    return std::make_shared<domain::message::transaction>(tx);
}

// A transaction nothing can validate: it spends an output that does not exist.
transaction_const_ptr orphan_transaction(uint32_t tag) {
    hash_digest hash{};
    hash[0] = uint8_t(tag);
    hash[1] = uint8_t(tag >> 8);
    hash[31] = 0x7f;
    domain::chain::input::list inputs{domain::chain::input{
        domain::chain::output_point{hash, 0}, domain::chain::script{}, 0xffffffff}};
    domain::chain::output::list outputs{domain::chain::output{1000,
        domain::chain::script(domain::chain::script::to_pay_public_key_hash_pattern(short_hash{})), std::nullopt}};
    return std::make_shared<domain::message::transaction>(1, 0, std::move(inputs), std::move(outputs));
}

// Holds the single thread of a one-thread chain until released, so nothing on
// the chain's executor, its admission line included, runs meanwhile.
struct held_chain_thread {
    std::promise<void> release_;
    std::shared_future<void> released_{release_.get_future().share()};
    bool held_{true};

    explicit held_chain_thread(blockchain::block_chain& chain) {
        REQUIRE(chain.thread_pool().size() == 1);
        std::promise<void> entered;
        ::asio::post(chain.executor(), [&entered, released = released_] {
            entered.set_value();
            released.wait();
        });
        entered.get_future().get();
    }

    void release() {
        if (held_) {
            held_ = false;
            release_.set_value();
        }
    }

    ~held_chain_thread() { release(); }
};

// Run `caller` until the request just spawned on it is in the line's queue.
// The order of the queue is the order in which sends complete, and a send
// that finds room may still give up its turn to the work already queued on
// its thread; two requests spawned together can then be queued either way
// round. A test about arrival order queues one request before the next.
void queue_request(::asio::io_context& caller) {
    caller.restart();
    caller.poll();
}

// Runs a stepped line and the callers that wait on it until `reached`, or
// until neither has anything ready. The callers have a context of their own so
// that a test can queue their requests, one by one, before the line takes any.
template <typename Line, typename Reached>
[[nodiscard]]
bool step_with_callers(Line& line, ::asio::io_context& caller, Reached reached) {
    while ( ! reached()) {
        caller.restart();
        if (line.context.poll_one() + caller.poll() == 0) {
            return reached();
        }
    }
    return true;
}

// Submits `tx` to the line and, when its answer arrives, notes `id` in
// `answered`: the callers share a context, so the notes are in the order in
// which the line sent the answers.
::asio::awaitable<code> organize_noting(blockchain::transaction_organizer& organizer, transaction_const_ptr tx,
                                        std::vector<size_t>& answered, size_t id) {
    auto const result = co_await organizer.organize(tx, std::nullopt);
    answered.push_back(id);
    co_return result;
}

// A validation or a test of acceptance of `tx`, as one answer.
::asio::awaitable<code> dry_run(blockchain::transaction_organizer& organizer, transaction_const_ptr tx, bool testing) {
    if (testing) {
        auto const tested = co_await organizer.test_accept(tx);
        co_return tested ? code(error::success) : tested.error();
    }
    co_return co_await organizer.transaction_validate(tx);
}

void one_chain_thread(blockchain::settings& settings) {
    settings.cores = 1;
}

} // namespace

TEST_CASE("a lot spreads its script checks evenly, in parts no larger than the maximum", "[mempool][admission][line]") {
    using blockchain::admission_part_size;
    // A lot with fewer checks than verifiers gives each verifier one check.
    CHECK(admission_part_size(1, 8) == 1);
    CHECK(admission_part_size(4, 8) == 1);
    CHECK(admission_part_size(8, 8) == 1);
    CHECK(admission_part_size(9, 8) == 2);
    CHECK(admission_part_size(16, 8) == 2);
    // A larger one is spread evenly, one part per verifier.
    CHECK(admission_part_size(40, 8) == 5);
    CHECK(admission_part_size(41, 4) == 11);
    CHECK(admission_part_size(512, 8) == 64);
    CHECK(admission_part_size(0, 8) == 1);
    // No part is larger than the maximum, however few the verifiers: a
    // verifier gives its thread back between parts.
    CHECK(admission_part_size(513, 8) == blockchain::admission_part_max_checks);
    CHECK(admission_part_size(4096, 8) == blockchain::admission_part_max_checks);
    CHECK(admission_part_size(4096, 1) == blockchain::admission_part_max_checks);
    CHECK(admission_part_size(4096, 0) == blockchain::admission_part_max_checks);
}

// The checks of a transaction are spread over several verifiers. Once one of
// them refuses the transaction, none runs what is left of it.
TEST_CASE("a refused transaction has the rest of its script checks left unrun", "[mempool][admission][line]") {
    using blockchain::script_check;
    domain::chain::transaction const tx;
    blockchain::script_check_tally tally;
    blockchain::script_check_tally other_tally;
    std::vector<script_check> checks;
    for (uint32_t input = 0; input < 6; ++input) {
        checks.push_back(script_check{&tx, input, &tally, false, 0, code{}});
    }
    script_check other{&tx, 0, &other_tally, false, 0, code{}};

    // Out of input order, as two verifiers would: inputs 3 and 4, then 0.
    REQUIRE(blockchain::script_check_wanted(checks[3]));
    blockchain::record_script_check(checks[3], size_t(1));
    REQUIRE(blockchain::script_check_wanted(checks[4]));
    blockchain::record_script_check(checks[4], std::unexpected(code(error::sig_nullfail)));

    // Nothing else of this transaction is wanted; another one is untouched.
    for (auto const& check : checks) {
        CHECK_FALSE(blockchain::script_check_wanted(check));
    }
    CHECK(blockchain::script_check_wanted(other));

    // The answer is the failure, although inputs before it were never run.
    auto const result = blockchain::script_checks_result(checks);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == error::sig_nullfail);
}

TEST_CASE("of several failed script checks, the answer is the failure of the lowest input",
          "[mempool][admission][line]") {
    using blockchain::script_check;
    domain::chain::transaction const tx;
    blockchain::script_check_tally tally;
    std::vector<script_check> checks;
    for (uint32_t input = 0; input < 4; ++input) {
        checks.push_back(script_check{&tx, input, &tally, false, 0, code{}});
    }
    // Two verifiers each failed one before either saw the other's.
    blockchain::record_script_check(checks[2], std::unexpected(code(error::sig_nullfail)));
    blockchain::record_script_check(checks[1], std::unexpected(code(error::stack_false)));

    auto const result = blockchain::script_checks_result(checks);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == error::stack_false);
}

#if defined(KTH_CURRENCY_BCH)
TEST_CASE("a transaction over its signature check limit has the rest of its script checks left unrun",
          "[mempool][admission][line]") {
    using blockchain::script_check;
    domain::chain::transaction const tx;
    blockchain::script_check_tally tally;
    std::vector<script_check> checks;
    for (uint32_t input = 0; input < 4; ++input) {
        checks.push_back(script_check{&tx, input, &tally, false, 0, code{}});
    }
    // At the limit it goes on; one more and it is refused.
    blockchain::record_script_check(checks[0], size_t(max_tx_sigchecks));
    CHECK(blockchain::script_check_wanted(checks[1]));
    blockchain::record_script_check(checks[1], size_t(1));
    CHECK_FALSE(blockchain::script_check_wanted(checks[2]));

    auto const result = blockchain::script_checks_result(checks);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == error::transaction_sigchecks_limit);
}
#endif

TEST_CASE("script checks all run and none failed add up to the transaction's signature checks",
          "[mempool][admission][line]") {
    using blockchain::script_check;
    domain::chain::transaction const tx;
    blockchain::script_check_tally tally;
    std::vector<script_check> checks;
    for (uint32_t input = 0; input < 3; ++input) {
        checks.push_back(script_check{&tx, input, &tally, false, 0, code{}});
    }
    blockchain::record_script_check(checks[0], size_t(1));
    blockchain::record_script_check(checks[2], size_t(2));

    // One was never run and nothing refused the transaction: not a success.
    auto const partial = blockchain::script_checks_result(checks);
    REQUIRE_FALSE(partial.has_value());
    CHECK(partial.error() == error::operation_failed);

    blockchain::record_script_check(checks[1], size_t(1));
    auto const whole = blockchain::script_checks_result(checks);
    REQUIRE(whole.has_value());
    CHECK(*whole == 4);
}

TEST_CASE("transactions queued together are admitted as one lot, each caller with its own answer",
          "[mempool][admission][line]") {
    admission_chain built("line_lot", trunk_len, true, 1'000'000, one_chain_thread);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();

    // Six coins for six transactions that do not depend on each other.
    auto const& coinbase = built.trunk.front().transactions().front();
    auto const fan = spend_outputs(coinbase, {0}, 6, fee, flags, std::nullopt);
    REQUIRE(run_on_chain(chain, [&chain, &fan] { return chain.submit_transaction(shared(fan)); }) == error::success);

    std::vector<transaction_const_ptr> lot;
    for (uint32_t coin = 0; coin < 6; ++coin) {
        // The third carries a signature that does not verify.
        lot.push_back(shared(spend_outputs(fan, {coin}, 1, fee, flags,
            coin == 2 ? std::optional<size_t>(0) : std::nullopt)));
    }
    // And the first once more: by then it is in the pool.
    lot.push_back(lot.front());

    ::asio::io_context caller;
    std::vector<std::future<code>> answers;
    {
        held_chain_thread held(chain);
        for (auto const& tx : lot) {
            answers.push_back(::asio::co_spawn(caller, chain.submit_transaction(tx), ::asio::use_future));
            queue_request(caller);
        }
        // Every request is queued and its caller waits for an answer.
        for (auto& answer : answers) {
            REQUIRE_FALSE(ready(answer));
        }
    }
    caller.restart();
    caller.run();

    for (size_t at = 0; at < lot.size(); ++at) {
        CAPTURE(at);
        REQUIRE(ready(answers[at]));
        auto const answer = answers[at].get();
        if (at == 2) {
            CHECK(answer == bad_signature);
            CHECK_FALSE(chain.mempool_ref().contains(lot[at]->hash()));
        } else if (at == 6) {
            CHECK(answer == error::double_spend_mempool);
        } else {
            CHECK(answer == error::success);
            CHECK(chain.mempool_ref().contains(lot[at]->hash()));
        }
    }
    CHECK(chain.mempool_ref().size() == 6);
}

// A short request need not wait for all the inputs of a later request.
// Step the owner and verifiers on one executor so no wall clock is involved.
TEST_CASE("admission commits the ready prefix while a later transaction is still being verified",
          "[mempool][admission][line][prefix]") {
    admission_chain built("line_prefix", trunk_len);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    constexpr size_t coins = 6 * blockchain::admission_part_max_checks;
    auto const& coinbase = built.trunk.front().transactions().front();
    auto const fan = spend_outputs(coinbase, {0}, coins + 1, (coins + 1) * fee, flags, std::nullopt);
    REQUIRE(run_on_chain(chain, [&chain, &fan] { return chain.submit_transaction(shared(fan)); }) == error::success);
    std::vector<uint32_t> rest;
    for (uint32_t i = 1; i <= coins; ++i) {
        rest.push_back(i);
    }
    auto const first = shared(spend_outputs(fan, {0}, 1, fee, flags, std::nullopt));
    auto const second = shared(spend_outputs(fan, rest, 1, coins * fee, flags, std::nullopt));
    stepped_line_of<failing_organizer> line(chain);
    ::asio::io_context caller;
    auto a = ::asio::co_spawn(caller, line.organizer.organize(first, std::nullopt), ::asio::use_future);
    queue_request(caller);
    auto b = ::asio::co_spawn(caller, line.organizer.organize(second, std::nullopt), ::asio::use_future);
    queue_request(caller);

    REQUIRE(step_with_callers(line, caller, [&] { return ready(a); }));
    CHECK(a.get() == error::success);
    CHECK(chain.mempool_ref().contains(first->hash()));
    CHECK(line.organizer.checks_run.load() < coins + 1);
    CHECK_FALSE(chain.mempool_ref().contains(second->hash()));
    REQUIRE(step_with_callers(line, caller, [&] { return ready(b); }));
    CHECK(b.get() == error::success);
    CHECK(line.organizer.checks_run.load() == coins + 1);
    CHECK(chain.mempool_ref().contains(second->hash()));
    CHECK(line.stop_and_drain());
}

#if defined(KTH_SIGVERIFY_TURBO_BATCH) && ! defined(__EMSCRIPTEN__)
namespace {

// The stepped executor runs on this thread. Count signatures recorded by
// the real interpreter, before verification closes the collection.
struct observed_organizer : blockchain::transaction_organizer {
    using blockchain::transaction_organizer::transaction_organizer;
    mutable size_t largest = 0;
    mutable std::vector<uint32_t> batched;

    std::expected<size_t, code> run_script_check(blockchain::script_check const& check,
        domain::script_flags_t flags) const override {
        auto const before = secp256k1_turbo::deferred::pending();
        auto result = blockchain::transaction_organizer::run_script_check(check, flags);
        auto const pending = secp256k1_turbo::deferred::pending();
        largest = std::max(largest, pending);
        if (pending > before) {
            batched.push_back(check.tx->inputs()[check.input].previous_output().index());
        }
        return result;
    }
};

} // namespace

TEST_CASE("a lone pair of inputs runs inline with bounded host preparation",
          "[mempool][admission][window][signature_batch][small]") {
    admission_chain built("line_lone_pair", trunk_len);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const fan = spend_outputs(built.trunk.front().transactions().front(), {0}, 2, 2 * fee, flags, std::nullopt);
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(shared(fan)); }) == error::success);
    auto const spend = shared(spend_outputs(fan, {0, 1}, 1, 2 * fee, flags, std::nullopt));
    // Simulate admission before any block worker configures the backend.
    auto const previous = secp256k1_turbo::host_threads();
    secp256k1_turbo::set_host_threads(0);
    stepped_line_of<observed_organizer, 1> line(chain);
    auto const configured = secp256k1_turbo::host_threads();
    secp256k1_turbo::set_host_threads(previous);
    auto reply = ::asio::co_spawn(line.context, line.organizer.organize(spend), ::asio::use_future);
    REQUIRE(line.step_until([&] { return ready(reply); }));
    CHECK(reply.get() == error::success);
    CHECK(chain.mempool_ref().contains(spend->hash()));
    CHECK(line.organizer.batched.empty());
    CHECK(configured == 1);
    CHECK(line.stop_and_drain());
}

TEST_CASE("admission attributes invalid batched signatures to their own transactions",
          "[mempool][admission][window][signature_batch]") {
    admission_chain built("line_mixed_signatures", trunk_len, true, 1024);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const fan = spend_outputs(built.trunk.front().transactions().front(), {0}, 16, 16 * fee, flags, std::nullopt);
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(shared(fan)); }) == error::success);
    stepped_line_of<observed_organizer, 8> line(chain);
    ::asio::io_context caller;
    std::vector<transaction_const_ptr> txs;
    std::vector<std::future<code>> replies;
    std::vector<size_t> answered;
    for (uint32_t i = 0; i < 16; ++i) {
        auto const forged = (i == 9 || i == 13) ? std::optional<size_t>{0} : std::nullopt;
        // One valid signature belongs to a transaction that will fail the
        // local size policy after verification. Another fails both checks.
        auto const outputs = (i == 11 || i == 13) ? 40u : 1u;
        txs.push_back(shared(spend_outputs(fan, {i}, outputs, outputs * fee, flags, forged)));
        replies.push_back(::asio::co_spawn(caller, organize_noting(line.organizer, txs.back(), answered, i),
            ::asio::use_future));
        queue_request(caller);
    }
    REQUIRE(step_with_callers(line, caller, [&] { return answered.size() == replies.size(); }));
    CHECK(line.organizer.largest >= 8);
    for (auto index : {9u, 11u, 13u}) {
        CHECK(std::ranges::contains(line.organizer.batched, index));
    }
    CHECK_FALSE(secp256k1_turbo::deferred::active());
    for (size_t i = 0; i < replies.size(); ++i) {
        CAPTURE(i);
        CHECK(answered[i] == i);
        bool const forged = i == 9 || i == 13;
        auto const expected = forged ? bad_signature
            : i == 11 ? error::standardness_transaction_size : error::success;
        CHECK(replies[i].get() == expected);
        CHECK(chain.mempool_ref().contains(txs[i]->hash()) == (expected == error::success));
    }
    CHECK(line.stop_and_drain());
}

// With all parts queued before the verifiers run, the default CUDA threshold
// can be reached without ever waiting to fill a batch. CPU-only runs check
// the same count and admission result.
TEST_CASE("admission verifies a device-sized batch before reporting the signature count",
          "[mempool][admission][window][signature_batch]") {
    admission_chain built("line_device_batch", trunk_len);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    constexpr uint32_t coins = 1024;
    auto const fan = spend_outputs(built.trunk.front().transactions().front(), {0}, coins,
        coins * fee, flags, std::nullopt);
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(shared(fan)); }) == error::success);
    std::vector<uint32_t> all;
    for (uint32_t i = 0; i < coins; ++i) {
        all.push_back(i);
    }
    stepped_line_of<observed_organizer, 8> line(chain);
    auto const bad = shared(spend_outputs(fan, all, 1, coins * fee, flags, 700));
    auto refused = ::asio::co_spawn(line.context, line.organizer.organize(bad), ::asio::use_future);
    REQUIRE(line.step_until([&] { return ready(refused); }));
    CHECK(refused.get() == bad_signature);
    CHECK_FALSE(chain.mempool_ref().contains(bad->hash()));
    CHECK(std::ranges::contains(line.organizer.batched, 700u));
    CHECK_FALSE(secp256k1_turbo::deferred::active());

    line.organizer.largest = 0;
    auto const tx = shared(spend_outputs(fan, all, 1, coins * fee, flags, std::nullopt));
    auto reply = ::asio::co_spawn(line.context, line.organizer.organize(tx), ::asio::use_future);
    REQUIRE(line.step_until([&] { return ready(reply); }));
    REQUIRE(reply.get() == error::success);
    auto const minimum = secp256k1_turbo::gpu_min_batch() <= coins ? 512u : 64u;
    CHECK(line.organizer.largest >= minimum);
    CHECK_FALSE(secp256k1_turbo::deferred::active());
    auto const entry = chain.mempool_ref().entry(tx->hash());
    REQUIRE(entry);
    CHECK(entry->sigchecks == coins);
    CHECK(line.stop_and_drain());
}
#endif

TEST_CASE("admission holds a duplicate or child while its predecessor is still being verified",
          "[mempool][admission][line][window]") {
    bool const duplicate = GENERATE(true, false);
    admission_chain built("line_pending_dependency", trunk_len);
    auto& chain = built.chain();
    auto const first = shared(built.matured_spend(fee));
    // Distinct storage even for a duplicate, so we can observe whether the
    // second request has already populated its own previous output.
    auto const next = duplicate ? shared(*first) : shared(test::spend_p2pkh(*first, 0,
        first->outputs()[0].value() - fee, chain.chain_settings().enabled_flags()));
    REQUIRE((first->hash() == next->hash()) == duplicate);
    forget_sequencing(first);
    forget_sequencing(next);
    stepped_line line(chain);
    ::asio::io_context caller;
    std::vector<size_t> answered;
    auto a = ::asio::co_spawn(caller, organize_noting(line.organizer, first, answered, 1), ::asio::use_future);
    queue_request(caller);
    auto b = ::asio::co_spawn(caller, organize_noting(line.organizer, next, answered, 2), ::asio::use_future);
    queue_request(caller);
    REQUIRE(line.step_until([&] { return sequenced(first); }));
    CHECK_FALSE(sequenced(next));
    CHECK_FALSE(chain.mempool_ref().contains(first->hash()));
    REQUIRE(step_with_callers(line, caller, [&] { return ready(a) && ready(b); }));
    CHECK(a.get() == error::success);
    CHECK(b.get() == (duplicate ? error::double_spend_mempool : error::success));
    CHECK(answered == std::vector<size_t>{1, 2});
    CHECK(chain.mempool_ref().contains(first->hash()));
    CHECK(chain.mempool_ref().contains(next->hash()));
    CHECK(chain.mempool_ref().size() == (duplicate ? 1u : 2u));
    CHECK(line.stop_and_drain());
}

TEST_CASE("a block spending an in-flight input forces the whole pending prefix to revalidate",
          "[mempool][admission][line][window][snapshot]") {
    admission_chain built("line_pending_tip", trunk_len + 1);
    auto& chain = built.chain();
    auto const first = shared(built.matured_spend(fee));
    auto const& coin = built.trunk[1].transactions().front();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const second = shared(test::spend_p2pkh(coin, 0, coin.outputs()[0].value() - fee, flags));
    auto const rival = test::spend_p2pkh(coin, 0, coin.outputs()[0].value() - 2 * fee, flags);
    stepped_line_of<failing_organizer> line(chain);
    ::asio::io_context caller;
    std::vector<size_t> answered;
    forget_sequencing(first);
    forget_sequencing(second);
    auto a = ::asio::co_spawn(caller, organize_noting(line.organizer, first, answered, 1), ::asio::use_future);
    queue_request(caller);
    auto b = ::asio::co_spawn(caller, organize_noting(line.organizer, second, answered, 2), ::asio::use_future);
    queue_request(caller);
    REQUIRE(line.step_until([&] { return sequenced(first) && sequenced(second); }));
    REQUIRE(line.organizer.checks_run.load() == 0);
    REQUIRE(chain.mempool_ref().size() == 0);

    auto const height = trunk_len + 2;
    std::vector<domain::chain::block> blocks{test::mine_block(built.trunk.back().hash(), height,
        built.trunk.back().header().timestamp() + block_spacing, 0, {rival}, 2 * fee)};
    REQUIRE(built.fixture.organizer().add_headers(headers_of(blocks)).headers_added == 1);
    persist_headers(built.fixture, blocks, height);
    connect_bodies(built.fixture, blocks, height);

    REQUIRE(step_with_callers(line, caller, [&] { return ready(a) && ready(b); }));
    CHECK(a.get() == error::success);
    CHECK(b.get() == error::missing_previous_output);
    CHECK(answered == std::vector<size_t>{1, 2});
    CHECK(chain.mempool_ref().contains(first->hash()));
    CHECK_FALSE(chain.mempool_ref().contains(second->hash()));
    CHECK(line.stop_and_drain());
}

TEST_CASE("a parent and its child queued together are both admitted", "[mempool][admission][line]") {
    admission_chain built("line_parent_child", trunk_len, true, 1'000'000, one_chain_thread);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();

    auto const parent = shared(built.matured_spend(fee));
    auto const child = shared(test::spend_p2pkh(*parent, 0, parent->outputs()[0].value() - fee, flags));
    auto const grandchild = shared(test::spend_p2pkh(*child, 0, child->outputs()[0].value() - fee, flags));

    ::asio::io_context caller;
    std::vector<std::future<code>> answers;
    {
        held_chain_thread held(chain);
        for (auto const& tx : {parent, child, grandchild}) {
            answers.push_back(::asio::co_spawn(caller, chain.submit_transaction(tx), ::asio::use_future));
            queue_request(caller);
        }
    }
    caller.restart();
    caller.run();

    for (auto& answer : answers) {
        REQUIRE(ready(answer));
        CHECK(answer.get() == error::success);
    }
    CHECK(chain.mempool_ref().contains(parent->hash()));
    CHECK(chain.mempool_ref().contains(child->hash()));
    CHECK(chain.mempool_ref().contains(grandchild->hash()));
}

TEST_CASE("of two transactions spending one output queued together, the first is admitted and the other refused",
          "[mempool][admission][line]") {
    admission_chain built("line_double_spend", trunk_len, true, 1'000'000, one_chain_thread);
    auto& chain = built.chain();

    auto const first = shared(built.matured_spend(fee));
    auto const second = shared(built.matured_spend(2 * fee));
    REQUIRE(first->hash() != second->hash());

    ::asio::io_context caller;
    std::future<code> first_answer;
    std::future<code> second_answer;
    {
        held_chain_thread held(chain);
        first_answer = ::asio::co_spawn(caller, chain.submit_transaction(first), ::asio::use_future);
        queue_request(caller);
        second_answer = ::asio::co_spawn(caller, chain.submit_transaction(second), ::asio::use_future);
        queue_request(caller);
    }
    caller.restart();
    caller.run();

    REQUIRE(ready(first_answer));
    REQUIRE(ready(second_answer));
    CHECK(first_answer.get() == error::success);
    CHECK(second_answer.get() == error::double_spend_mempool);
    CHECK(chain.mempool_ref().contains(first->hash()));
    CHECK_FALSE(chain.mempool_ref().contains(second->hash()));
    CHECK(chain.mempool_ref().size() == 1);
}

// A test of acceptance answers for the pool as the transactions before it in
// the lot leave it, as if they had come one by one.
TEST_CASE("testing acceptance in a lot sees what the lot admitted before it", "[mempool][admission][line]") {
    admission_chain built("line_test_accept", trunk_len, true, 1'000'000, one_chain_thread);
    auto& chain = built.chain();

    auto const first = shared(built.matured_spend(fee));
    auto const rival = shared(built.matured_spend(2 * fee));

    ::asio::io_context caller;
    std::future<code> admitted;
    std::future<std::expected<size_t, code>> tested;
    {
        held_chain_thread held(chain);
        admitted = ::asio::co_spawn(caller, chain.submit_transaction(first), ::asio::use_future);
        queue_request(caller);
        tested = ::asio::co_spawn(caller, chain.test_accept(rival), ::asio::use_future);
        queue_request(caller);
    }
    caller.restart();
    caller.run();

    REQUIRE(ready(admitted));
    REQUIRE(ready(tested));
    CHECK(admitted.get() == error::success);
    auto const answer = tested.get();
    REQUIRE_FALSE(answer.has_value());
    CHECK(answer.error() == error::double_spend_mempool);
}

// The pool holds a spender of an output, and an admission queued first evicts
// it: a test of another spender queued behind is judged without it.
TEST_CASE("testing acceptance in a lot is judged after what the admissions before it evict",
          "[mempool][admission][line][limit]") {
    admission_chain built("line_test_accept_evicted", trunk_len + 10, true, 1'000'000,
        [](blockchain::settings& settings) {
            settings.cores = 1;
            settings.mempool_max_mb = 1;
        });
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const coinbase = [&](size_t block) -> domain::chain::transaction const& {
        return built.trunk[block].transactions().front();
    };

    // The cheapest of the pool, and so the one a full pool evicts.
    auto const cheapest = fan_out(coinbase(7), 1, 1, flags);
    REQUIRE(run_on_chain(chain, [&chain, cheapest] { return chain.submit_transaction(cheapest); }) == error::success);
    fill_pool(built, 3);
    REQUIRE(chain.mempool_ref().contains(cheapest->hash()));

    auto const paying = fan_out(coinbase(9), 1, 10, flags);
    // It does not fit: admitting it evicts.
    REQUIRE(chain.mempool_usage() + usage_of(paying, 10) > chain.chain_settings().mempool_limit_bytes());
    // Spends the output the cheapest one spends.
    auto const rival = fan_out(coinbase(7), 1, 12, flags);
    REQUIRE(rival->hash() != cheapest->hash());

    ::asio::io_context caller;
    std::future<code> admitted;
    std::future<std::expected<size_t, code>> tested;
    {
        held_chain_thread held(chain);
        admitted = ::asio::co_spawn(caller, chain.submit_transaction(paying), ::asio::use_future);
        queue_request(caller);
        tested = ::asio::co_spawn(caller, chain.test_accept(rival), ::asio::use_future);
        queue_request(caller);
    }
    caller.restart();
    caller.run();

    REQUIRE(ready(admitted));
    REQUIRE(ready(tested));
    CHECK(admitted.get() == error::success);
    REQUIRE_FALSE(chain.mempool_ref().contains(cheapest->hash()));
    CHECK(tested.get().has_value());
}

// A validation is judged like a test: against the pool as the admissions
// queued before it leave it. A parent one of them evicts is not there to spend.
TEST_CASE("validating in a lot is judged after what the admissions before it evict",
          "[mempool][admission][line][limit]") {
    admission_chain built("line_validate_evicted", trunk_len + 10, true, 1'000'000,
        [](blockchain::settings& settings) {
            settings.cores = 1;
            settings.mempool_max_mb = 1;
        });
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const coinbase = [&](size_t block) -> domain::chain::transaction const& {
        return built.trunk[block].transactions().front();
    };

    // The cheapest of the pool, and so the one a full pool evicts.
    auto const cheapest = fan_out(coinbase(7), 1, 1, flags);
    REQUIRE(run_on_chain(chain, [&chain, cheapest] { return chain.submit_transaction(cheapest); }) == error::success);
    fill_pool(built, 3);
    REQUIRE(chain.mempool_ref().contains(cheapest->hash()));

    auto const paying = fan_out(coinbase(9), 1, 10, flags);
    // It does not fit: admitting it evicts.
    REQUIRE(chain.mempool_usage() + usage_of(paying, 10) > chain.chain_settings().mempool_limit_bytes());
    // Spends the output of the cheapest one.
    auto const child = fan_out(*cheapest, 1, 12, flags);
    REQUIRE(run_on_chain(chain, [&chain, child] { return chain.transaction_validate(child); }) == error::success);

    ::asio::io_context caller;
    std::future<code> admitted;
    std::future<code> validated;
    {
        held_chain_thread held(chain);
        admitted = ::asio::co_spawn(caller, chain.submit_transaction(paying), ::asio::use_future);
        queue_request(caller);
        validated = ::asio::co_spawn(caller, chain.transaction_validate(child), ::asio::use_future);
        queue_request(caller);
    }
    caller.restart();
    caller.run();

    REQUIRE(ready(admitted));
    REQUIRE(ready(validated));
    CHECK(admitted.get() == error::success);
    REQUIRE_FALSE(chain.mempool_ref().contains(cheapest->hash()));
    CHECK(validated.get() == error::missing_previous_output);
}

// A request refused before its scripts keeps its place: its answer does not
// overtake the answer of a transaction queued before it.
TEST_CASE("a request refused while sequencing is answered after the ones queued before it",
          "[mempool][admission][line]") {
    admission_chain built("line_refused_order", trunk_len);
    auto& chain = built.chain();
    auto const valid = shared(built.matured_spend(fee));
    stepped_line line(chain);

    ::asio::io_context caller;
    std::vector<size_t> answered;
    auto first = ::asio::co_spawn(caller, organize_noting(line.organizer, valid, answered, 1), ::asio::use_future);
    queue_request(caller);
    auto second = ::asio::co_spawn(caller, organize_noting(line.organizer, orphan_transaction(1), answered, 2),
        ::asio::use_future);
    queue_request(caller);

    REQUIRE(step_with_callers(line, caller, [&] { return ready(second); }));
    REQUIRE(ready(first));
    CHECK(answered == std::vector<size_t>{1, 2});
    CHECK(first.get() == error::success);
    CHECK(second.get() != error::success);
    CHECK(line.stop_and_drain());
}

TEST_CASE("valid requests on both sides of a long run of refusals complete", "[mempool][admission][line]") {
    admission_chain built("line_refused_run", trunk_len + 1);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const valid = shared(built.matured_spend(fee));
    auto const& later_coinbase = built.trunk[1].transactions().front();
    auto const later = shared(test::spend_p2pkh(later_coinbase, 0, later_coinbase.outputs()[0].value() - fee, flags));
    stepped_line line(chain);

    constexpr size_t refused = blockchain::admission_window_max_transactions - 1;
    ::asio::io_context caller;
    std::vector<std::future<code>> answers;
    auto const queue = [&](transaction_const_ptr const& tx) {
        answers.push_back(::asio::co_spawn(caller, line.organizer.organize(tx, std::nullopt), ::asio::use_future));
        queue_request(caller);
    };
    queue(valid);
    for (size_t at = 0; at < refused; ++at) {
        queue(orphan_transaction(uint32_t(at)));
    }
    queue(later);

    REQUIRE(step_with_callers(line, caller, [&] {
        return std::ranges::all_of(answers, [](auto& answer) { return ready(answer); }); }));
    CHECK(answers.front().get() == error::success);
    for (size_t i = 1; i <= refused; ++i) {
        REQUIRE(answers[i].get() == error::missing_previous_output);
    }
    CHECK(answers.back().get() == error::success);
    CHECK(line.stop_and_drain());
}

// An admission that goes back because a block arrived is still ahead of the
// test queued behind it: the test answers for the pool with it admitted.
TEST_CASE("testing acceptance waits for an admission before it that goes back for a new block",
          "[mempool][admission][line][snapshot]") {
    admission_chain built("line_test_accept_retry", trunk_len);
    auto& chain = built.chain();
    auto const first = shared(built.matured_spend(fee));
    auto const rival = shared(built.matured_spend(2 * fee));
    stepped_line line(chain);

    ::asio::io_context caller;
    auto admitted = ::asio::co_spawn(caller, line.organizer.organize(first, std::nullopt), ::asio::use_future);
    queue_request(caller);
    auto tested = ::asio::co_spawn(caller, line.organizer.test_accept(rival), ::asio::use_future);
    queue_request(caller);

    forget_sequencing(first);
    REQUIRE(line.step_until([&] { return sequenced(first); }));
    REQUIRE_FALSE(ready(admitted));

    auto const block = test::mine_block(built.trunk.back().hash(), trunk_len + 1,
        built.trunk.back().header().timestamp() + block_spacing, 0, {}, 0);
    std::vector<domain::chain::block> blocks{block};
    REQUIRE(built.fixture.organizer().add_headers(headers_of(blocks)).headers_added == 1);
    persist_headers(built.fixture, blocks, trunk_len + 1);
    connect_bodies(built.fixture, blocks, trunk_len + 1);

    REQUIRE(step_with_callers(line, caller, [&] { return ready(admitted) && ready(tested); }));
    CHECK(admitted.get() == error::success);
    auto const answer = tested.get();
    REQUIRE_FALSE(answer.has_value());
    CHECK(answer.error() == error::double_spend_mempool);
    CHECK(line.stop_and_drain());
}

// A second block that arrives while the admission is validated again ends it
// as stale. The requests behind it still go back: the chain moved under what
// the lot worked out for them.
TEST_CASE("a request behind an admission that a second block ends as stale is judged again",
          "[mempool][admission][line][snapshot]") {
    admission_chain built("line_refused_second_block", trunk_len);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const first = shared(built.matured_spend(fee));
    // Its coinbase matures with the second block from here.
    auto const& later_coinbase = built.trunk[2].transactions().front();
    auto const maturing = shared(test::spend_p2pkh(later_coinbase, 0, later_coinbase.outputs()[0].value() - fee,
        flags));
    stepped_line line(chain);

    ::asio::io_context caller;
    std::vector<size_t> answered;
    auto admitted = ::asio::co_spawn(caller, organize_noting(line.organizer, first, answered, 1), ::asio::use_future);
    queue_request(caller);
    auto behind = ::asio::co_spawn(caller, organize_noting(line.organizer, maturing, answered, 2), ::asio::use_future);
    queue_request(caller);

    auto const connect_next = [&](uint32_t height) {
        auto const block = test::mine_block(built.trunk.back().hash(), height,
            built.trunk.back().header().timestamp() + block_spacing, 0, {}, 0);
        std::vector<domain::chain::block> blocks{block};
        REQUIRE(built.fixture.organizer().add_headers(headers_of(blocks)).headers_added == 1);
        persist_headers(built.fixture, blocks, height);
        connect_bodies(built.fixture, blocks, height);
        built.trunk.push_back(block);
    };
    // Each block arrives with the lot sequenced and not yet admitted.
    for (uint32_t height = trunk_len + 1; height <= trunk_len + 2; ++height) {
        forget_sequencing(first);
        REQUIRE(line.step_until([&] { return sequenced(first); }));
        caller.restart();
        caller.poll();
        REQUIRE_FALSE(ready(admitted));
        REQUIRE_FALSE(ready(behind));
        connect_next(height);
    }

    REQUIRE(step_with_callers(line, caller, [&] { return ready(admitted) && ready(behind); }));
    CHECK(admitted.get() == error::stale_chain);
    CHECK(behind.get() == error::success);
    CHECK(answered == std::vector<size_t>{1, 2});
    CHECK(line.stop_and_drain());
}

// A refused request can become valid while waiting for the preceding script.
// A bad signature takes the error path and never reaches the commit check.
TEST_CASE("a queued refusal is rechecked when its coinbase matures behind pending scripts",
          "[mempool][admission][line][snapshot]") {
    bool const forged = GENERATE(false, true);
    CAPTURE(forged);
    admission_chain built("line_refused_retry", trunk_len);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const first = forged
        ? shared(spend_outputs(built.trunk.front().transactions().front(), {0}, 1, fee, flags, 0))
        : shared(built.matured_spend(fee));
    // Its coinbase matures with the next block.
    auto const& next_coinbase = built.trunk[1].transactions().front();
    auto const maturing = shared(test::spend_p2pkh(next_coinbase, 0, next_coinbase.outputs()[0].value() - fee, flags));
    stepped_line line(chain);

    ::asio::io_context caller;
    std::vector<size_t> answered;
    auto admitted = ::asio::co_spawn(caller, organize_noting(line.organizer, first, answered, 1), ::asio::use_future);
    queue_request(caller);
    auto behind = ::asio::co_spawn(caller, organize_noting(line.organizer, maturing, answered, 2), ::asio::use_future);
    queue_request(caller);

    forget_sequencing(first);
    REQUIRE(line.step_until([&] { return sequenced(first); }));
    caller.restart();
    caller.poll();
    REQUIRE_FALSE(ready(admitted));
    REQUIRE_FALSE(ready(behind));

    auto const block = test::mine_block(built.trunk.back().hash(), trunk_len + 1,
        built.trunk.back().header().timestamp() + block_spacing, 0, {}, 0);
    std::vector<domain::chain::block> blocks{block};
    REQUIRE(built.fixture.organizer().add_headers(headers_of(blocks)).headers_added == 1);
    persist_headers(built.fixture, blocks, trunk_len + 1);
    connect_bodies(built.fixture, blocks, trunk_len + 1);

    REQUIRE(step_with_callers(line, caller, [&] { return ready(admitted) && ready(behind); }));
    CHECK(admitted.get() == (forged ? bad_signature : error::success));
    CHECK(chain.mempool_ref().contains(maturing->hash()));
    CHECK(behind.get() == error::success);
    CHECK(answered == std::vector<size_t>{1, 2});
    CHECK(line.stop_and_drain());
}

namespace {

// A transaction of `coins` inputs is verified whole however its script checks
// are cut into parts: a bad signature anywhere refuses it, and a good one
// counts every check.
void verify_many_inputs(admission_chain& built, size_t coins) {
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();

    // A fee that grows with the transaction: each input adds its size.
    auto const verifiers = chain.thread_pool().size();
    CAPTURE(coins, verifiers, blockchain::admission_part_size(coins, verifiers));

    auto const& coinbase = built.trunk.front().transactions().front();
    auto const fan = spend_outputs(coinbase, {0}, coins, coins * fee, flags, std::nullopt);
    REQUIRE(run_on_chain(chain, [&chain, &fan] { return chain.submit_transaction(shared(fan)); }) == error::success);

    std::vector<uint32_t> all;
    for (uint32_t coin = 0; coin < coins; ++coin) {
        all.push_back(coin);
    }

    // One bad signature, wherever it falls among the parts, refuses it.
    for (size_t const forged : {size_t(0), size_t(17), coins / 2, coins - 1}) {
        CAPTURE(forged);
        auto const bad = shared(spend_outputs(fan, all, 1, coins * fee, flags, forged));
        CHECK(run_on_chain(chain, [&chain, bad] { return chain.submit_transaction(bad); }) == bad_signature);
        CHECK_FALSE(chain.mempool_ref().contains(bad->hash()));
        auto const tested = test_accept_on_chain(chain, bad);
        REQUIRE_FALSE(tested.has_value());
        CHECK(tested.error() == bad_signature);
    }

    auto const good = shared(spend_outputs(fan, all, 1, coins * fee, flags, std::nullopt));
    auto const tested = test_accept_on_chain(chain, good);
    REQUIRE(tested.has_value());
    CHECK(*tested == coins);
    CHECK(run_on_chain(chain, [&chain, good] { return chain.transaction_validate(good); }) == error::success);
    CHECK_FALSE(chain.mempool_ref().contains(good->hash()));
    CHECK(run_on_chain(chain, [&chain, good] { return chain.submit_transaction(good); }) == error::success);
    CHECK(chain.mempool_ref().contains(good->hash()));
}

} // namespace

TEST_CASE("a transaction with more inputs than one verifier takes is verified whole",
          "[mempool][admission][line]") {
    // On a machine with several cores the forty checks go out in several parts.
    admission_chain built("line_many_inputs", trunk_len);
    verify_many_inputs(built, 40);
}

TEST_CASE("a transaction whose checks are cut into two parts is verified whole", "[mempool][admission][line]") {
    // A line of two verifiers whatever the machine: two parts of twenty.
    admission_chain built("line_two_verifiers", trunk_len);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    constexpr size_t coins = 40;
    REQUIRE(blockchain::admission_part_size(coins, stepped_line::verifiers) * 2 == coins);

    auto const& coinbase = built.trunk.front().transactions().front();
    auto const fan = spend_outputs(coinbase, {0}, coins, coins * fee, flags, std::nullopt);
    REQUIRE(run_on_chain(chain, [&chain, &fan] { return chain.submit_transaction(shared(fan)); }) == error::success);
    std::vector<uint32_t> all;
    for (uint32_t coin = 0; coin < coins; ++coin) {
        all.push_back(coin);
    }

    stepped_line line(chain);
    // A bad signature in either part refuses it.
    for (size_t const forged : {size_t(0), coins / 2 - 1, coins / 2, coins - 1}) {
        CAPTURE(forged);
        auto const bad = shared(spend_outputs(fan, all, 1, coins * fee, flags, forged));
        auto refused = ::asio::co_spawn(line.context, line.organizer.organize(bad, std::nullopt), ::asio::use_future);
        REQUIRE(line.step_until([&] { return ready(refused); }));
        CHECK(refused.get() == bad_signature);
        CHECK_FALSE(chain.mempool_ref().contains(bad->hash()));
    }
    auto const good = shared(spend_outputs(fan, all, 1, coins * fee, flags, std::nullopt));
    auto admitted = ::asio::co_spawn(line.context, line.organizer.organize(good, std::nullopt), ::asio::use_future);
    REQUIRE(line.step_until([&] { return ready(admitted); }));
    CHECK(admitted.get() == error::success);
    CHECK(chain.mempool_ref().contains(good->hash()));
    CHECK(line.stop_and_drain());
}

TEST_CASE("a transaction with more inputs than the verifiers take in one round is verified whole",
          "[mempool][admission][line]") {
    // One verifier and parts of at most the maximum: the checks go out in
    // three rounds, the last one short.
    admission_chain built("line_many_rounds", trunk_len, true, 1'000'000, one_chain_thread);
    constexpr size_t coins = 2 * blockchain::admission_part_max_checks + 22;
    REQUIRE(built.chain().thread_pool().size() == 1);
    REQUIRE(blockchain::admission_part_size(coins, 1) == blockchain::admission_part_max_checks);
    verify_many_inputs(built, coins);
}

// More requests than the line holds, none of them taken: the chain's thread
// is held from before the first until after the stop. Those in the channel,
// the one already handed to the owner and those still waiting for a place are
// all answered, and by the stop itself, since the line never runs again.
TEST_CASE("stopping answers every queued request service_stopped", "[mempool][admission][line][stop]") {
    admission_chain built("line_stop_queued", trunk_len, true, 1'000'000, one_chain_thread);
    auto& chain = built.chain();
    constexpr size_t requests = blockchain::admission_request_capacity + 8;

    ::asio::io_context caller;
    std::vector<std::future<code>> answers;
    std::future<std::expected<size_t, code>> tested;
    held_chain_thread held(chain);
    for (size_t at = 0; at < requests; ++at) {
        auto const tx = orphan_transaction(uint32_t(at));
        answers.push_back(::asio::co_spawn(caller,
            at % 2 == 0 ? chain.submit_transaction(tx) : chain.transaction_validate(tx), ::asio::use_future));
    }
    tested = ::asio::co_spawn(caller, chain.test_accept(orphan_transaction(uint32_t(requests))), ::asio::use_future);
    caller.poll();
    for (auto& answer : answers) {
        REQUIRE_FALSE(ready(answer));
    }

    REQUIRE(chain.stop());
    // The stop has already woken every waiter; nothing else is needed.
    caller.poll();
    held.release();

    size_t stopped = 0;
    for (auto& answer : answers) {
        REQUIRE(ready(answer));
        stopped += answer.get() == error::service_stopped ? 1 : 0;
    }
    CHECK(stopped == requests);
    REQUIRE(ready(tested));
    auto const answer = tested.get();
    REQUIRE_FALSE(answer.has_value());
    CHECK(answer.error() == error::service_stopped);

    // And a request made after the stop is refused at once.
    auto late = ::asio::co_spawn(caller, chain.submit_transaction(orphan_transaction(0xffff)), ::asio::use_future);
    caller.restart();
    caller.poll();
    REQUIRE(ready(late));
    CHECK(late.get() == error::service_stopped);
}

TEST_CASE("stopping while a lot is with the verifiers answers it service_stopped and ends the line",
          "[mempool][admission][line][stop]") {
    admission_chain built("line_stop_in_flight", trunk_len);
    auto& chain = built.chain();
    auto const tx = shared(built.matured_spend(fee));

    stepped_line line(chain);
    ::asio::io_context caller;
    auto answer = ::asio::co_spawn(caller, line.organizer.organize(tx, std::nullopt), ::asio::use_future);
    caller.poll();

    // The owner has sequenced it and is lending its scripts; no answer yet.
    REQUIRE(line.step_until([&] { return sequenced(tx); }));
    caller.poll();
    REQUIRE_FALSE(ready(answer));

    line.organizer.stop();
    caller.poll();
    REQUIRE(ready(answer));
    CHECK(answer.get() == error::service_stopped);

    // The verifier hands its part back, the owner lets go of the lot without
    // admitting anything, and every task of the line ends.
    CHECK(line.stop_and_drain());
    CHECK_FALSE(chain.mempool_ref().contains(tx->hash()));
}

// A script check that throws does not take its verifier or its part with it:
// the part goes back, the transaction it could not verify is answered
// operation_failed, and the line goes on.
TEST_CASE("a verifier that fails answers its transaction operation_failed and the line goes on",
          "[mempool][admission][line][failure]") {
    admission_chain built("line_verifier_fails", trunk_len + 1);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const first = shared(built.matured_spend(fee));
    auto const& other_coinbase = built.trunk[1].transactions().front();
    auto const second = shared(test::spend_p2pkh(other_coinbase, 0, other_coinbase.outputs()[0].value() - fee, flags));
    stepped_line_of<failing_organizer> line(chain);
    line.organizer.failures = 1;

    ::asio::io_context caller;
    std::vector<size_t> answered;
    auto failed = ::asio::co_spawn(caller, organize_noting(line.organizer, first, answered, 1), ::asio::use_future);
    queue_request(caller);
    auto verified = ::asio::co_spawn(caller, organize_noting(line.organizer, second, answered, 2), ::asio::use_future);
    queue_request(caller);

    REQUIRE(step_with_callers(line, caller, [&] { return ready(failed) && ready(verified); }));
    CHECK(line.organizer.failures == 0);
    CHECK(failed.get() == error::operation_failed);
    CHECK(verified.get() == error::success);
    CHECK(answered == std::vector<size_t>{1, 2});
    CHECK_FALSE(chain.mempool_ref().contains(first->hash()));

    // The line is whole: the same transaction is verified and admitted now.
    auto again = ::asio::co_spawn(caller, line.organizer.organize(first, std::nullopt), ::asio::use_future);
    queue_request(caller);
    REQUIRE(step_with_callers(line, caller, [&] { return ready(again); }));
    CHECK(again.get() == error::success);
    CHECK(line.stop_and_drain());
}

// A task of the line that ends with an exception closes admission: the
// request with the verifiers and the one still queued are both answered, later
// ones are refused at once, and every other task of the line ends.
TEST_CASE("a task of the line that ends with an exception closes admission and wakes every caller",
          "[mempool][admission][line][failure]") {
    admission_chain built("line_task_throws", trunk_len + 1);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const lent = shared(built.matured_spend(fee));
    auto const& other_coinbase = built.trunk[1].transactions().front();
    auto const queued = shared(test::spend_p2pkh(other_coinbase, 0, other_coinbase.outputs()[0].value() - fee, flags));
    stepped_line_of<failing_organizer> line(chain);

    ::asio::io_context caller;
    auto with_verifiers = ::asio::co_spawn(caller, line.organizer.organize(lent, std::nullopt), ::asio::use_future);
    queue_request(caller);
    forget_sequencing(lent);
    REQUIRE(line.step_until([&] { return sequenced(lent); }));
    // Queued once the owner is busy with the first one's lot.
    auto waiting = ::asio::co_spawn(caller, line.organizer.organize(queued, std::nullopt), ::asio::use_future);
    queue_request(caller);
    REQUIRE_FALSE(ready(with_verifiers));
    REQUIRE_FALSE(ready(waiting));

    line.organizer.line_failed(std::make_exception_ptr(std::runtime_error("forced")));
    caller.restart();
    caller.poll();
    REQUIRE(ready(with_verifiers));
    REQUIRE(ready(waiting));
    CHECK(with_verifiers.get() == error::service_stopped);
    CHECK(waiting.get() == error::service_stopped);

    auto late = ::asio::co_spawn(caller, line.organizer.organize(queued, std::nullopt), ::asio::use_future);
    caller.restart();
    caller.poll();
    REQUIRE(ready(late));
    CHECK(late.get() == error::service_stopped);

    // Nothing of the line is left waiting, and nothing was admitted.
    line.context.poll();
    line.context.poll();
    CHECK(line.context.stopped());
    CHECK_FALSE(chain.mempool_ref().contains(lent->hash()));
    CHECK_FALSE(chain.mempool_ref().contains(queued->hash()));
}

// A stop is the last time the line may use its organizer: where the executor
// outlives the chain, as in the browser, a task that resumes later would find
// it gone. A part already on its way to a verifier is not run.
TEST_CASE("after a stop no task of the line runs a script check", "[mempool][admission][line][stop]") {
    admission_chain built("line_stop_no_check", trunk_len);
    auto& chain = built.chain();
    auto const tx = shared(built.matured_spend(fee));
    stepped_line_of<failing_organizer> line(chain);

    ::asio::io_context caller;
    auto answer = ::asio::co_spawn(caller, line.organizer.organize(tx, std::nullopt), ::asio::use_future);
    queue_request(caller);
    forget_sequencing(tx);
    REQUIRE(line.step_until([&] { return sequenced(tx); }));
    REQUIRE(line.organizer.checks_run == 0);

    CHECK(line.stop_and_drain());
    CHECK(line.organizer.checks_run == 0);
    caller.restart();
    caller.poll();
    REQUIRE(ready(answer));
    CHECK(answer.get() == error::service_stopped);
    CHECK_FALSE(chain.mempool_ref().contains(tx->hash()));
}

// Counts what the node logs as critical while it is installed: a task of the
// line that ends with an exception is written down there.
struct critical_count_sink : spdlog::sinks::base_sink<std::mutex> {
    std::atomic<size_t> count{0};

protected:
    void sink_it_(spdlog::details::log_msg const& message) override {
        if (message.level == spdlog::level::critical) {
            ++count;
        }
    }

    void flush_() override {}
};

struct critical_count_log {
    std::shared_ptr<critical_count_sink> sink{std::make_shared<critical_count_sink>()};
    std::shared_ptr<spdlog::logger> previous{spdlog::default_logger()};

    critical_count_log() {
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("critical_count", sink));
    }

    ~critical_count_log() {
        spdlog::set_default_logger(previous);
    }

    critical_count_log(critical_count_log const&) = delete;
    critical_count_log& operator=(critical_count_log const&) = delete;
};

// Where the executor outlives the organizer, the tasks of the line may still
// be waiting to start when the organizer goes. They must end without touching
// it: one that reaches for a channel of the organizer ends with an exception
// here, or is caught by a sanitizer build.
TEST_CASE("a task of the line that starts after its organizer is gone ends at once",
          "[mempool][admission][line][stop]") {
    admission_chain built("line_start_after_gone", trunk_len);
    auto& chain = built.chain();

    ::asio::io_context context;
    prioritized_mutex mutex;
    auto organizer = std::make_unique<blockchain::transaction_organizer>(mutex, context.get_executor(),
        size_t(2), chain.thread_pool(), chain, chain.chain_settings());
    REQUIRE(organizer->start());
    organizer.reset();

    critical_count_log log;
    context.poll();
    CHECK(context.stopped());
    CHECK(log.sink->count == 0);
}

// The owner took the request and worked on it: a caller that leaves while it
// goes back for a new block does not undo that.
TEST_CASE("a caller cancelled while its admission goes back for a new block does not stop it",
          "[mempool][admission][line][cancel]") {
    admission_chain built("line_cancel_going_back", trunk_len);
    auto& chain = built.chain();
    auto const tx = shared(built.matured_spend(fee));
    stepped_line line(chain);

    ::asio::io_context caller;
    ::asio::cancellation_signal cancel;
    auto answer = ::asio::co_spawn(caller, line.organizer.organize(tx, std::nullopt),
        ::asio::bind_cancellation_slot(cancel.slot(), ::asio::use_future));
    queue_request(caller);
    forget_sequencing(tx);
    REQUIRE(line.step_until([&] { return sequenced(tx); }));

    auto const block = test::mine_block(built.trunk.back().hash(), trunk_len + 1,
        built.trunk.back().header().timestamp() + block_spacing, 0, {}, 0);
    std::vector<domain::chain::block> blocks{block};
    REQUIRE(built.fixture.organizer().add_headers(headers_of(blocks)).headers_added == 1);
    persist_headers(built.fixture, blocks, trunk_len + 1);
    connect_bodies(built.fixture, blocks, trunk_len + 1);

    // The owner finds the chain moved and sends the admission back.
    forget_sequencing(tx);
    cancel.emit(::asio::cancellation_type::terminal);
    caller.restart();
    caller.poll();
    REQUIRE(ready(answer));
    CHECK(answer.get() == ::asio::error::operation_aborted);

    REQUIRE(line.step_until([&] { return chain.mempool_ref().contains(tx->hash()); }));
    CHECK(line.stop_and_drain());
}

// A validation or a test answers for the chain as it is when it answers: a
// block that arrives while its scripts run sends it back, like an admission.
TEST_CASE("a dry run is judged again when a block arrives while its scripts run",
          "[mempool][admission][line][snapshot]") {
    bool const testing = GENERATE(false, true);
    admission_chain built("line_dry_run_stale", trunk_len);
    auto& chain = built.chain();
    auto const tx = shared(built.matured_spend(fee));
    // The block spends the same coinbase.
    auto const rival = built.matured_spend(2 * fee);
    REQUIRE(rival.hash() != tx->hash());
    stepped_line line(chain);

    ::asio::io_context caller;
    auto answer = ::asio::co_spawn(caller, dry_run(line.organizer, tx, testing), ::asio::use_future);
    queue_request(caller);
    forget_sequencing(tx);
    REQUIRE(line.step_until([&] { return sequenced(tx); }));
    caller.restart();
    caller.poll();
    REQUIRE_FALSE(ready(answer));

    auto const block = test::mine_block(built.trunk.back().hash(), trunk_len + 1,
        built.trunk.back().header().timestamp() + block_spacing, 0, {rival}, 2 * fee);
    std::vector<domain::chain::block> blocks{block};
    REQUIRE(built.fixture.organizer().add_headers(headers_of(blocks)).headers_added == 1);
    persist_headers(built.fixture, blocks, trunk_len + 1);
    connect_bodies(built.fixture, blocks, trunk_len + 1);

    // A test asks the chain's own thread on its way, so the line may have
    // nothing ready while that thread works.
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ( ! step_with_callers(line, caller, [&] { return ready(answer); })
            && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    REQUIRE(ready(answer));
    CHECK(answer.get() == error::missing_previous_output);
    CHECK(line.stop_and_drain());
}

TEST_CASE("a caller cancelled while its request is queued is told so and its request is dropped",
          "[mempool][admission][line][cancel]") {
    bool const validate_only = GENERATE(false, true);
    admission_chain built("line_cancel_queued", trunk_len);
    auto& chain = built.chain();
    auto const tx = shared(built.matured_spend(fee));

    // The line has not run yet: the request stays in its channel.
    stepped_line line(chain);
    ::asio::io_context caller;
    ::asio::cancellation_signal cancel;
    auto answer = ::asio::co_spawn(caller,
        validate_only ? line.organizer.transaction_validate(tx) : line.organizer.organize(tx, std::nullopt),
        ::asio::bind_cancellation_slot(cancel.slot(), ::asio::use_future));
    caller.poll();
    REQUIRE_FALSE(ready(answer));

    cancel.emit(::asio::cancellation_type::terminal);
    caller.poll();
    REQUIRE(ready(answer));
    auto const cancelled = answer.get();
    CHECK(cancelled == ::asio::error::operation_aborted);
    CHECK(cancelled != error::service_stopped);

    // The owner finds the request and drops it: the transaction is never
    // sequenced, let alone admitted.
    line.context.poll();
    CHECK_FALSE(sequenced(tx));
    CHECK_FALSE(chain.mempool_ref().contains(tx->hash()));

    // The line is intact: the same transaction, asked for again, is admitted.
    auto again = ::asio::co_spawn(line.context, line.organizer.organize(tx, std::nullopt), ::asio::use_future);
    REQUIRE(line.step_until([&] { return ready(again); }));
    CHECK(again.get() == error::success);
    CHECK(chain.mempool_ref().contains(tx->hash()));
    CHECK(line.stop_and_drain());
}

// What announcing reads: every admission in the mempool's order, its doorbell
// rung, and what left the pool no longer listed.
TEST_CASE("an admitted transaction joins the mempool's order and rings its doorbell",
          "[mempool][admission][tx_announcement]") {
    admission_chain built("mempool_admission_order", trunk_len);
    auto& chain = built.chain();
    auto& events = chain.mempool_admission_events();
    auto const rung = [&] {
        std::error_code ec;
        return bool(events.try_receive(ec));
    };
    auto const admitted_after = [&](uint64_t after) {
        return ::asio::co_spawn(chain.executor(), chain.mempool_admitted_after(after, 10),
            ::asio::use_future).get();
    };
    auto const last = [&] {
        return ::asio::co_spawn(chain.executor(), chain.mempool_last_admission(), ::asio::use_future).get();
    };
    CHECK(last() == 0u);
    CHECK_FALSE(rung());

    auto const pooled = std::make_shared<domain::message::transaction>(built.matured_spend(1000));
    // Validation alone admits nothing and rings nothing.
    REQUIRE(run_on_chain(chain, [&] { return chain.transaction_validate(pooled); }) == error::success);
    CHECK_FALSE(rung());
    CHECK(last() == 0u);

    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(pooled); }) == error::success);
    CHECK(rung());
    auto const listed = admitted_after(0);
    CHECK(listed.last == 1u);
    REQUIRE(listed.entries.size() == 1u);
    CHECK(listed.entries[0].entry_id == 1u);
    CHECK(listed.entries[0].tx->hash() == pooled->hash());
    CHECK(admitted_after(1).entries.empty());
    auto const entry = chain.get_mempool_transaction(pooled->hash());
    REQUIRE(entry);
    CHECK(entry->entry_id == 1u);

    // Evicted: no longer listed, and the order still reaches its admission.
    REQUIRE(chain.mempool_trim(0) == 1);
    auto const after_eviction = admitted_after(0);
    CHECK(after_eviction.entries.empty());
    CHECK(after_eviction.last == 1u);
    CHECK_FALSE(chain.get_mempool_transaction(pooled->hash()));
}

namespace {

// The `tx` and `notfound` messages the peer was sent, after running `ioc`
// until both kinds arrived or `wait` passed.
struct served_transactions {
    hash_list sent;
    hash_list not_found;
};

served_transactions read_served(::asio::io_context& ioc, live_peer& peer, std::chrono::milliseconds wait) {
    served_transactions out;
    auto const deadline = std::chrono::steady_clock::now() + wait;
    while (std::chrono::steady_clock::now() < deadline && (out.sent.empty() || out.not_found.empty())) {
        ioc.restart();
        ioc.run_for(5ms);
        while (peer.client.available() > 0) {
            data_chunk more(peer.client.available());
            ::asio::read(peer.client, ::asio::buffer(more));
            peer.bytes.insert(peer.bytes.end(), more.begin(), more.end());
        }
        out = {};
        size_t at = 0;
        while (at + 24 <= peer.bytes.size()) {
            char command[13] = {};
            std::memcpy(command, peer.bytes.data() + at + 4, 12);
            uint32_t length = 0;
            std::memcpy(&length, peer.bytes.data() + at + 16, 4);
            if (at + 24 + length > peer.bytes.size()) break;
            data_chunk payload(peer.bytes.begin() + long(at + 24), peer.bytes.begin() + long(at + 24 + length));
            byte_reader reader(payload);
            auto const version = peer.session->negotiated_version();
            if (std::string(command) == domain::message::transaction::command) {
                auto parsed = domain::message::transaction::from_data(reader, version);
                REQUIRE(parsed.has_value());
                out.sent.push_back(parsed->hash());
            } else if (std::string(command) == domain::message::not_found::command) {
                auto parsed = domain::message::not_found::from_data(reader, version);
                REQUIRE(parsed.has_value());
                for (auto const& item : parsed->inventories()) {
                    out.not_found.push_back(item.hash());
                }
            }
            at += 24 + length;
        }
    }
    return out;
}

} // namespace

// A peer asks for a transaction it was announced: it is served from the pool.
// One it was not announced is not given away, pooled or not.
TEST_CASE("a peer's getdata is served the pooled transactions it was announced, and a notfound for the rest",
          "[mempool][admission][tx_announcement]") {
    using domain::message::inventory_vector;
    admission_chain built("tx_getdata", trunk_len);
    auto& chain = built.chain();
    auto const pooled = std::make_shared<domain::message::transaction>(built.matured_spend(1000));
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(pooled); }) == error::success);

    ::asio::io_context ioc;
    auto peer = connect(ioc, relay_settings(), 1);
    ::asio::co_spawn(ioc, [session = peer.session]() -> ::asio::awaitable<void> {
        (void)co_await session->run();
    }, ::asio::detached);
    peer.running = true;

    auto const unknown = hash_digest{0x42};
    auto const ask = [&] {
        auto const request = domain::message::get_data::create(inventory_vector::list{
            {inventory_vector::type_id::transaction, pooled->hash()},
            {inventory_vector::type_id::transaction, unknown}});
        REQUIRE(request.has_value());
        auto served = ::asio::co_spawn(peer.session->get_executor(),
            node::handlers::chain_data::handle_get_data(chain, *peer.session, *request), ::asio::use_future);
        auto const read = read_served(ioc, peer, 2s);
        CHECK(served.wait_for(0s) == std::future_status::ready);
        peer.bytes.clear();
        return read;
    };

    SECTION("not announced to it: not given away") {
        auto const read = ask();
        CHECK(read.sent.empty());
        CHECK(read.not_found == hash_list{pooled->hash(), unknown});
    }
    SECTION("announced by it, not to it: not given away") {
        // The peer's own inv, as its read loop records it: known to the peer,
        // which tells the node nothing it may serve.
        peer.session->tx_inventory().add_known(pooled->hash());
        auto const read = ask();
        CHECK(read.sent.empty());
        CHECK(read.not_found == hash_list{pooled->hash(), unknown});
    }
    SECTION("announced to it: served from the pool") {
        // As the peer's service records what it announces, on the session's strand.
        peer.session->tx_inventory().add_announced(pooled->hash());
        auto const read = ask();
        CHECK(read.sent == hash_list{pooled->hash()});
        CHECK(read.not_found == hash_list{unknown});
    }
    SECTION("listed in its answer to mempool: served from the pool") {
        // As the peer's service records an answer to the peer's `mempool`,
        // with the pool as it was when the last admission was the pooled one.
        auto const entry = chain.get_mempool_transaction(pooled->hash());
        REQUIRE(entry);
        peer.session->tx_inventory().mempool_answered(entry->entry_id);
        auto const read = ask();
        CHECK(read.sent == hash_list{pooled->hash()});
        CHECK(read.not_found == hash_list{unknown});
    }
    SECTION("admitted after its answer to mempool: not given away") {
        auto const entry = chain.get_mempool_transaction(pooled->hash());
        REQUIRE(entry);
        peer.session->tx_inventory().mempool_answered(entry->entry_id - 1);
        auto const read = ask();
        CHECK(read.sent.empty());
        CHECK(read.not_found == hash_list{pooled->hash(), unknown});
    }
    peer.session->stop();
    ioc.restart();
    ioc.run_for(100ms);
}

// The defect this closes: a transaction admitted to the mempool reached no
// peer. Here one submitted to a real chain is announced to a peer that asked
// for transactions, through the node's own watch and the peer's own service,
// wired as the node wires them.
TEST_CASE("a submitted transaction is announced to a peer that relays",
          "[mempool][admission][tx_announcement]") {
    using namespace kth::node::detail;
    admission_chain built("tx_announced_to_peer", trunk_len);
    auto& chain = built.chain();
    auto const tx = std::make_shared<domain::message::transaction>(built.matured_spend(1000));

    ::asio::io_context ioc;
    auto peer = connect(ioc, relay_settings(), 1);
    domain::message::version version;
    version.set_relay(true);
    peer.session->set_peer_version(std::make_shared<domain::message::version const>(std::move(version)));
    ::asio::co_spawn(ioc, [session = peer.session]() -> ::asio::awaitable<void> {
        (void)co_await session->run();
    }, ::asio::detached);
    peer.running = true;

    node::message_dispatcher dispatcher;
    dispatcher.set_tx_announcement_handler(tx_announcement_sources{
        .last = [&chain] { return chain.mempool_last_admission(); },
        .admitted_after = [&chain](uint64_t after, size_t limit) -> ::asio::awaitable<admitted_batch> {
            auto admitted = co_await chain.mempool_admitted_after(after, limit);
            co_return admitted_batch{std::move(admitted.entries), admitted.last};
        },
        .limit = [] { return max_announcements(32'000'000); },
    });
    auto service = ::asio::co_spawn(peer.session->get_executor(), dispatcher.serve(*peer.session),
        ::asio::use_future);
    std::stop_source stop;
    auto watch = ::asio::co_spawn(ioc, tx_announcement_watch(chain.mempool_admission_events(),
        tx_announcement_watch_sources{
            .last = [&chain] { return chain.mempool_last_admission(); },
            .peers = [&peer]() -> ::asio::awaitable<std::vector<network::peer_session::ptr>> {
                co_return std::vector<network::peer_session::ptr>{peer.session};
            },
            .draw = [] { return 0.5; },
        }, stop.get_token()), ::asio::use_future);

    // The service has started, owed what is admitted from now on.
    auto const announced = [&](std::chrono::milliseconds wait) {
        hash_list out;
        auto const deadline = std::chrono::steady_clock::now() + wait;
        while (std::chrono::steady_clock::now() < deadline && out.empty()) {
            ioc.restart();
            ioc.run_for(5ms);
            while (peer.client.available() > 0) {
                data_chunk more(peer.client.available());
                ::asio::read(peer.client, ::asio::buffer(more));
                peer.bytes.insert(peer.bytes.end(), more.begin(), more.end());
            }
            size_t at = 0;
            while (at + 24 <= peer.bytes.size()) {
                char command[13] = {};
                std::memcpy(command, peer.bytes.data() + at + 4, 12);
                uint32_t length = 0;
                std::memcpy(&length, peer.bytes.data() + at + 16, 4);
                if (at + 24 + length > peer.bytes.size()) break;
                if (std::string(command) == domain::message::inventory::command) {
                    data_chunk payload(peer.bytes.begin() + long(at + 24), peer.bytes.begin() + long(at + 24 + length));
                    byte_reader reader(payload);
                    auto parsed = domain::message::inventory::from_data(reader, peer.session->negotiated_version());
                    REQUIRE(parsed.has_value());
                    for (auto const& item : parsed->inventories()) {
                        out.push_back(item.hash());
                    }
                }
                at += 24 + length;
            }
        }
        return out;
    };
    CHECK(announced(200ms).empty());

    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(tx); }) == error::success);
    CHECK(announced(3s) == hash_list{tx->hash()});
    // And the peer may now ask for it.
    CHECK(peer.session->tx_inventory().known(tx->hash()));
    CHECK(peer.session->tx_inventory().announced(tx->hash()));

    stop.request_stop();
    peer.session->stop();
    auto const deadline = std::chrono::steady_clock::now() + 5s;
    while ((service.wait_for(0s) != std::future_status::ready || watch.wait_for(0s) != std::future_status::ready)
           && std::chrono::steady_clock::now() < deadline) {
        ioc.restart();
        ioc.run_for(5ms);
    }
    CHECK(service.wait_for(0s) == std::future_status::ready);
    CHECK(watch.wait_for(0s) == std::future_status::ready);
}

// -----------------------------------------------------------------------------
// The chain as the relay reads it, for the orphans connected blocks resolve
// -----------------------------------------------------------------------------

namespace {

template <typename T, typename Make>
T read_on_chain(blockchain::block_chain& chain, Make make) {
    return ::asio::co_spawn(chain.executor(),
        [make = std::move(make)]() -> ::asio::awaitable<T> {
            co_return co_await make();
        },
        ::asio::use_future).get();
}

} // namespace

TEST_CASE("the relay reads the connected tip, its blocks by height and their parents from the chain",
          "[mempool][admission][tx_relay][block]") {
    using node::detail::chain_point;
    constexpr uint32_t length = 4;
    admission_chain built("relay_chain_view", length);
    auto& chain = built.chain();
    auto const view = node::detail::chain_relay_view(chain);

    auto const tip = view.connected_tip();
    REQUIRE(tip);
    CHECK(*tip == chain_point{built.trunk.back().hash(), length});

    auto const at = [&](size_t height) {
        return read_on_chain<domain::message::block::const_ptr>(chain, [&] { return view.block_at(height); });
    };
    auto const last = at(length);
    REQUIRE(last);
    CHECK(last->hash() == built.trunk.back().hash());
    auto const second = at(2);
    REQUIRE(second);
    CHECK(second->hash() == built.trunk[1].hash());
    CHECK_FALSE(at(length + 1));

    auto const parent = [&](hash_digest const& hash) {
        return read_on_chain<std::optional<chain_point>>(chain, [&] { return view.parent_of(hash); });
    };
    CHECK(parent(built.trunk.back().hash()) == chain_point{built.trunk[length - 2].hash(), length - 1});
    auto const genesis = domain::chain::block::genesis_regtest().hash();
    CHECK(parent(built.trunk.front().hash()) == chain_point{genesis, 0});
    // The genesis has none, nor does a block the chain does not hold.
    CHECK_FALSE(parent(genesis));
    CHECK_FALSE(parent(hash_digest{0x42}));
}

// What a peer's `mempool` is answered with: everything pooled, in admission
// order, with the last admission at the time.
TEST_CASE("the mempool's snapshot holds everything pooled, in admission order",
          "[mempool][admission][bip35]") {
    admission_chain built("mempool_snapshot", trunk_len);
    auto& chain = built.chain();
    auto const first = std::make_shared<domain::message::transaction>(built.matured_spend(1000));
    // Its child, spending what it pays to the same key.
    auto const second = std::make_shared<domain::message::transaction>(test::spend_p2pkh(*first, 0,
        first->outputs()[0].value() - 1000, chain.chain_settings().enabled_flags()));
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(first); }) == error::success);
    REQUIRE(run_on_chain(chain, [&] { return chain.submit_transaction(second); }) == error::success);

    auto snapshot = ::asio::co_spawn(chain.executor(), chain.mempool_snapshot(), ::asio::use_future).get();
    REQUIRE(snapshot.entries.size() == 2u);
    CHECK(snapshot.entries[0].tx->hash() == first->hash());
    CHECK(snapshot.entries[1].tx->hash() == second->hash());
    CHECK(snapshot.entries[0].entry_id < snapshot.entries[1].entry_id);
    CHECK(snapshot.last == snapshot.entries[1].entry_id);
}

#if defined(KTH_CURRENCY_BCH)
// =============================================================================
// The wallet's token templates, signed, through real admission
// =============================================================================
//
// create_token_tx_template and create_nft_tx_template build what a wallet signs
// and broadcasts: each category's tokens balanced, every NFT kept, a fee the
// relay floor takes. Signed with the miner key and submitted here, they meet the
// CashTokens rules and the policy any transaction from a peer meets.

namespace {

// Signs each input of a wallet template with the miner key. `prevouts[i]` is the
// output input i spends: the signature hash reads its value and its token data.
domain::chain::transaction sign_template(domain::chain::transaction const& unsigned_tx,
                                          std::vector<domain::chain::output> const& prevouts,
                                          domain::script_flags_t flags) {
    using namespace domain::chain;
    REQUIRE(unsigned_tx.inputs().size() == prevouts.size());
    transaction tx = unsigned_tx;
    for (size_t i = 0; i < prevouts.size(); ++i) {
        tx.inputs()[i].previous_output().validation.cache = prevouts[i];
    }
    input::list signed_ins;
    for (size_t i = 0; i < prevouts.size(); ++i) {
        auto const sig = script::create_endorsement(miner_secret(), miner_script(), tx, uint32_t(i),
            uint8_t(infrastructure::machine::sighash_algorithm::forkid_all), flags, prevouts[i].value());
        REQUIRE(sig);
        auto const& point = tx.inputs()[i].previous_output();
        signed_ins.emplace_back(output_point{point.hash(), point.index()},
            script(script::to_pay_public_key_hash_pattern_unlocking(*sig, miner_public())),
            tx.inputs()[i].sequence());
    }
    return transaction{tx.version(), tx.locktime(), std::move(signed_ins), output::list(tx.outputs())};
}

// The outputs of `tx` as a wallet's UTXO set holds them.
std::vector<domain::chain::utxo> holdings(domain::chain::transaction const& tx) {
    std::vector<domain::chain::utxo> utxos;
    for (uint32_t i = 0; i < tx.outputs().size(); ++i) {
        utxos.emplace_back(domain::chain::output_point{tx.hash(), i}, tx.outputs()[i].value(),
            tx.outputs()[i].token_data());
    }
    return utxos;
}

std::vector<domain::chain::output> spent(domain::chain::transaction const& tx, std::vector<uint32_t> const& indices) {
    std::vector<domain::chain::output> outputs;
    for (auto const i : indices) {
        outputs.push_back(tx.outputs()[i]);
    }
    return outputs;
}

} // namespace

TEST_CASE("the wallet's token and nft templates pass admission once signed", "[mempool][admission][wallet]") {
    using namespace domain::chain;
    admission_chain built("wallet_token_send", trunk_len);
    auto& chain = built.chain();
    auto const flags = chain.chain_settings().enabled_flags();
    auto const submit = [&](transaction const& tx) {
        auto const ptr = std::make_shared<domain::message::transaction>(tx);
        return run_on_chain(chain, [&] { return chain.submit_transaction(ptr); });
    };
    auto const miner = domain::wallet::payment_address::from_shorthash(
        bitcoin_short_hash(miner_public().to_data()), domain::wallet::payment_address::testnet_p2kh).value();

    // A category's genesis: the coinbase of block 1, spent at its output 0, becomes
    // 1000 units with a mutable 128-byte commitment NFT in one output, and BCH in another.
    auto const& coinbase = built.trunk.front().transactions().front();
    auto const category = coinbase.hash();
    data_chunk const commitment(128, 0x2a);
    transaction const genesis_unsigned{2, 0,
        input::list{input{output_point{category, 0}, script{}, 0xffffffff}},
        output::list{
            output{1500, miner_script(), token_data_opt{make_both(category, 1000, capability_t::mut, commitment)}},
            output{coinbase.outputs()[0].value() - 1500 - fee, miner_script(), std::nullopt}}};
    auto const genesis = sign_template(genesis_unsigned, {coinbase.outputs()[0]}, flags);
    REQUIRE(submit(genesis) == error::success);

    // 300 units to the destination; 700 and the 128-byte NFT (at 1035 sats dust) come back.
    auto const tokens = domain::wallet::create_token_tx_template(holdings(genesis), category, 300, miner, miner);
    REQUIRE(tokens.has_value());
    auto const& [token_tx, token_inputs, token_addresses, token_amounts] = *tokens;
    auto const token_nft_out = std::find_if(token_tx.outputs().begin(), token_tx.outputs().end(), [](output const& o) {
        return o.token_data().has_value() && has_nft(*o.token_data());
    });
    REQUIRE(token_nft_out != token_tx.outputs().end());
    CHECK(token_nft_out->value() == 1035);
    auto const token_send = sign_template(token_tx, spent(genesis, token_inputs), flags);
    CHECK(submit(token_send) == error::success);
    CHECK(chain.mempool_ref().contains(token_send.hash()));

    // The NFT goes on from the output it came back in, with default destination_satoshis (1035).
    auto const owned = holdings(token_send);
    auto const nft = std::find_if(owned.begin(), owned.end(), [](utxo const& u) {
        return u.token_data().has_value() && has_nft(*u.token_data());
    });
    REQUIRE(nft != owned.end());
    auto const nfts = domain::wallet::create_nft_tx_template(owned, nft->point(), miner, miner);
    REQUIRE(nfts.has_value());
    auto const& [nft_tx, nft_inputs, nft_addresses, nft_amounts] = *nfts;
    CHECK(nft_tx.outputs()[0].value() == 1035);
    auto const nft_send = sign_template(nft_tx, spent(token_send, nft_inputs), flags);
    CHECK(get_nft(*nft_send.outputs()[0].token_data()) == non_fungible{capability_t::mut, commitment});
    CHECK(submit(nft_send) == error::success);
    CHECK(chain.mempool_ref().size() == 3);
}
#endif // KTH_CURRENCY_BCH
