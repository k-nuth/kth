// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "zmq_test_client.hpp"
#include "sync_harness.hpp"

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>

#include <kth/domain/message/transaction.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/node/mining/work_changes.hpp>
#include <kth/node/sync/reorg.hpp>

using namespace kth;
using namespace kth::test::zmq;
using kth::node::zmq::topic;

namespace {

node::zmq_settings all_topics() {
    node::zmq_settings settings;
    settings.pubhashblock = "tcp://127.0.0.1:0";
    settings.pubhashtx = "tcp://127.0.0.1:0";
    settings.pubrawblock = "tcp://127.0.0.1:0";
    settings.pubrawtx = "tcp://127.0.0.1:0";
    return settings;
}

// The chain, its one consumer of the tip and mempool doorbells, and the
// publisher subscribed to that, as the node wires them. A notify limit of
// zero leaves the clock out of whether the node is synchronized: only its
// connected tip against its header tip.
struct chain_events {
    test::chain_fixture chain{"zmq_chain_events", 0};
    node::mining::work_changes work_changes;
    std::unique_ptr<publisher_fixture> zmq;

    chain_events() {
        REQUIRE(chain.created());
        REQUIRE(chain.start());
    }

    ~chain_events() {
        work_changes.stop();
        zmq.reset();
    }

    void start(node::zmq_settings const& settings) {
        zmq = std::make_unique<publisher_fixture>(settings, &chain.chain(), &work_changes.subscribe());
        ::asio::co_spawn(zmq->io, work_changes.run(chain.chain()), ::asio::detached);
        zmq->start();
    }

    template <typename T>
    T execute(::asio::awaitable<T> task) {
        auto result = ::asio::co_spawn(zmq->io, std::move(task), ::asio::use_future);
        REQUIRE(zmq->wait_until([&] { return result.wait_for(0s) == std::future_status::ready; }, 60s));
        return result.get();
    }

    // Blocks the index has headers for, connected through the node's
    // storage and UTXO tasks.
    void add(std::vector<domain::chain::block> const& blocks, uint32_t start_height) {
        REQUIRE(chain.organizer().add_headers(test::headers_of(blocks)).headers_added == blocks.size());
        test::persist_headers(chain, blocks, start_height);
    }

    void connect(std::vector<domain::chain::block> const& blocks, uint32_t start_height) {
        test::connect_bodies(chain, blocks, start_height);
    }

    // Where block times start: each block two minutes after the one below,
    // with room for the heights the tests reach before the present.
    uint32_t const origin = uint32_t(zulu_time()) - 1000 * test::block_spacing;

    // `count` blocks on top of `previous` from `height`. Another `salt` makes
    // other blocks at the same heights.
    std::vector<domain::chain::block> mine(hash_digest previous, uint32_t height,
        uint32_t count, uint32_t salt = 0) const {
        std::vector<domain::chain::block> blocks;
        for (uint32_t h = height; h < height + count; ++h) {
            blocks.push_back(test::mine_block(previous, h, origin + h * test::block_spacing, salt, {}, 0));
            previous = blocks.back().hash();
        }
        return blocks;
    }

    std::vector<domain::chain::block> seed(uint32_t height) {
        auto blocks = mine(domain::chain::block::genesis_regtest().hash(), 1, height);
        add(blocks, 1);
        connect(blocks, 1);
        return blocks;
    }
};

data_chunk serialized(domain::chain::block const& block) {
    data_chunk raw(block.serialized_size());
    byte_writer writer(raw);
    REQUIRE(block.to_data(writer));
    return raw;
}

data_chunk serialized(domain::chain::transaction const& tx) {
    data_chunk raw(tx.serialized_size(true));
    byte_writer writer(raw);
    REQUIRE(tx.to_data(writer, true));
    return raw;
}

// A hash is sent as encode_hash shows it, the order explorers and RPC use.
void require_hash(notification const& message, std::string_view topic_name, hash_digest const& hash,
    uint32_t sequence) {
    CHECK(message.topic == topic_name);
    CHECK(encode_base16(message.body) == encode_hash(hash));
    CHECK(message.sequence == sequence);
}

void require_raw(notification const& message, std::string_view topic_name, data_chunk const& body,
    uint32_t sequence) {
    CHECK(message.topic == topic_name);
    CHECK(message.body == body);
    CHECK(message.sequence == sequence);
}

// Each transaction of a block as BCHN sends it: hashtx, then rawtx.
void require_transactions(publisher_fixture& zmq, ::asio::ip::tcp::socket& client,
    domain::chain::block const& block, uint32_t& sequence) {
    for (auto const& tx : block.transactions()) {
        require_hash(zmq.receive(client), "hashtx", tx.hash(), sequence);
        require_raw(zmq.receive(client), "rawtx", serialized(tx), sequence);
        ++sequence;
    }
}

} // namespace

