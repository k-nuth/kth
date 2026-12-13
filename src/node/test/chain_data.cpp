// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>
#include "sync_harness.hpp"
#include "chain_data_fixtures.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/use_future.hpp>

#include <kth/domain/message/block.hpp>
#include <kth/domain/message/block_transactions.hpp>
#include <kth/domain/message/compact_block.hpp>
#include <kth/domain/message/get_block_transactions.hpp>
#include <kth/domain/message/headers.hpp>
#include <kth/domain/message/not_found.hpp>
#include <kth/node/handlers/chain_data.hpp>
#include <kth/node/sync/tip_announcement.hpp>
#include <kth/node/handlers/ping.hpp>
#include <kth/domain/message/ping.hpp>
#include <kth/domain/message/pong.hpp>
#include <kth/node/p2p_node.hpp>

#include "../../blockchain/test/reorg_chain_fixture.hpp"

using namespace kth;
using test::loopback_peer;
using test::run_on_own_context;
using test::serve;
using test::served_chain;
using test::unknown_hash;
using node::handlers::chain_data::block_request_allowed;
using node::handlers::chain_data::headers_after_locator;


TEST_CASE("headers_after_locator serves the connected chain after the fork point", "[chain_data]") {
    served_chain c;

    // After the first locator entry on the connected chain, up to the
    // connected tip: the headers above it are not offered.
    CHECK(c.hashes(headers_after_locator(c.index(), c.tip(), {c.trunk[1].hash()}, null_hash)) ==
        c.trunk_hashes(3, 4));
    // Entries off the connected chain are skipped: the side block, then a
    // header above the tip.
    CHECK(c.hashes(headers_after_locator(c.index(), c.tip(),
        {c.side.hash(), c.trunk[5].hash(), c.trunk[0].hash()}, null_hash)) == c.trunk_hashes(2, 4));
    // With nothing known, the answer starts after genesis.
    CHECK(c.hashes(headers_after_locator(c.index(), c.tip(), {unknown_hash()}, null_hash)) ==
        c.trunk_hashes(1, 4));
    // The stop hash is included and ends the answer; so does the limit.
    CHECK(c.hashes(headers_after_locator(c.index(), c.tip(), {c.trunk[0].hash()}, c.trunk[2].hash())) ==
        c.trunk_hashes(2, 3));
    CHECK(c.hashes(headers_after_locator(c.index(), c.tip(), {c.trunk[0].hash()}, null_hash, 2)) ==
        c.trunk_hashes(2, 3));
    // A stop hash before the fork point, or off the connected chain, is ignored.
    CHECK(c.hashes(headers_after_locator(c.index(), c.tip(), {c.trunk[1].hash()}, c.trunk[0].hash())) ==
        c.trunk_hashes(3, 4));
    CHECK(c.hashes(headers_after_locator(c.index(), c.tip(), {c.trunk[1].hash()}, c.trunk[5].hash())) ==
        c.trunk_hashes(3, 4));
    // At the tip there is nothing to add.
    CHECK(headers_after_locator(c.index(), c.tip(), {c.trunk[3].hash()}, null_hash).empty());
    CHECK(headers_after_locator(c.index(), c.tip(), {c.trunk[0].hash()}, null_hash, 0).empty());
}

TEST_CASE("headers_after_locator with an empty locator answers the stop header alone", "[chain_data]") {
    served_chain c;
    CHECK(c.hashes(headers_after_locator(c.index(), c.tip(), {}, c.trunk[2].hash())) ==
        c.trunk_hashes(3, 3));
    CHECK(headers_after_locator(c.index(), c.tip(), {}, c.trunk[4].hash()).empty());
    CHECK(headers_after_locator(c.index(), c.tip(), {}, c.side.hash()).empty());
    CHECK(headers_after_locator(c.index(), c.tip(), {}, null_hash).empty());
}

