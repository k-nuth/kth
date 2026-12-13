// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// GetBlock/GetChainInfo/SubmitTransaction against a REAL block_chain (header
// index, flat-file block store, UTXO-Z, mempool) holding real regtest blocks,
// through the production adapter make_chain_reader(block_chain&). Nothing about
// the chain is faked.

#include <test_helpers.hpp>

#include <future>
#include <thread>

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>

#include "sync_harness.hpp"
#include "grpc_test_support.hpp"

#include <kth/node/grpc_rpc/chain_handlers.hpp>
#include <kth/node/mining/work_changes.hpp>

using namespace kth;
using namespace kth::test;
using namespace kth::node::grpc_rpc;
using kth::node::test::client;
namespace v1 = ::kth::rpc::v1;

namespace {

std::string bytes_of(hash_digest const& hash) {
    return std::string(reinterpret_cast<char const*>(hash.data()), hash.size());
}

std::string wire_of(domain::chain::block const& block) {
    auto const wire = to_data_chunk(block);
    return std::string(reinterpret_cast<char const*>(wire.data()), wire.size());
}

std::string wire_of(domain::chain::transaction const& tx) {
    auto const wire = to_data_chunk(tx, /*wire*/ true);
    return std::string(reinterpret_cast<char const*>(wire.data()), wire.size());
}

} // namespace

TEST_CASE("grpc GetBlock serves real connected blocks and refuses everything else", "[grpc real]") {
    test::chain_fixture fixture("grpc_real");
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto& chain = fixture.chain();

    constexpr uint32_t trunk_len = 3;
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const base_time = uint32_t(zulu_time()) - (trunk_len + 30) * block_spacing;

    std::vector<domain::chain::block> trunk;
    auto prev = genesis.hash();
    for (uint32_t h = 1; h <= trunk_len; ++h) {
        trunk.push_back(test::mine_block(prev, h, base_time + h * block_spacing, 0, {}, 0));
        prev = trunk.back().hash();
    }
    REQUIRE(fixture.organizer().add_headers(headers_of(trunk)).headers_added == trunk_len);
    persist_headers(fixture, trunk, 1);
    connect_bodies(fixture, trunk, 1);

    // A header whose body never arrived, and a competing block at height 3 that is
    // only a side branch (same parent as the trunk's third block).
    auto const header_only = test::mine_block(trunk.back().hash(), 4, base_time + 4 * block_spacing, 0, {}, 0);
    auto const side = test::mine_block(trunk[1].hash(), 3, base_time + 3 * block_spacing, 9, {}, 0);
    REQUIRE(side.hash() != trunk[2].hash());
    REQUIRE(fixture.organizer().add_headers(headers_of({header_only})).headers_added == 1);
    persist_headers(fixture, {header_only}, 4);
    (void)fixture.organizer().add_headers(headers_of({side}));

    transport_options options;
    options.port = 0;
    options.user = "user";
    options.password = "secret";
    options.shutdown_grace = std::chrono::milliseconds(200);
    node::mining::job_store jobs(1, 60);
    transport service(options, make_chain_handlers(make_chain_reader(chain, jobs),
        v1::NETWORK_REGTEST, chain.executor()));
    auto const port = service.start();
    REQUIRE(port.has_value());
    client c(*port);

    auto const info = c.chain_info();
    REQUIRE(info.status.ok());
    CHECK(info.response.network() == v1::NETWORK_REGTEST);
    CHECK(info.response.block_height() == trunk_len);
    CHECK(info.response.header_height() == 4);
    CHECK(info.response.best_block_hash() == bytes_of(trunk.back().hash()));

    // Every connected block comes back byte for byte as the native wire block.
    for (uint32_t i = 0; i < trunk_len; ++i) {
        auto const reply = c.block(bytes_of(trunk[i].hash()));
        INFO("height " << i + 1);
        REQUIRE(reply.status.ok());
        CHECK(reply.response.height() == i + 1);
        CHECK(reply.response.raw_block() == wire_of(trunk[i]));
    }
    auto const at_genesis = c.block(bytes_of(genesis.hash()));
    if (at_genesis.status.ok()) {   // whether genesis has a stored body is the store's business
        CHECK(at_genesis.response.raw_block() == wire_of(genesis));
    } else {
        CHECK(at_genesis.status.error_code() == grpc::StatusCode::NOT_FOUND);
    }

    // Not connected / not on the active chain / unknown: NOT_FOUND, never wrong bytes.
    CHECK(c.block(bytes_of(header_only.hash())).status.error_code() == grpc::StatusCode::NOT_FOUND);
    CHECK(c.block(bytes_of(side.hash())).status.error_code() == grpc::StatusCode::NOT_FOUND);
    CHECK(c.block(bytes_of(null_hash)).status.error_code() == grpc::StatusCode::NOT_FOUND);

    service.stop();
    service.join();
}