TEST_CASE("zmq a connected block publishes its transactions, then hashblock and rawblock", "[zmq chain events]") {
    chain_events fixture;
    auto const trunk = fixture.seed(5);
    fixture.start(all_topics());
    auto& zmq = *fixture.zmq;
    auto client = zmq.subscribe(zmq.port(), "", topic::rawtx);

    auto const next = test::mine_block(trunk.back().hash(), 6,
        trunk.back().header().timestamp() + test::block_spacing, 0, {}, 0);
    fixture.add({next}, 6);
    fixture.connect({next}, 6);

    uint32_t txs = 0;
    require_transactions(zmq, *client, next, txs);
    require_hash(zmq.receive(*client), "hashblock", next.hash(), 0);
    require_raw(zmq.receive(*client), "rawblock", serialized(next), 0);

    // The next block numbers on.
    auto const after = test::mine_block(next.hash(), 7, next.header().timestamp() + test::block_spacing,
        0, {}, 0);
    fixture.add({after}, 7);
    fixture.connect({after}, 7);
    require_transactions(zmq, *client, after, txs);
    require_hash(zmq.receive(*client), "hashblock", after.hash(), 1);
    require_raw(zmq.receive(*client), "rawblock", serialized(after), 1);
}

TEST_CASE("zmq a transaction is published when admitted and again in its block", "[zmq chain events]") {
    chain_events fixture;
    auto const trunk = fixture.seed(101);
    node::zmq_settings settings;
    settings.pubhashtx = "tcp://127.0.0.1:0";
    settings.pubrawtx = "tcp://127.0.0.1:0";
    settings.pubhashblock = "tcp://127.0.0.1:0";
    fixture.start(settings);
    auto& zmq = *fixture.zmq;
    auto client = zmq.subscribe(zmq.port(), "", topic::hashtx);

    auto const view = fixture.chain.chain().chain_view();
    REQUIRE(view);
    auto const& coinbase = trunk.front().transactions().front();
    auto const spend = test::spend_p2pkh(coinbase, 0, coinbase.outputs().front().value() - 1000,
        view->state->enabled_flags());
    REQUIRE(fixture.execute(fixture.chain.chain().submit_transaction(
        std::make_shared<domain::message::transaction const>(spend))) == error::success);
    require_hash(zmq.receive(*client), "hashtx", spend.hash(), 0);
    require_raw(zmq.receive(*client), "rawtx", serialized(spend), 0);

    // A block with it: its coinbase, then it, as BCHN's BlockConnected sends
    // every transaction of the block, the ones it had in its mempool too.
    auto const block = test::mine_block(trunk.back().hash(), 102,
        trunk.back().header().timestamp() + test::block_spacing, 0, {spend}, 1000);
    fixture.add({block}, 102);
    fixture.connect({block}, 102);
    uint32_t txs = 1;
    require_transactions(zmq, *client, block, txs);
    CHECK(txs == 3);
    require_hash(zmq.receive(*client), "hashblock", block.hash(), 0);
}

TEST_CASE("zmq a reorganization publishes the blocks left, then the blocks joined", "[zmq chain events]") {
    chain_events fixture;
    auto const trunk = fixture.seed(12);
    auto const left = fixture.mine(trunk.back().hash(), 13, 1, 1);
    fixture.add(left, 13);
    fixture.connect(left, 13);

    fixture.start(all_topics());
    auto& zmq = *fixture.zmq;
    auto client = zmq.subscribe(zmq.port(), "", topic::rawblock);

    // Three blocks from 12, outweighing the one connected there.
    auto const joined = fixture.mine(trunk.back().hash(), 13, 3, 2);
    auto const added = fixture.chain.organizer().add_headers(test::headers_of(joined));
    REQUIRE(added.reorg_candidate);
    node::sync::reorg_outcome reorg;
    {
        ::asio::io_context switch_ctx;
        ::asio::co_spawn(switch_ctx,
            node::sync::execute_reorg(fixture.chain.chain(), fixture.chain.organizer(),
                added.reorg_branch_head, 12, [] { return false; },
                test::real_persister(fixture.chain.chain())),
            [&reorg](std::exception_ptr, node::sync::reorg_outcome result) { reorg = result; });
        switch_ctx.run_for(std::chrono::seconds(30));
    }
    REQUIRE(reorg.result.ok);
    REQUIRE_FALSE(reorg.fatal);
    fixture.connect(joined, 13);
    REQUIRE(fixture.chain.chain().chain_view()->tip_hash == joined.back().hash());

    // BCHN's order: each block left, from the old tip down, each block
    // joined, from the fork up, then the new tip.
    uint32_t txs = 0;
    require_transactions(zmq, *client, left.front(), txs);
    for (auto const& block : joined) require_transactions(zmq, *client, block, txs);
    CHECK(txs == 4);
    require_hash(zmq.receive(*client), "hashblock", joined.back().hash(), 0);
    require_raw(zmq.receive(*client), "rawblock", serialized(joined.back()), 0);
}