TEST_CASE("block_request_allowed admits only stored blocks on the connected chain", "[chain_data]") {
    served_chain c;
    CHECK(block_request_allowed(c.index(), c.tip(), domain::chain::block::genesis_regtest().hash()));
    for (size_t h = 1; h <= 4; ++h) {
        CAPTURE(h);
        CHECK(block_request_allowed(c.index(), c.tip(), c.trunk[h - 1].hash()));
    }
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), c.side.hash()));
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), c.trunk[4].hash()));
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), unknown_hash()));
    CHECK_FALSE(block_request_allowed(c.index(), unknown_hash(), c.trunk[0].hash()));
}

TEST_CASE("block_request_allowed admits the block validated ahead while its parent is the tip", "[chain_data]") {
    served_chain c;
    auto& chain = c.fixture.chain();
    // Height 5, on the tip at 4: a header, then a stored body.
    auto const& ahead = c.trunk[4];
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), ahead.hash(), ahead.hash()));
    REQUIRE(run_on_own_context(chain.store_block(test::to_light(ahead), 5)) == error::success);
    CHECK(block_request_allowed(c.index(), c.tip(), ahead.hash(), ahead.hash()));

    // Not the block noted, or none noted: refused, as any block above the tip.
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), ahead.hash(), c.trunk[5].hash()));
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), ahead.hash(), std::nullopt));
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), ahead.hash()));

    // Noted and stored, and its parent is not the tip: one block further up,
    // a block on another branch, and a tip below the block's parent.
    REQUIRE(run_on_own_context(chain.store_block(test::to_light(c.trunk[5]), 6)) == error::success);
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), c.trunk[5].hash(), c.trunk[5].hash()));
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), c.side.hash(), c.side.hash()));
    CHECK_FALSE(block_request_allowed(c.index(), c.trunk[2].hash(), ahead.hash(), ahead.hash()));
    // From the tip that is its parent, each of them is.
    CHECK(block_request_allowed(c.index(), ahead.hash(), c.trunk[5].hash(), c.trunk[5].hash()));
    CHECK(block_request_allowed(c.index(), c.trunk[1].hash(), c.side.hash(), c.side.hash()));
    CHECK_FALSE(block_request_allowed(c.index(), unknown_hash(), ahead.hash(), ahead.hash()));
    CHECK_FALSE(block_request_allowed(c.index(), c.tip(), unknown_hash(), unknown_hash()));

    // The connected chain is served whatever is noted.
    CHECK(block_request_allowed(c.index(), c.tip(), domain::chain::block::genesis_regtest().hash(), ahead.hash()));
    for (size_t h = 1; h <= 4; ++h) {
        CAPTURE(h);
        CHECK(block_request_allowed(c.index(), c.tip(), c.trunk[h - 1].hash(), ahead.hash()));
        CHECK(block_request_allowed(c.index(), c.tip(), c.trunk[h - 1].hash(), std::nullopt));
    }
}

TEST_CASE("getheaders is answered with the connected chain after the locator", "[chain_data]") {
    served_chain c;
    loopback_peer peer;
    domain::message::get_headers const request({c.trunk[0].hash()}, null_hash);
    CHECK(serve(peer, node::handlers::chain_data::handle_get_headers(c.fixture.chain(), *peer.session, request)) ==
        node::message_result::handled);

    auto const sent = peer.received();
    REQUIRE(sent.size() == 1);
    REQUIRE(sent[0].command == domain::message::headers::command);
    byte_reader reader(sent[0].payload);
    auto const headers = domain::message::headers::from_data(reader, peer.session->negotiated_version());
    REQUIRE(headers);
    CHECK(c.hashes(headers->elements()) == c.trunk_hashes(2, 4));
}

TEST_CASE("headers_after_locator answers one chain, the one ending at the tip it is given", "[chain_data]") {
    served_chain c;
    // A reorganization changes the tip between a peer's locator and the
    // answer. The answer walks back from the tip it was given, so it is one
    // chain whichever that tip is: from the side branch's tip, a locator on
    // the trunk past the fork is not on it, and the answer starts after
    // genesis and ends at the side block.
    auto const from_side = headers_after_locator(c.index(), c.side.hash(), {c.trunk[3].hash()}, null_hash);
    CHECK(c.hashes(from_side) == hash_list{c.trunk[0].hash(), c.trunk[1].hash(), c.side.hash()});
    for (auto const& tip : {c.tip(), c.side.hash()}) {
        auto const headers = headers_after_locator(c.index(), tip, {c.side.hash(), c.trunk[3].hash()}, null_hash);
        for (size_t i = 1; i < headers.size(); ++i) {
            CHECK(headers[i].previous_block_hash() == domain::chain::hash(headers[i - 1]));
        }
    }
}