TEST_CASE("grpc SubmitTransaction admits to the real mempool and says why a transaction is not admitted", "[grpc real]") {
    test::chain_fixture fixture("grpc_real_submit");
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto& chain = fixture.chain();

    auto connect = [&](std::vector<domain::chain::block> const& blocks, uint32_t start_height) {
        auto const added = fixture.organizer().add_headers(headers_of(blocks));
        REQUIRE(added.headers_added == blocks.size());
        persist_headers(fixture, blocks, start_height);
        connect_bodies(fixture, blocks, start_height);
    };

    // A hundred connected blocks, so the coinbase of block 1 has matured.
    constexpr uint32_t trunk_len = 100;
    auto const base_time = uint32_t(zulu_time()) - (trunk_len + 30) * block_spacing;
    auto const block_time = [&](uint32_t height) { return base_time + height * block_spacing; };
    std::vector<domain::chain::block> trunk;
    auto prev = domain::chain::block::genesis_regtest().hash();
    for (uint32_t h = 1; h <= trunk_len; ++h) {
        trunk.push_back(test::mine_block(prev, h, block_time(h), 0, {}, 0));
        prev = trunk.back().hash();
    }
    connect(trunk, 1);
    REQUIRE(chain.chain_view()->connected_tip_height == trunk_len);

    transport_options options;
    options.port = 0;
    options.user = "user";
    options.password = "secret";
    options.shutdown_grace = std::chrono::milliseconds(200);
    node::mining::job_store jobs(1, 60);
    transport service(options, make_chain_handlers(make_chain_reader(chain, jobs),
        v1::NETWORK_REGTEST, chain.executor()));
    auto const port = service.start();
    REQUIRE(port.has_value());
    client c(*port);
    auto const submit = [&](domain::chain::transaction const& tx) { return c.submit(wire_of(tx)); };
    auto const code_of = [&](domain::chain::transaction const& tx) { return submit(tx).status.error_code(); };
    auto const& mempool = chain.mempool_ref();
    auto const flags = chain.chain_settings().enabled_flags();

    // Two spends of the same matured coinbase.
    auto const& coinbase = trunk.front().transactions().front();
    auto const funds = coinbase.outputs()[0].value();
    auto const payment = test::spend_p2pkh(coinbase, 0, funds - 1000, flags);
    auto const rival = test::spend_p2pkh(coinbase, 0, funds - 2000, flags);
    REQUIRE(payment.hash() != rival.hash());

    // Bytes that are not exactly one transaction never reach the mempool.
    CHECK(c.submit("").status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(c.submit(wire_of(payment) + std::string(1, '\0')).status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(mempool.size() == 0);

    // A spend of an output neither the chain nor the mempool holds.
    hash_digest unknown{};
    unknown[0] = 0x01;
    domain::chain::input::list ins;
    ins.emplace_back(domain::chain::output_point{unknown, 0}, domain::chain::script{}, 0xffffffffu);
    domain::chain::output::list outs;
    outs.emplace_back(1000u, test::miner_script(), domain::chain::token_data_opt{});
    outs.emplace_back(1000u, test::miner_script(), domain::chain::token_data_opt{});
    domain::chain::transaction const orphan{2u, 0u, std::move(ins), std::move(outs)};
    CHECK(code_of(orphan) == grpc::StatusCode::NOT_FOUND);
    CHECK(mempool.size() == 0);

    // Admitted, with its hash; and the hash again for the transaction the
    // mempool already holds.
    auto const first = submit(payment);
    REQUIRE(first.status.ok());
    CHECK(first.response.hash() == bytes_of(payment.hash()));
    CHECK(mempool.contains(payment.hash()));
    auto const again = submit(payment);
    REQUIRE(again.status.ok());
    CHECK(again.response.hash() == bytes_of(payment.hash()));
    CHECK(mempool.size() == 1);

    // Another spend of a coin a pooled transaction spends.
    CHECK(code_of(rival) == grpc::StatusCode::ABORTED);
    CHECK(mempool.size() == 1);
    CHECK_FALSE(mempool.contains(rival.hash()));

    // A transaction the node refuses on its merits: a spend of a coinbase that
    // has not matured, and a coinbase.
    auto const& young = trunk.back().transactions().front();
    auto const premature = submit(test::spend_p2pkh(young, 0, young.outputs()[0].value() - 1000, flags));
    CHECK(premature.status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(premature.status.error_message().find(code(error::coinbase_maturity).message()) != std::string::npos);
    CHECK(code_of(test::coinbase_tx(trunk_len + 3, 7, 1000)) == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(mempool.size() == 1);

    // A block confirms the payment. Its output is unspent: the chain holds it.
    std::vector<domain::chain::block> const confirming{
        test::mine_block(prev, trunk_len + 1, block_time(trunk_len + 1), 0, {payment}, 0)};
    connect(confirming, trunk_len + 1);
    REQUIRE(chain.chain_view()->connected_tip_height == trunk_len + 1);
    CHECK(code_of(payment) == grpc::StatusCode::ALREADY_EXISTS);
    CHECK(code_of(payment) == grpc::StatusCode::ALREADY_EXISTS);
    // The rival's coin is spent now, and no block holds the rival.
    CHECK(code_of(rival) == grpc::StatusCode::NOT_FOUND);
    // A coinbase a block holds is in the chain all the same.
    CHECK(code_of(trunk[1].transactions().front()) == grpc::StatusCode::ALREADY_EXISTS);

    service.stop();
    service.join();
}

TEST_CASE("grpc WatchMiningWork streams mempool and tip updates from a real block_chain", "[grpc real]") {
    test::chain_fixture fixture("grpc_real_watch");
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto& chain = fixture.chain();

    auto connect = [&](std::vector<domain::chain::block> const& blocks, uint32_t start_height) {
        auto const added = fixture.organizer().add_headers(headers_of(blocks));
        REQUIRE(added.headers_added == blocks.size());
        persist_headers(fixture, blocks, start_height);
        connect_bodies(fixture, blocks, start_height);
    };

    constexpr uint32_t trunk_len = 100;
    auto const base_time = uint32_t(zulu_time()) - (trunk_len + 30) * block_spacing;
    auto const block_time = [&](uint32_t height) { return base_time + height * block_spacing; };
    std::vector<domain::chain::block> trunk;
    auto prev = domain::chain::block::genesis_regtest().hash();
    for (uint32_t h = 1; h <= trunk_len; ++h) {
        trunk.push_back(test::mine_block(prev, h, block_time(h), 0, {}, 0));
        prev = trunk.back().hash();
    }
    connect(trunk, 1);
    REQUIRE(chain.chain_view()->connected_tip_height == trunk_len);

    node::mining::work_changes work_changes;
    auto& subscription = work_changes.subscribe();
    ::asio::io_context work_io;
    auto work_done = ::asio::co_spawn(work_io, work_changes.run(chain), ::asio::use_future);
    std::thread work_thread([&work_io] { work_io.run(); });

    transport_options options;
    options.port = 0;
    options.user = "user";
    options.password = "secret";
    options.shutdown_grace = std::chrono::milliseconds(200);
    node::mining::job_store jobs(1, 60);
    transport service(options, make_chain_handlers(make_chain_reader(chain, jobs, &subscription),
        v1::NETWORK_REGTEST, chain.executor()));
    auto const port = service.start();
    REQUIRE(port.has_value());
    client c(*port);

    grpc::ClientContext ctx;
    auto stream = c.watch_mining_work(ctx);
    v1::MiningWorkEvent ev;
    REQUIRE(stream->Read(&ev));
    CHECK(ev.change() == v1::MINING_WORK_CHANGE_INITIAL);
    CHECK(ev.block_height() == trunk_len);
    CHECK(ev.best_block_hash() == bytes_of(trunk.back().hash()));

    auto const flags = chain.chain_settings().enabled_flags();
    auto const& coinbase = trunk.front().transactions().front();
    auto const payment = test::spend_p2pkh(coinbase, 0, coinbase.outputs()[0].value() - 1000, flags);
    auto const submitted = c.submit(wire_of(payment));
    REQUIRE(submitted.status.ok());

    REQUIRE(stream->Read(&ev));
    CHECK(ev.change() == v1::MINING_WORK_CHANGE_MEMPOOL);
    CHECK(ev.block_height() == trunk_len);
    CHECK(ev.best_block_hash() == bytes_of(trunk.back().hash()));

    std::vector<domain::chain::block> const next_block{
        test::mine_block(prev, trunk_len + 1, block_time(trunk_len + 1), 0, {payment}, 0)};
    connect(next_block, trunk_len + 1);

    REQUIRE(stream->Read(&ev));
    CHECK(ev.change() == v1::MINING_WORK_CHANGE_TIP);
    CHECK(ev.block_height() == trunk_len + 1);
    CHECK(ev.best_block_hash() == bytes_of(next_block.front().hash()));

    ctx.TryCancel();
    while (stream->Read(&ev)) {}
    (void)stream->Finish();

    service.stop();
    service.join();
    work_changes.stop();
    work_done.wait();
    work_thread.join();
}