TEST_CASE("zmq nothing is published for a block while the node is behind, and that is for good", "[zmq chain events]") {
    chain_events fixture;
    auto const trunk = fixture.seed(5);
    auto const ahead = fixture.mine(trunk.back().hash(), 6, 7);
    // Headers to 12: until its blocks connect the node is behind.
    fixture.add(ahead, 6);
    fixture.start(all_topics());
    auto& zmq = *fixture.zmq;
    auto client = zmq.subscribe(zmq.port(), "", topic::hashblock);

    // Block 6 connects while the header tip is 12: in initial block
    // download, as BCHN would be, so it is not published.
    fixture.connect({ahead[0]}, 6);
    REQUIRE(zmq.wait_until([&] { return zmq.publisher->followed_tip() == ahead[0].hash(); }));

    // So do 7 to 10: the header tip is still 12.
    fixture.connect(std::vector<domain::chain::block>(ahead.begin() + 1, ahead.begin() + 5), 7);
    REQUIRE(zmq.wait_until([&] { return zmq.publisher->followed_tip() == ahead[4].hash(); }));

    // 11 and 12 reach it. The blocks connected since the last tip it read are
    // published, the tip last.
    fixture.connect(std::vector<domain::chain::block>(ahead.begin() + 5, ahead.end()), 11);
    uint32_t txs = 0;
    require_transactions(zmq, *client, ahead[5], txs);
    require_transactions(zmq, *client, ahead[6], txs);
    require_hash(zmq.receive(*client), "hashblock", ahead[6].hash(), 0);
    require_raw(zmq.receive(*client), "rawblock", serialized(ahead[6]), 0);

    // Behind again, by two headers, it keeps publishing: BCHN leaves initial
    // block download for good.
    auto const later = fixture.mine(ahead.back().hash(), 13, 2);
    fixture.add(later, 13);
    fixture.connect({later[0]}, 13);
    require_transactions(zmq, *client, later[0], txs);
    require_hash(zmq.receive(*client), "hashblock", later[0].hash(), 1);
    require_raw(zmq.receive(*client), "rawblock", serialized(later[0]), 1);
}

TEST_CASE("zmq unsubscribed raw topics still advance their sequence numbers", "[zmq chain events]") {
    chain_events fixture;
    auto const trunk = fixture.seed(5);
    fixture.start(all_topics());
    auto& zmq = *fixture.zmq;
    auto client = zmq.subscribe(zmq.port(), "hashblock", topic::hashblock);

    // Block 6 has no subscribers to rawblock or rawtx; both still move from
    // 0 to 1, as in BCHN.
    auto const sixth = test::mine_block(trunk.back().hash(), 6,
        trunk.back().header().timestamp() + test::block_spacing, 0, {}, 0);
    fixture.add({sixth}, 6);
    fixture.connect({sixth}, 6);
    require_hash(zmq.receive(*client), "hashblock", sixth.hash(), 0);
    CHECK(zmq.publisher->subscribers(topic::rawblock) == 0);
    CHECK(zmq.publisher->subscribers(topic::rawtx) == 0);

    zmq.write(*client, subscription("raw"));
    REQUIRE(zmq.wait_until([&] {
        return zmq.publisher->subscribers(topic::rawblock) == 1
            && zmq.publisher->subscribers(topic::rawtx) == 1;
    }));

    auto const seventh = test::mine_block(sixth.hash(), 7,
        sixth.header().timestamp() + test::block_spacing, 0, {}, 0);
    fixture.add({seventh}, 7);
    fixture.connect({seventh}, 7);
    require_raw(zmq.receive(*client), "rawtx", serialized(seventh.transactions().front()), 1);
    require_hash(zmq.receive(*client), "hashblock", seventh.hash(), 1);
    require_raw(zmq.receive(*client), "rawblock", serialized(seventh), 1);
}