TEST_CASE("getheaders from a peer on a branch that lost a reorganization is answered, not refused", "[chain_data]") {
    served_chain c;
    loopback_peer peer;
    // The peer's best is the side block, which the connected chain left.
    domain::message::get_headers const request({c.side.hash(), c.trunk[0].hash()}, null_hash);
    CHECK(serve(peer, node::handlers::chain_data::handle_get_headers(c.fixture.chain(), *peer.session, request)) ==
        node::message_result::handled);

    auto const sent = peer.received();
    REQUIRE(sent.size() == 1);
    REQUIRE(sent[0].command == domain::message::headers::command);
    byte_reader reader(sent[0].payload);
    auto const headers = domain::message::headers::from_data(reader, peer.session->negotiated_version());
    REQUIRE(headers);
    CHECK(c.hashes(headers->elements()) == c.trunk_hashes(2, 4));
}

TEST_CASE("getdata sends the requested connected blocks and a notfound for the rest", "[chain_data]") {
    served_chain c;
    loopback_peer peer;
    using domain::message::inventory_vector;
    using type_id = inventory_vector::type_id;
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const request = domain::message::get_data::create({
        {type_id::block, genesis.hash()},                                   // never downloaded
        {type_id::block, c.trunk[1].hash()},
        {type_id::transaction, c.trunk[0].transactions().front().hash()},   // confirmed, not pooled
        {type_id::block, c.side.hash()},                                    // off the connected chain
        {type_id::compact_block, c.trunk[3].hash()},                        // the tip: a cmpctblock
        {type_id::block, c.trunk[4].hash()},                                // header only
        {type_id::block, unknown_hash()}});
    REQUIRE(request);
    CHECK(serve(peer, node::handlers::chain_data::handle_get_data(c.fixture.chain(), *peer.session, *request)) ==
        node::message_result::handled);

    auto const sent = peer.received();
    REQUIRE(sent.size() == 4);
    auto const version = peer.session->negotiated_version();
    hash_list blocks;
    for (size_t i = 0; i < 2; ++i) {
        REQUIRE(sent[i].command == domain::message::block::command);
        byte_reader block_reader(sent[i].payload);
        auto const block = domain::message::block::from_data(block_reader, version);
        REQUIRE(block);
        blocks.push_back(block->hash());
    }
    CHECK(blocks == hash_list{genesis.hash(), c.trunk[1].hash()});
    CHECK(sent[0].payload == to_data_chunk(genesis));

    REQUIRE(sent[2].command == domain::message::compact_block::command);
    byte_reader compact_reader(sent[2].payload);
    auto const compact = domain::message::compact_block::from_data(compact_reader, version);
    REQUIRE(compact);
    CHECK(domain::chain::hash(compact->header()) == c.trunk[3].hash());

    REQUIRE(sent[3].command == domain::message::not_found::command);
    byte_reader reader(sent[3].payload);
    auto const missing = domain::message::not_found::from_data(reader, peer.session->negotiated_version());
    REQUIRE(missing);
    CHECK(missing->inventories() == inventory_vector::list{
        {type_id::transaction, c.trunk[0].transactions().front().hash()},
        {type_id::block, c.side.hash()},
        {type_id::block, c.trunk[4].hash()},
        {type_id::block, unknown_hash()}});
}

TEST_CASE("getdata for a filtered block is ignored by a node that does not offer bloom filters", "[chain_data]") {
    served_chain c;
    loopback_peer peer;
    using type_id = domain::message::inventory_vector::type_id;
    auto const request = domain::message::get_data::create({
        {type_id::filtered_block, c.trunk[1].hash()},
        {type_id::filtered_block, unknown_hash()}});
    REQUIRE(request);
    CHECK(serve(peer, node::handlers::chain_data::handle_get_data(c.fixture.chain(), *peer.session, *request)) ==
        node::message_result::handled);
    CHECK(peer.received().empty());
}

TEST_CASE("getheaders with a locator longer than BCHN accepts disconnects the peer", "[chain_data]") {
    served_chain c;
    loopback_peer peer;
    hash_list locator(max_get_headers_locator, c.trunk[0].hash());
    domain::message::get_headers const accepted(locator, null_hash);
    CHECK(serve(peer, node::handlers::chain_data::handle_get_headers(c.fixture.chain(), *peer.session, accepted)) ==
        node::message_result::handled);

    locator.push_back(c.trunk[0].hash());
    domain::message::get_headers const refused(locator, null_hash);
    CHECK(serve(peer, node::handlers::chain_data::handle_get_headers(c.fixture.chain(), *peer.session, refused)) ==
        node::message_result::disconnect);

    // Only the accepted request was answered.
    auto const sent = peer.received();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].command == domain::message::headers::command);
}

// -----------------------------------------------------------------------------
// Compact blocks (BIP152)
// -----------------------------------------------------------------------------

TEST_CASE("a compact block request is answered with a cmpctblock near the tip and in full below",
          "[chain_data][compact_blocks]") {
    // Eight connected blocks: height 3 is five below the tip, height 2 six.
    test::chain_fixture fixture{"chain_data_compact_depth"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto const base_time = uint32_t(zulu_time()) - 40u * test::block_spacing;
    std::vector<domain::chain::block> trunk;
    auto prev = domain::chain::block::genesis_regtest().hash();
    for (uint32_t h = 1; h <= 8; ++h) {
        trunk.push_back(test::mine_block(prev, h, base_time + h * test::block_spacing, 0, {}, 0));
        prev = trunk.back().hash();
    }
    REQUIRE(fixture.organizer().add_headers(test::headers_of(trunk)).headers_added == trunk.size());
    test::persist_headers(fixture, trunk, 1);
    test::connect_bodies(fixture, trunk, 1);
    REQUIRE(fixture.chain().chain_view()->connected_tip_height == 8u);

    loopback_peer peer;
    using type_id = domain::message::inventory_vector::type_id;
    auto const request = domain::message::get_data::create({
        {type_id::compact_block, trunk[2].hash()},
        {type_id::compact_block, trunk[1].hash()}});
    REQUIRE(request);
    CHECK(serve(peer, node::handlers::chain_data::handle_get_data(fixture.chain(), *peer.session, *request)) ==
        node::message_result::handled);

    auto const sent = peer.received();
    REQUIRE(sent.size() == 2);
    auto const version = peer.session->negotiated_version();
    REQUIRE(sent[0].command == domain::message::compact_block::command);
    byte_reader compact_reader(sent[0].payload);
    auto const compact = domain::message::compact_block::from_data(compact_reader, version);
    REQUIRE(compact);
    CHECK(compact_reader.remaining_size() == 0);
    CHECK(domain::chain::hash(compact->header()) == trunk[2].hash());
    // The coinbase is prefilled; the block holds nothing else.
    REQUIRE(compact->transactions().size() == 1);
    CHECK(compact->transactions().front().index() == 0);
    CHECK(compact->transactions().front().transaction() == trunk[2].transactions().front());
    CHECK(compact->short_ids().empty());

    REQUIRE(sent[1].command == domain::message::block::command);
    byte_reader block_reader(sent[1].payload);
    auto const block = domain::message::block::from_data(block_reader, version);
    REQUIRE(block);
    CHECK(block->hash() == trunk[1].hash());
}

TEST_CASE("block_transactions_for answers the requested positions in order", "[chain_data][compact_blocks]") {
    domain::chain::transaction::list transactions{
        {1, 0, {}, {}}, {2, 0, {}, {}}, {3, 0, {}, {}}, {4, 0, {}, {}}};
    domain::message::block const block{{1, null_hash, null_hash, 1, 1, 1}, transactions};
    using node::handlers::chain_data::block_transactions_for;

    auto const request = domain::message::get_block_transactions::create(block.hash(), {1, 3});
    REQUIRE(request);
    auto const reply = block_transactions_for(block, *request);
    REQUIRE(reply);
    CHECK(reply->block_hash() == block.hash());
    CHECK((reply->transactions() == domain::chain::transaction::list{transactions[1], transactions[3]}));

    // A position past the block, and a request for another block.
    auto const past = domain::message::get_block_transactions::create(block.hash(), {0, 4});
    REQUIRE(past);
    CHECK_FALSE(block_transactions_for(block, *past));
    auto const other = domain::message::get_block_transactions::create(unknown_hash(), {0});
    REQUIRE(other);
    CHECK_FALSE(block_transactions_for(block, *other));
}

TEST_CASE("getblocktxn is answered from a connected block, and a block not served is not answered",
          "[chain_data][compact_blocks]") {
    served_chain c;
    loopback_peer peer;
    auto const ask = [&](hash_digest const& hash) {
        auto const request = domain::message::get_block_transactions::create(hash, {0});
        REQUIRE(request);
        return serve(peer, node::handlers::chain_data::handle_get_block_transactions(
            c.fixture.chain(), *peer.session, *request));
    };
    // Off the connected chain, header only, and unknown: nothing is sent.
    CHECK(ask(c.side.hash()) == node::message_result::handled);
    CHECK(ask(c.trunk[4].hash()) == node::message_result::handled);
    CHECK(ask(unknown_hash()) == node::message_result::handled);
    CHECK(ask(c.trunk[1].hash()) == node::message_result::handled);

    auto const sent = peer.received();
    REQUIRE(sent.size() == 1);
    REQUIRE(sent[0].command == domain::message::block_transactions::command);
    byte_reader reader(sent[0].payload);
    auto const reply = domain::message::block_transactions::from_data(reader, peer.session->negotiated_version());
    REQUIRE(reply);
    CHECK(reader.remaining_size() == 0);
    CHECK(reply->block_hash() == c.trunk[1].hash());
    CHECK(reply->transactions() == domain::chain::transaction::list{c.trunk[1].transactions().front()});
}

TEST_CASE("the block validated ahead of its connect is served by getdata and getblocktxn",
          "[chain_data][compact_blocks]") {
    served_chain c;
    auto& chain = c.fixture.chain();
    auto const& ahead = c.trunk[4];
    REQUIRE(run_on_own_context(chain.store_block(test::to_light(ahead), 5)) == error::success);

    loopback_peer peer;
    using type_id = domain::message::inventory_vector::type_id;
    auto const get_data = domain::message::get_data::create({
        {type_id::compact_block, ahead.hash()},
        {type_id::block, ahead.hash()}});
    REQUIRE(get_data);
    auto const get_transactions = domain::message::get_block_transactions::create(ahead.hash(), {0});
    REQUIRE(get_transactions);
    auto const ask = [&] {
        CHECK(serve(peer, node::handlers::chain_data::handle_get_data(chain, *peer.session, *get_data)) ==
            node::message_result::handled);
        CHECK(serve(peer, node::handlers::chain_data::handle_get_block_transactions(
            chain, *peer.session, *get_transactions)) == node::message_result::handled);
        return peer.received();
    };

    // Stored and not noted: as any block above the tip, a notfound for both
    // entries and no blocktxn.
    auto const before = ask();
    REQUIRE(before.size() == 1u);
    CHECK(before[0].command == domain::message::not_found::command);

    chain.note_validated_ahead(ahead.hash());
    auto const sent = ask();
    REQUIRE(sent.size() == 3u);
    auto const version = peer.session->negotiated_version();
    REQUIRE(sent[0].command == domain::message::compact_block::command);
    byte_reader compact_reader(sent[0].payload);
    auto const compact = domain::message::compact_block::from_data(compact_reader, version);
    REQUIRE(compact);
    CHECK(domain::chain::hash(compact->header()) == ahead.hash());
    REQUIRE(compact->transactions().size() == 1u);
    CHECK(compact->transactions().front().transaction() == ahead.transactions().front());

    REQUIRE(sent[1].command == domain::message::block::command);
    byte_reader block_reader(sent[1].payload);
    auto const block = domain::message::block::from_data(block_reader, version);
    REQUIRE(block);
    CHECK(block->hash() == ahead.hash());

    REQUIRE(sent[2].command == domain::message::block_transactions::command);
    byte_reader reply_reader(sent[2].payload);
    auto const reply = domain::message::block_transactions::from_data(reply_reader, version);
    REQUIRE(reply);
    CHECK(reply->block_hash() == ahead.hash());
    CHECK(reply->transactions() == domain::chain::transaction::list{ahead.transactions().front()});

    // Another block noted since: refused again.
    chain.note_validated_ahead(c.trunk[5].hash());
    auto const after = ask();
    REQUIRE(after.size() == 1u);
    CHECK(after[0].command == domain::message::not_found::command);
}

TEST_CASE("the announcement full_node installs sends a block on the tip only as a cmpctblock to a high-bandwidth peer",
          "[chain_data][tip_announcement][compact_blocks]") {
    served_chain c;
    auto& chain = c.fixture.chain();
    auto const& ahead = c.trunk[4];
    REQUIRE(run_on_own_context(chain.store_block(test::to_light(ahead), 5)) == error::success);

    // Built from the stored block, read before its connect.
    node::sync::compact_block_source const compact =
        [&chain](hash_digest const& hash) -> ::asio::awaitable<domain::message::compact_block::const_ptr> {
            auto const block = co_await chain.fetch_block(hash);
            if ( ! block) {
                co_return nullptr;
            }
            co_return std::make_shared<domain::message::compact_block const>(
                domain::message::compact_block::factory_from_block(*block->first));
        };
    loopback_peer high;
    loopback_peer by_headers;
    high.session->set_prefers_headers(true);
    high.session->set_prefers_compact_blocks(true);
    by_headers.session->set_prefers_headers(true);
    auto const announce = [&](loopback_peer& peer, hash_digest const& tip, std::optional<hash_digest>& last) {
        auto done = ::asio::co_spawn(peer.ioc,
            node::sync::announce_tip(chain, *peer.session, tip, last, compact), ::asio::use_future);
        REQUIRE(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
        done.get();
        return peer.received();
    };

    // The block on the tip: its cmpctblock to the high-bandwidth peer, and
    // nothing yet to the other, which is still owed it.
    std::optional<hash_digest> high_last = c.tip();
    auto const to_high = announce(high, ahead.hash(), high_last);
    REQUIRE(to_high.size() == 1u);
    REQUIRE(to_high[0].command == domain::message::compact_block::command);
    byte_reader reader(to_high[0].payload);
    auto const sent = domain::message::compact_block::from_data(reader, high.session->negotiated_version());
    REQUIRE(sent);
    CHECK(domain::chain::hash(sent->header()) == ahead.hash());
    CHECK(high_last == ahead.hash());

    std::optional<hash_digest> headers_last = c.tip();
    CHECK(announce(by_headers, ahead.hash(), headers_last).empty());
    CHECK(headers_last == c.tip());

    // The connected tip, as before: headers to the peer that asked for them.
    std::optional<hash_digest> from_parent = c.trunk[2].hash();
    auto const connected = announce(by_headers, c.tip(), from_parent);
    REQUIRE(connected.size() == 1u);
    CHECK(connected[0].command == domain::message::headers::command);
    CHECK(from_parent == c.tip());
}

TEST_CASE("getblocktxn for no transaction, or past the block, disconnects the peer",
          "[chain_data][compact_blocks]") {
    served_chain c;
    loopback_peer peer;
    for (auto const& indexes : {std::vector<uint64_t>{}, std::vector<uint64_t>{0, 1}}) {
        CAPTURE(indexes.size());
        auto const request = domain::message::get_block_transactions::create(c.trunk[1].hash(), indexes);
        REQUIRE(request);
        CHECK(serve(peer, node::handlers::chain_data::handle_get_block_transactions(
            c.fixture.chain(), *peer.session, *request)) == node::message_result::disconnect);
    }
    CHECK(peer.received().empty());
}

TEST_CASE("the cmpctblock of a tip is built once and shared", "[chain_data][tip_announcement][compact_blocks]") {
    served_chain c;
    node::sync::compact_tip_source source(c.fixture.chain());

    // The source's own task, and the peers' services that ask it.
    ::asio::io_context io;
    std::stop_source stop;
    // Ended on every way out of the case, a failed REQUIRE among them: a
    // thread left running would end the whole run, not this case.
    struct io_thread {
        ::asio::io_context& io;
        std::stop_source& stop;
        ::asio::executor_work_guard<::asio::io_context::executor_type> guard{::asio::make_work_guard(io)};
        std::thread runner{[this] { io.run(); }};

        ~io_thread() {
            stop.request_stop();
            // Not left to the source ending: a case that failed because it
            // did not end would wait here for it.
            io.stop();
            runner.join();
        }
    } const thread{io, stop};
    auto running = ::asio::co_spawn(io, source.run(stop.get_token()), ::asio::use_future);
    auto const ask = [&](hash_digest const& hash) {
        auto answer = ::asio::co_spawn(io, source.get(hash), ::asio::use_future);
        REQUIRE(answer.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        return answer.get();
    };

    auto const tip = ask(c.trunk[3].hash());
    REQUIRE(tip);
    CHECK(domain::chain::hash(tip->header()) == c.trunk[3].hash());
    REQUIRE(tip->transactions().size() == 1);
    CHECK(tip->transactions().front().transaction() == c.trunk[3].transactions().front());
    // The same one, not built again: same nonce, same short IDs.
    CHECK(ask(c.trunk[3].hash()) == tip);

    // The next tip replaces it; a block the node does not hold gives nothing.
    auto const next = ask(c.trunk[2].hash());
    REQUIRE(next);
    CHECK(next != tip);
    CHECK(domain::chain::hash(next->header()) == c.trunk[2].hash());
    CHECK_FALSE(ask(unknown_hash()));

    // Once it has ended, whoever asks is told there is none, and does not wait.
    stop.request_stop();
    REQUIRE(running.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    CHECK_FALSE(ask(c.trunk[3].hash()));
}

namespace {

// A session whose writer has not started: what is queued for the peer stays
// queued, as for a peer that is not reading. The test holds the other end of
// the socket and starts the writer when it wants to read.
struct idle_peer {
    ::asio::io_context io;
    ::asio::io_context client_io;
    ::asio::ip::tcp::socket client{client_io};
    network::peer_session::ptr session;

    idle_peer() {
        network::settings settings;
        settings.identifier = 0xdab5bffa;   // regtest
        ::asio::ip::tcp::acceptor acceptor(io, {::asio::ip::address_v4::loopback(), 0});
        ::asio::ip::tcp::socket server(io);
        client.connect(acceptor.local_endpoint());
        acceptor.accept(server);
        session = std::make_shared<network::peer_session>(std::move(server), settings, true);
    }

    template <typename Message>
    network::raw_message wire(Message const& message) const {
        network::raw_message raw;
        raw.payload = to_data_chunk(message, session->negotiated_version());
        raw.heading = domain::message::heading(0xdab5bffa, Message::command, uint32_t(raw.payload.size()), 0);
        return raw;
    }

    // The command of each message the writer puts on the socket, `count` of them.
    std::vector<std::string> read_commands(size_t count) {
        std::vector<std::string> out;
        for (size_t i = 0; i < count; ++i) {
            data_chunk heading(24);
            ::asio::read(client, ::asio::buffer(heading));
            char command[13] = {};
            std::memcpy(command, heading.data() + 4, 12);
            uint32_t length = 0;
            std::memcpy(&length, heading.data() + 16, 4);
            data_chunk payload(length);
            if (length > 0) ::asio::read(client, ::asio::buffer(payload));
            out.emplace_back(command);
        }
        return out;
    }
};

void register_chain_data(node::message_dispatcher& dispatcher, blockchain::block_chain& chain) {
    dispatcher.register_served_handler<domain::message::get_headers>(
        [&chain](network::peer_session& peer, domain::message::get_headers const& request) {
            return node::handlers::chain_data::handle_get_headers(chain, peer, request);
        });
    dispatcher.register_served_handler<domain::message::get_data>(
        [&chain](network::peer_session& peer, domain::message::get_data const& request) {
            return node::handlers::chain_data::handle_get_data(chain, peer, request);
        });
    dispatcher.register_handler<domain::message::ping>(node::handlers::ping::handle);
}

} // namespace

TEST_CASE("serving blocks to a peer that is not reading does not hold its pings", "[chain_data][service]") {
    served_chain c;
    idle_peer peer;
    node::message_dispatcher dispatcher;
    register_chain_data(dispatcher, c.fixture.chain());

    // More blocks requested than any outbound queue holds while nothing
    // drains it, so serving them waits.
    using type_id = domain::message::inventory_vector::type_id;
    domain::message::inventory_vector::list wanted;
    for (size_t round = 0; round < 30; ++round) {
        for (size_t h = 1; h <= 4; ++h) {
            wanted.emplace_back(type_id::block, c.trunk[h - 1].hash());
        }
    }
    auto const request = domain::message::get_data::create(wanted);
    REQUIRE(request);

    auto service = ::asio::co_spawn(peer.io, dispatcher.serve(*peer.session), ::asio::use_future);
    // The read loop's order: the request, then a ping.
    auto reading = ::asio::co_spawn(peer.io, [&]() -> ::asio::awaitable<bool> {
        if ( ! co_await dispatcher.dispatch(*peer.session, peer.wire(*request))) co_return false;
        co_return co_await dispatcher.dispatch(*peer.session, peer.wire(domain::message::ping{7}));
    }, ::asio::use_future);
    // Until the service has filled the data queue and waits on it.
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline) {
        peer.io.poll();
    }

    // The read loop went on to the ping and answered it, while the service
    // is still waiting to queue the blocks.
    REQUIRE(reading.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    CHECK(reading.get());
    CHECK(service.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);

    // Once the peer reads, the pong goes out first, then every block in order.
    std::thread runner([&] {
        ::asio::co_spawn(peer.io, [session = peer.session]() -> ::asio::awaitable<void> {
            (void)co_await session->run();
        }, ::asio::detached);
        peer.io.run();
    });
    auto const commands = peer.read_commands(1 + wanted.size());
    CHECK(commands.front() == domain::message::pong::command);
    CHECK(std::count(commands.begin() + 1, commands.end(), domain::message::block::command) ==
        std::ptrdiff_t(wanted.size()));

    // Stopping the session ends the service: nothing is left behind.
    peer.session->stop();
    runner.join();
    REQUIRE(service.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    service.get();
}

TEST_CASE("a peer with too many requests pending is disconnected, and the service ends on stop",
          "[chain_data][service]") {
    served_chain c;
    idle_peer peer;
    node::message_dispatcher dispatcher;
    register_chain_data(dispatcher, c.fixture.chain());
    auto const request = peer.wire(domain::message::get_headers({c.trunk[0].hash()}, null_hash));

    // No service running: what is admitted stays queued.
    auto admitted = ::asio::co_spawn(peer.io, [&]() -> ::asio::awaitable<size_t> {
        size_t count = 0;
        while (count <= network::peer_session::served_requests_capacity &&
               co_await dispatcher.dispatch(*peer.session, request)) {
            ++count;
        }
        co_return count;
    }, ::asio::use_future);
    peer.io.run();
    CHECK(admitted.get() == network::peer_session::served_requests_capacity);

    // A service waiting on an empty queue is woken by the stop.
    std::error_code ec;
    while (peer.session->served_requests().try_receive(ec)) {}
    peer.io.restart();
    auto service = ::asio::co_spawn(peer.io, dispatcher.serve(*peer.session), ::asio::use_future);
    peer.io.poll();
    CHECK(service.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
    peer.session->stop();
    peer.io.run();
    REQUIRE(service.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    service.get();
}
