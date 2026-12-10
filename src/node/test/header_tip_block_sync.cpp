// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "sync_harness.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>

#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <kth/blockchain/local_block_admission.hpp>
#include <kth/blockchain/pools/mempool.hpp>
#include <kth/domain/chain/chain_state.hpp>
#include <kth/domain/constants/functions.hpp>
#include <kth/domain/message/compact_block.hpp>
#include <kth/domain/message/get_data.hpp>
#include <kth/domain/message/get_headers.hpp>
#include <kth/domain/message/headers.hpp>
#include <kth/domain/message/inventory.hpp>
#include <kth/domain/message/messages.hpp>
#include <kth/domain/message/ping.hpp>
#include <kth/domain/message/version.hpp>
#include <kth/network/settings.hpp>
#include <kth/network/protocols_coro.hpp>
#include <kth/node/detail/header_ingest.hpp>
#include <kth/node/detail/p2p_node_test_seam.hpp>
#include <kth/node/sync/compact_blocks.hpp>
#if defined(KTH_WITH_EXPERIMENTAL_BLOCK_RELAY)
#include <kth/node/sync/experimental_relay.hpp>
#endif
#include <kth/node/sync/tip_announcement.hpp>
#include <kth/node/p2p_node.hpp>
#include <kth/node/sync/orchestrator.hpp>

using namespace kth;
using namespace kth::node;
using namespace kth::node::sync;
using namespace kth::test;

// =============================================================================
// The header walk through the real orchestrator (#705, #706, #710)
// =============================================================================
//
// The real sync_orchestrator, the real coordinator, the real organizer over a
// real chain, and peers that are real sessions over loopback sockets. What the
// node sends them is read off the socket — so a control that says "a getheaders
// went out, from this tip" is reading the bytes the node put on the wire. What
// they send back enters through p2p_node::observe_block_message, the entry the
// read loop hands every message to.
//
// Nothing in here correlates a `headers` with a `getheaders`, because nothing in
// the node does: each answer is just a message from a peer, and the walk makes
// of it what the organizer says about it.

namespace {

using peer_ptr = network::peer_session::ptr;

// Swap the default logger for one that keeps what was written.
struct captured_log {
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink;
    std::shared_ptr<spdlog::logger> installed;
    std::shared_ptr<spdlog::logger> previous;

    captured_log()
        // Large enough that nothing these cases count can be evicted before
        // they count it: the coordinator's stop bridge alone writes several
        // lines every 100ms.
        : sink(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(262144))
        , installed(std::make_shared<spdlog::logger>("captured", sink))
        , previous(spdlog::default_logger()) {
        installed->set_level(spdlog::level::trace);
        spdlog::set_default_logger(installed);
    }

    ~captured_log() { spdlog::set_default_logger(previous); }

    captured_log(captured_log const&) = delete;
    captured_log& operator=(captured_log const&) = delete;

    void dump(std::string const& name) const {
        auto const path = std::filesystem::temp_directory_path() / ("kth_" + name + "_dump.log");
        std::ofstream out(path, std::ios::trunc);
        for (auto const& line : sink->last_formatted()) {
            out << line;
        }
        UNSCOPED_INFO("orchestrator log written to " << path.string());
    }

    [[nodiscard]] size_t first_index(std::string_view needle) const {
        auto const lines = sink->last_formatted();
        for (size_t i = 0; i < lines.size(); ++i) {
            if (lines[i].find(needle) != std::string::npos) return i;
        }
        return std::string::npos;
    }

    [[nodiscard]] size_t count(std::string_view needle) const {
        size_t n = 0;
        for (auto const& line : sink->last_formatted()) {
            if (line.find(needle) != std::string::npos) ++n;
        }
        return n;
    }
};

// Keeps the threads that wrote a line carrying `needle`.
struct writer_threads final : spdlog::sinks::base_sink<std::mutex> {
    explicit writer_threads(std::string needle) : needle_(std::move(needle)) {}

    [[nodiscard]] std::set<std::thread::id> seen() {
        std::lock_guard const lock(mutex_);
        return threads_;
    }

    // Drop what was seen so far, so that only what writes from here on counts.
    void forget() {
        std::lock_guard const lock(mutex_);
        threads_.clear();
    }

protected:
    void sink_it_(spdlog::details::log_msg const& msg) override {
        if (std::string_view(msg.payload.data(), msg.payload.size()).find(needle_) != std::string_view::npos) {
            threads_.insert(std::this_thread::get_id());
        }
    }

    void flush_() override {}

private:
    std::string needle_;
    std::set<std::thread::id> threads_;
};

// Every thread of the pool, each caught once: no handler returns before all of
// them have started, so no thread can take two.
std::set<std::thread::id> threads_of(threadpool& pool) {
    auto const expected = pool.size();
    std::mutex mutex;
    std::condition_variable all_in;
    std::set<std::thread::id> threads;
    std::vector<std::future<void>> handlers;
    for (size_t i = 0; i < expected; ++i) {
        handlers.push_back(::asio::post(pool.get_executor(), std::packaged_task<void()>([&] {
            std::unique_lock lock(mutex);
            threads.insert(std::this_thread::get_id());
            all_in.notify_all();
            all_in.wait(lock, [&] { return threads.size() == expected; });
        })));
    }
    for (auto& handler : handlers) {
        handler.get();
    }
    return threads;
}

network::settings node_settings(std::string const& tag) {
    network::settings settings;
    settings.identifier = 0xdab5bffa;           // regtest
    settings.protocol_maximum = 70015;
    settings.user_agent = "/KTH-header-tip-test:1/";
    settings.inbound_port = 0;
    settings.inbound_connections = 0;
    settings.outbound_connections = 0;          // nothing dials out
    settings.threads = 1;
    settings.hosts_file = std::filesystem::temp_directory_path() / ("kth_" + tag + "_hosts_nonexistent.dat");
    settings.banlist_file = std::filesystem::temp_directory_path() / ("kth_" + tag + "_banlist_nonexistent.dat");
    // Each case its own, and fresh: the node saves the peer database when it
    // stops, and the default shared file would carry one case's scores into
    // the next run's.
    auto const peers = std::filesystem::temp_directory_path() / ("kth_" + tag + "_peers.dat");
    std::filesystem::remove(peers);
    settings.peers_file = peers;
    return settings;
}

// Wait for a condition, bounded, returning the moment it is true.
bool wait_until(std::function<bool()> const& done, std::chrono::milliseconds limit) {
    auto const deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return done();
}

// A peer session on one end of a loopback connection, run on a thread of its
// own; the test holds the other end and reads what the node sends.
struct wire_peer {
    ::asio::io_context ioc;
    ::asio::io_context client_ioc;          // owns the test's end; never run
    ::asio::ip::tcp::socket client{client_ioc};
    peer_ptr session;
    ::asio::executor_work_guard<::asio::io_context::executor_type> guard{::asio::make_work_guard(ioc)};
    std::thread runner;

    // Running from the start: what the node sends is written to the socket as
    // soon as it is queued.
    wire_peer(network::settings const& config, uint64_t nonce, uint32_t claimed_height)
        : wire_peer(config, nonce, claimed_height, false) {
        start();
    }

    // The session not running until start(): its outbound queue fills and
    // nothing drains it, as for a peer whose socket is backed up. Its context
    // runs from the start all the same, as every session's does on a node —
    // a stop() has work to complete on it.
    wire_peer(network::settings const& config, uint64_t nonce, uint32_t claimed_height, bool /*deferred*/) {
        ::asio::ip::tcp::acceptor acceptor(ioc, {::asio::ip::address_v4::loopback(), 0});
        ::asio::ip::tcp::socket server(ioc);
        client.connect(acceptor.local_endpoint());
        acceptor.accept(server);

        session = std::make_shared<network::peer_session>(std::move(server), config, false);
        session->set_nonce(nonce);
        domain::message::version version;
        version.set_start_height(claimed_height);
        session->set_peer_version(std::make_shared<domain::message::version const>(std::move(version)));
        runner = std::thread([this] { ioc.run(); });
    }

    void start() {
        ::asio::co_spawn(ioc, [peer = session]() -> ::asio::awaitable<void> {
            (void)co_await peer->run();
        }, ::asio::detached);
    }

    // Fill the outbound queue to capacity with pings, on the session's own
    // context. Answers how many it holds.
    size_t fill_outbound() {
        auto filled = ::asio::co_spawn(ioc, [peer = session]() -> ::asio::awaitable<size_t> {
            for (size_t i = 0; i < network::peer_session::outbound_capacity; ++i) {
                auto const ec = co_await peer->send(domain::message::ping{uint64_t(i)});
                if (ec != error::success) co_return i;
            }
            co_return network::peer_session::outbound_capacity;
        }, ::asio::use_future);
        REQUIRE(filled.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
        return filled.get();
    }

    // One message the node wrote to the socket: its command, and for a
    // getheaders the first hash of its locator.
    struct sent_message {
        std::string command;
        std::optional<hash_digest> locator;
        data_chunk payload;
    };

    // Every message the node writes from now until nothing more arrives for
    // `quiet`.
    std::vector<sent_message> sent_until_quiet(std::chrono::milliseconds quiet) {
        std::vector<sent_message> out;
        while (true) {
            data_chunk heading(24);
            if ( ! read_exact(heading, std::chrono::steady_clock::now() + quiet)) return out;
            char command[13] = {};
            std::memcpy(command, heading.data() + 4, 12);
            uint32_t length = 0;
            std::memcpy(&length, heading.data() + 16, 4);
            data_chunk payload(length);
            if (length > 0 && ! read_exact(payload, std::chrono::steady_clock::now() + quiet)) return out;

            sent_message message{command, std::nullopt, payload};
            if (message.command == domain::message::get_headers::command) {
                byte_reader reader(payload);
                auto parsed = domain::message::get_headers::from_data(reader, session->negotiated_version());
                REQUIRE(parsed.has_value());
                REQUIRE_FALSE(parsed->start_hashes().empty());
                message.locator = parsed->start_hashes().front();
            }
            out.push_back(std::move(message));
        }
    }

    ~wire_peer() {
        session->stop();
        std::error_code ignored;
        client.close(ignored);
        guard.reset();
        ioc.stop();
        if (runner.joinable()) runner.join();
    }

    wire_peer(wire_peer const&) = delete;
    wire_peer& operator=(wire_peer const&) = delete;

    // The complete locator of the next getheaders on the wire.
    // Nothing when none arrives in time.
    std::optional<hash_list> next_locator(std::chrono::milliseconds limit) {
        auto const deadline = std::chrono::steady_clock::now() + limit;
        while (true) {
            data_chunk heading(24);
            if ( ! read_exact(heading, deadline)) return std::nullopt;

            char command[13] = {};
            std::memcpy(command, heading.data() + 4, 12);
            uint32_t length = 0;
            std::memcpy(&length, heading.data() + 16, 4);

            data_chunk payload(length);
            if (length > 0 && ! read_exact(payload, deadline)) return std::nullopt;

            if (std::string(command) != domain::message::get_headers::command) {
                continue;
            }
            byte_reader reader(payload);
            auto parsed = domain::message::get_headers::from_data(reader, session->negotiated_version());
            REQUIRE(parsed.has_value());
            REQUIRE_FALSE(parsed->start_hashes().empty());
            return parsed->start_hashes();
        }
    }


    std::optional<hash_digest> next_getheaders(std::chrono::milliseconds limit) {
        auto const locator = next_locator(limit);
        if ( ! locator) return std::nullopt;
        return locator->front();
    }

    bool read_exact(data_chunk& out, std::chrono::steady_clock::time_point deadline) {
        while (client.available() < out.size()) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ::asio::read(client, ::asio::buffer(out));
        return true;
    }

    // What arrives from this peer, through the read loop's own entry point.
    network::raw_message message(std::string_view command, data_chunk payload) const {
        network::raw_message raw;
        raw.heading = domain::message::heading(0xdab5bffa, command, uint32_t(payload.size()), 0);
        raw.payload = std::move(payload);
        return raw;
    }

    network::raw_message headers(std::vector<domain::chain::block> const& blocks) const {
        std::vector<domain::chain::header> elements;
        for (auto const& blk : blocks) {
            elements.push_back(blk.header());
        }
        return raw_headers(elements);
    }

    // Headers as given, whether or not they belong to any block.
    network::raw_message raw_headers(std::vector<domain::chain::header> const& carried) const {
        domain::message::header::list elements(carried.begin(), carried.end());
        auto built = domain::message::headers::create(std::move(elements));
        REQUIRE(built.has_value());
        auto const version = session->negotiated_version();
        data_chunk out(built->serialized_size(version));
        byte_writer writer(out);
        REQUIRE(built->to_data(writer, version).has_value());
        return message(domain::message::headers::command, std::move(out));
    }

    network::raw_message compact_block(domain::chain::block const& blk) const {
        domain::message::compact_block built(blk.header(), 7u, {}, {});
        auto const version = session->negotiated_version();
        data_chunk out(built.serialized_size(version));
        byte_writer writer(out);
        REQUIRE(built.to_data(writer, version).has_value());
        return message(domain::message::compact_block::command, std::move(out));
    }

    network::raw_message inventory(hash_digest const& block_hash) const {
        using domain::message::inventory_vector;
        auto built = domain::message::inventory::create(
            {{inventory_vector::type_id::block, block_hash}});
        REQUIRE(built.has_value());
        auto const version = session->negotiated_version();
        data_chunk out(built->serialized_size(version));
        byte_writer writer(out);
        REQUIRE(built->to_data(writer, version).has_value());
        return message(domain::message::inventory::command, std::move(out));
    }
};

// A chain whose headers run to `headers_to` and whose bodies are connected up
// to `bodies_to`, plus the block that comes next and is not in it.
struct staged_chain {
    std::vector<domain::chain::block> trunk;
    domain::chain::block next;
};

staged_chain stage(chain_fixture& fixture, uint32_t headers_to, uint32_t bodies_to) {
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const base_time = uint32_t(zulu_time()) - (headers_to + 30) * block_spacing;

    std::vector<domain::chain::block> trunk;
    auto prev = genesis.hash();
    for (uint32_t h = 1; h <= headers_to; ++h) {
        trunk.push_back(mine_block(prev, h, base_time + h * block_spacing, 0, {}, 0));
        prev = trunk.back().hash();
    }
    REQUIRE(fixture.organizer().add_headers(headers_of(trunk)).headers_added == headers_to);
    persist_headers(fixture, trunk, 1);

    // With nothing connected at all the coordinator refuses any range for an
    // unrelated and correct reason (#667).
    std::vector<domain::chain::block> const connected(trunk.begin(), trunk.begin() + bodies_to);
    connect_bodies(fixture, connected, 1);

    auto next = mine_block(prev, headers_to + 1,
        base_time + (headers_to + 1) * block_spacing, 0, {}, 0);
    REQUIRE(fixture.organizer().index().find(next.hash()) == blockchain::header_index::null_index);
    return {std::move(trunk), std::move(next)};
}

// The node and its orchestrator, started and torn down in the order the
// orchestrator can actually finish in.
struct node_run {
    network::settings const config;     // p2p_node keeps a reference
    p2p_node network;
    std::future<void> orchestrator;
    std::future<code> connections;
    bool stopped{false};
    // What was connected, so a teardown that skips the explicit stop — a
    // REQUIRE failing mid-case — still ends them, as the connection manager
    // would on a real node. These sessions are not the manager's.
    std::vector<peer_ptr> connected;

    // With the node's own waits.
    node_run(chain_fixture& fixture, std::string const& tag)
        : node_run(fixture, tag, node_header_walk_timing) {}

    // With the header walk's waits given, so a control about them takes
    // milliseconds instead of the node's ten seconds, and the local block
    // submission endpoint the chain was started with, if any.
    node_run(chain_fixture& fixture, std::string const& tag, header_walk_timing timing,
             blockchain::block_submission_channel* submissions = nullptr)
        : config(node_settings(tag))
        , network(config) {
        auto const view = fixture.chain().chain_view();
        REQUIRE(view);
        network.set_top_block({view->tip_hash, view->connected_tip_height});
        auto started = ::asio::co_spawn(network.thread_pool().get_executor(),
            [this]() -> ::asio::awaitable<int> {
                auto const ec = co_await network.start();
                co_return ec.value();
            }, ::asio::use_future);
        REQUIRE(started.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        REQUIRE(started.get() == 0);

        orchestrator = ::asio::co_spawn(network.thread_pool().get_executor(),
            sync_orchestrator(fixture.chain(), fixture.organizer(), network,
                domain::config::network::regtest,
                [](std::string const& reason) {
                    spdlog::error("[test] fatal reported: {}", reason);
                },
                timing, submissions),
            ::asio::use_future);
    }

    ~node_run() {
        if ( ! stopped) {
            (void)stop_with(connected, std::chrono::seconds(120));
        }
    }

    void connect(peer_ptr const& peer) {
        connected.push_back(peer);
        REQUIRE(wait_until([&] {
            return network.peer_events().try_send(
                peer_notification{peer, peer_event_type::connected});
        }, std::chrono::seconds(10)));
    }

    void deliver(peer_ptr const& peer, network::raw_message const& raw) {
        (void)network.observe_block_message(peer, raw);
    }

    // Exercise the production supervisor and handshake, as well as the sync
    // coordinator. Most controls only need the latter.
    void start_connections() {
        connections = ::asio::co_spawn(network.thread_pool().get_executor(),
            network.run(), ::asio::use_future);
    }

    uint32_t received_version_height() {
        ::asio::io_context io;
        ::asio::ip::tcp::acceptor listener(io,
            {::asio::ip::address_v4::loopback(), 0});
        ::asio::ip::tcp::socket socket(io);
        socket.connect(listener.local_endpoint());
        // The coordinator can retain this session after the client closes.
        // Its socket must use the node's executor, whose lifetime covers it.
        ::asio::ip::tcp::socket accepted(network.thread_pool().get_executor());
        listener.accept(accepted);
        auto peer = std::make_shared<network::peer_session>(std::move(accepted), config, true);
        network::peer_session client(std::move(socket), config, false);
        auto result = ::asio::co_spawn(io, [&]() -> ::asio::awaitable<uint32_t> {
            co_await kth::node::detail::p2p_node_test_seam::admit_peer(network, peer, peer_direction::inbound);
            auto handshake_config = network::make_handshake_config(config, 0, 0x814);
            handshake_config.timeout = std::chrono::seconds(5);
            auto handshake = co_await network::perform_handshake_direct(client, handshake_config);
            client.stop();
            if ( ! handshake) throw std::runtime_error(handshake.error().message());
            co_return handshake->peer_version->start_height();
        }, ::asio::use_future);
        io.run();
        return result.get();
    }

    // The peers first, so the block download waiting on them completes, then
    // the node: these sessions are not the connection manager's, so stopping
    // the node does not end them. Answers whether the orchestrator finished
    // within `limit`.
    bool stop_with(std::vector<peer_ptr> const& peers, std::chrono::seconds limit) {
        for (auto const& peer : peers) {
            peer->stop();
        }
        return stop(limit);
    }

    // Answers whether the orchestrator finished within `limit`.
    bool stop(std::chrono::seconds limit) {
        stopped = true;
        network.stop();
        if (orchestrator.wait_for(limit) != std::future_status::ready) {
            return false;
        }
        orchestrator.get();
        if (connections.valid()) {
            if (connections.wait_for(limit) != std::future_status::ready) return false;
            if (connections.get() != error::success) return false;
        }
        return true;
    }
};

constexpr auto quick = std::chrono::milliseconds(10000);
constexpr auto quiet = std::chrono::milliseconds(1500);

} // namespace

TEST_CASE("integrated: confirming the tip opens the first block range, exactly once",
          "[header_tip][integration]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    chain_fixture fixture{"tip_blocksync"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    // Headers five ahead of the two connected bodies: block sync has
    // something to open once the tip is confirmed.
    auto const staged = stage(fixture, 5, 2);
    auto const tip_hash = staged.trunk.back().hash();

    auto const peer_config = node_settings("tip_blocksync_peer");
    wire_peer peer(peer_config, 9001, 5);

    std::optional<hash_digest> asked;
    std::optional<hash_digest> asked_again;
    bool opened = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_blocksync");
        run.connect(peer.session);

        // The stimulus goes out, from the tip.
        asked = peer.next_getheaders(quick);
        REQUIRE(asked.has_value());
        CHECK(*asked == tip_hash);

        // The peer is at the same tip, and answers with headers we already
        // hold — what the wire cannot tell apart from progress.
        run.deliver(peer.session, peer.headers(staged.trunk));

        opened = wait_until([&] { return log.count("block_range_request") > 0; }, quick);

        // Nobody is asked again: the walk is over and nothing polls.
        asked_again = peer.next_getheaders(quiet);

        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    log.dump("tip_blocksync");

    CHECK(stopped_cleanly);
    CHECK(opened);
    CHECK_FALSE(asked_again.has_value());

    // Exactly once, and opened BY the confirmation.
    CHECK(log.count("block_range_request") == 1u);
    CHECK(log.count("confirming the tip") == 1u);
    auto const confirmed = log.first_index("confirming the tip");
    auto const completed = log.first_index("Header sync COMPLETE");
    auto const ranged = log.first_index("block_range_request");
    REQUIRE(confirmed != std::string::npos);
    REQUIRE(completed != std::string::npos);
    REQUIRE(ranged != std::string::npos);
    CHECK(confirmed < completed);
    CHECK(completed < ranged);

    // A peer at the same tip is not accused of anything.
    CHECK(log.count("Peer error") == 0u);
}

// The UTXO stage applies a batch and makes it durable without suspending: the
// transition record, the store's sync, the mutations, the undo files and the
// durability barrier are all synchronous calls. On a thread of the network pool
// each of them is a thread that reads no socket for as long as the disk takes.
TEST_CASE("integrated: the UTXO stage runs on none of the network threads",
          "[header_tip][integration]") {
    captured_log log;
    auto const utxo_stage = std::make_shared<writer_threads>("[utxo_build]");
    log.installed->sinks().push_back(utxo_stage);

    chain_fixture fixture{"utxo_stage_thread"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto const staged = stage(fixture, 5, 2);

    // Staging the fixture runs a UTXO build of its own, which logs the same
    // lines from its own thread. Neither is the node's: what it started and
    // where it wrote are left out, so only the node's stage is observed.
    auto const started_by_fixture = log.count("[utxo_build] Task started");
    utxo_stage->forget();

    auto const peer_config = node_settings("utxo_stage_thread_peer");
    wire_peer peer(peer_config, 9001, 5);

    bool started = false;
    bool stopped_cleanly = false;
    std::set<std::thread::id> network_threads;
    {
        node_run run(fixture, "utxo_stage_thread");
        run.connect(peer.session);
        started = wait_until([&] {
            return log.count("[utxo_build] Task started") > started_by_fixture;
        }, quick);
        network_threads = threads_of(run.network.thread_pool());
        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    log.dump("utxo_stage_thread");

    CHECK(stopped_cleanly);
    REQUIRE(started);
    REQUIRE_FALSE(network_threads.empty());

    auto const stage_threads = utxo_stage->seen();
    REQUIRE_FALSE(stage_threads.empty());
    for (auto const& thread : stage_threads) {
        CHECK_FALSE(network_threads.contains(thread));
    }
}

TEST_CASE("integrated: a new header after the tip is confirmed opens its body range",
          "[header_tip][integration][announcements]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // Fully synced: headers and bodies level at 5. The tip is confirmed with
    // nothing owed to the bodies. Then a cmpctblock brings block 6's header:
    // it is taken in, its body range is opened, and the walk follows up from
    // the new tip.
    chain_fixture fixture{"tip_new_header"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 5);
    auto const next_hash = staged.next.hash();

    auto const peer_config = node_settings("tip_new_header_peer");
    wire_peer peer(peer_config, 9101, 5);

    bool confirmed = false;
    size_t ranges_before = 0;
    bool taken_in = false;
    bool ranged = false;
    std::optional<hash_digest> follow_up;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_new_header");
        run.connect(peer.session);

        REQUIRE(peer.next_getheaders(quick).has_value());
        run.deliver(peer.session, peer.headers({}));
        confirmed = wait_until([&] { return log.count("Fully synced at height 5") > 0; }, quick);

        // Nothing is owed yet, so nothing was opened: the range that follows
        // can only come from the new header.
        ranges_before = log.count("block_range_request");

        run.deliver(peer.session, peer.compact_block(staged.next));

        taken_in = wait_until([&] {
            return fixture.organizer().index().find(next_hash) != blockchain::header_index::null_index;
        }, quick);
        ranged = wait_until([&] { return log.count("block_range_request 6-6") > 0; }, quick);

        // The walk asks again, from the tip the new header made.
        follow_up = peer.next_getheaders(quick);

        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    log.dump("tip_new_header");

    CHECK(stopped_cleanly);
    CHECK(confirmed);
    CHECK(ranges_before == 0u);
    CHECK(taken_in);
    CHECK(ranged);
    REQUIRE(follow_up.has_value());
    CHECK(*follow_up == next_hash);
}

TEST_CASE("integrated: an announcement during a stimulus is followed up after it",
          "[header_tip][integration][announcements]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // P is asked from tip 5. While that stimulus is out, an inv announces
    // block 6. P then answers the stimulus it was sent — with the five we
    // already hold. That answer predates the announcement, so the tip is NOT
    // confirmed on it: a follow-up goes out, from the tip, and brings 6 in.
    chain_fixture fixture{"tip_debt"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);
    auto const tip_hash = staged.trunk.back().hash();
    auto const next_hash = staged.next.hash();

    auto const peer_config = node_settings("tip_debt_peer");
    wire_peer peer(peer_config, 9201, 5);

    std::optional<hash_digest> first;
    bool owed = false;
    std::optional<hash_digest> second;
    size_t confirmed_before_follow_up = 0;
    bool taken_in = false;
    std::optional<hash_digest> third;
    bool confirmed_at_end = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_debt");
        run.connect(peer.session);

        first = peer.next_getheaders(quick);
        REQUIRE(first.has_value());

        run.deliver(peer.session, peer.inventory(next_hash));
        owed = wait_until([&] { return log.count("unknown; a follow-up from height 5 is owed") > 0; }, quick);
        REQUIRE(owed);

        // The answer to the stimulus sent before the announcement.
        run.deliver(peer.session, peer.headers(staged.trunk));

        second = peer.next_getheaders(quick);
        confirmed_before_follow_up = log.count("confirming the tip");

        // What a peer asked from tip 5 answers: the one header past it.
        run.deliver(peer.session, peer.headers({staged.next}));
        taken_in = wait_until([&] {
            return fixture.organizer().index().find(next_hash) != blockchain::header_index::null_index;
        }, quick);

        third = peer.next_getheaders(quick);
        run.deliver(peer.session, peer.headers({}));
        confirmed_at_end = wait_until([&] { return log.count("confirming the tip") > 0; }, quick);

        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    log.dump("tip_debt");

    CHECK(stopped_cleanly);
    CHECK(*first == tip_hash);
    REQUIRE(second.has_value());
    CHECK(*second == tip_hash);
    CHECK(confirmed_before_follow_up == 0u);
    CHECK(taken_in);
    REQUIRE(third.has_value());
    CHECK(*third == next_hash);
    CHECK(confirmed_at_end);
}

TEST_CASE("integrated: without the announcement the same answer confirms the tip",
          "[header_tip][integration][announcements]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // The negation of the case above, on the same path: no inv, and the same
    // answer confirms the tip with no second getheaders.
    chain_fixture fixture{"tip_no_debt"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);

    auto const peer_config = node_settings("tip_no_debt_peer");
    wire_peer peer(peer_config, 9301, 5);

    bool confirmed = false;
    std::optional<hash_digest> second;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_no_debt");
        run.connect(peer.session);

        REQUIRE(peer.next_getheaders(quick).has_value());
        run.deliver(peer.session, peer.headers(staged.trunk));
        confirmed = wait_until([&] { return log.count("confirming the tip") > 0; }, quick);
        second = peer.next_getheaders(quiet);

        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    log.dump("tip_no_debt");

    CHECK(stopped_cleanly);
    CHECK(confirmed);
    CHECK_FALSE(second.has_value());
}

TEST_CASE("integrated: progress from a peer that was not asked is adopted, and a stale answer is not",
          "[header_tip][integration]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // P is asked. Q, never asked, sends block 6's header: progress, adopted.
    // Then P answers its stimulus with the five we held before — which, from
    // the peer being asked, ends its stimulus. The tip is not confirmed on it:
    // the walk restarted at 6, and Q, who moved it, is asked next, from 6.
    chain_fixture fixture{"tip_two_peers"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);
    auto const next_hash = staged.next.hash();

    auto const peer_config = node_settings("tip_two_peers_peer");
    wire_peer p(peer_config, 9401, 6);
    wire_peer q(peer_config, 9402, 6);

    std::optional<hash_digest> p_first;
    bool taken_in = false;
    std::optional<hash_digest> q_asked;
    std::optional<hash_digest> p_again;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_two_peers");
        run.connect(p.session);
        p_first = p.next_getheaders(quick);
        REQUIRE(p_first.has_value());
        run.connect(q.session);

        run.deliver(q.session, q.headers({staged.next}));
        taken_in = wait_until([&] {
            return fixture.organizer().index().find(next_hash) != blockchain::header_index::null_index;
        }, quick);
        REQUIRE(taken_in);

        run.deliver(p.session, p.headers(staged.trunk));
        q_asked = q.next_getheaders(quick);
        p_again = p.next_getheaders(quiet);

        stopped_cleanly = run.stop_with({p.session, q.session}, std::chrono::seconds(120));
    }
    log.dump("tip_two_peers");

    CHECK(stopped_cleanly);
    REQUIRE(q_asked.has_value());
    CHECK(*q_asked == next_hash);
    CHECK_FALSE(p_again.has_value());
    CHECK(log.count("confirming the tip") == 0u);
    CHECK(log.count("Peer error") == 0u);
}

TEST_CASE("integrated: a header whose parent we lack is followed up, not scored",
          "[header_tip][integration][announcements]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // Fully synced at 5. A peer announces block 7 while we have not heard of
    // block 6. That is missing information — the usual order of events when
    // announcements cross — and not evidence of an invalid chain: nothing is
    // reported against the peer, and a request from our tip fills the gap.
    chain_fixture fixture{"tip_orphan"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 5);
    auto const tip_hash = staged.trunk.back().hash();
    auto const after = mine_block(staged.next.hash(), 7,
        staged.next.header().timestamp() + block_spacing, 0, {}, 0);

    auto const peer_config = node_settings("tip_orphan_peer");
    wire_peer peer(peer_config, 9601, 5);

    bool confirmed = false;
    bool owed = false;
    std::optional<hash_digest> follow_up;
    bool filled = false;
    std::optional<int> score;
    std::optional<int> control_score;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_orphan");
        run.connect(peer.session);

        REQUIRE(peer.next_getheaders(quick).has_value());
        run.deliver(peer.session, peer.headers({}));
        confirmed = wait_until([&] { return log.count("confirming the tip") > 0; }, quick);

        run.deliver(peer.session, peer.compact_block(after));
        owed = wait_until([&] { return log.count("do not connect to the index") > 0; }, quick);

        follow_up = peer.next_getheaders(quick);
        run.deliver(peer.session, peer.headers({staged.next, after}));
        filled = wait_until([&] {
            return fixture.organizer().index().find(after.hash()) != blockchain::header_index::null_index;
        }, quick);

        auto const record = run.network.peer_db().get(peer.session->authority());
        score = record ? record->reputation_score : 0;

        // The same lookup sees a score when one is reported, so the zero above
        // is a reading and not a blind spot.
        (void)run.network.report_misbehavior(peer.session, 10, "control");
        auto const reported = run.network.peer_db().get(peer.session->authority());
        control_score = reported ? std::optional<int>{reported->reputation_score} : std::nullopt;

        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    log.dump("tip_orphan");

    CHECK(stopped_cleanly);
    CHECK(confirmed);
    CHECK(owed);
    REQUIRE(follow_up.has_value());
    CHECK(*follow_up == tip_hash);
    CHECK(filled);
    CHECK(log.count("Peer error") == 0u);
    REQUIRE(score.has_value());
    CHECK(*score == 0);
    REQUIRE(control_score.has_value());
    CHECK(*control_score == 10);
}

namespace {

size_t count_command(std::vector<wire_peer::sent_message> const& sent, std::string_view command) {
    return size_t(std::count_if(sent.begin(), sent.end(),
        [&](auto const& message) { return message.command == command; }));
}

size_t count_getheaders_from(std::vector<wire_peer::sent_message> const& sent, hash_digest const& hash) {
    return size_t(std::count_if(sent.begin(), sent.end(), [&](auto const& message) {
        return message.locator && *message.locator == hash;
    }));
}

} // namespace

TEST_CASE("integrated: a stimulus its peer's queue cannot take is never sent later",
          "[header_tip][integration][stimulus]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // P's outbound queue is full: its write loop is not draining it. The
    // stimulus to P from tip 5 waits for room, its deadline runs out, and the
    // walk withdraws it and moves to Q, whose header 6 moves the tip. When P's
    // queue drains, what P is sent is what its queue had taken, plus whatever
    // the walk asks it from the tip as it stands THEN: never the getheaders
    // from 5, which was withdrawn before the queue ever took it.
    chain_fixture fixture{"tip_backed_up"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);
    auto const tip_hash = staged.trunk.back().hash();
    auto const next_hash = staged.next.hash();

    auto const peer_config = node_settings("tip_backed_up_peer");
    wire_peer p(peer_config, 9701, 6, true);
    wire_peer q(peer_config, 9702, 6);
    auto const filled = p.fill_outbound();
    REQUIRE(filled > 0u);

    constexpr header_walk_timing short_deadline{
        std::chrono::milliseconds(300),
        std::chrono::milliseconds(60000),
        std::chrono::milliseconds(60000)};

    bool timed_out = false;
    bool withdrawn = false;
    std::optional<hash_digest> q_asked;
    std::optional<hash_digest> q_asked_again;
    std::vector<wire_peer::sent_message> p_sent;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_backed_up", short_deadline);
        run.connect(p.session);
        timed_out = wait_until([&] { return log.count("reached its deadline") > 0; }, quick);

        run.connect(q.session);
        q_asked = q.next_getheaders(quick);
        run.deliver(q.session, q.headers({staged.next}));
        q_asked_again = q.next_getheaders(quick);

        // The withdrawal is carried out by the sender's own task, after the
        // walk has moved on. Room that appeared before it ran would let the
        // queue take the stimulus, which is as valid an outcome as the other;
        // the case here is the one where the withdrawal came first.
        withdrawn = wait_until([&] { return log.count("withdrawn before") > 0; }, quick);

        // Room appears on P.
        p.start();
        p_sent = p.sent_until_quiet(quiet);

        stopped_cleanly = run.stop_with({p.session, q.session}, std::chrono::seconds(120));
    }
    log.dump("tip_backed_up");

    CHECK(stopped_cleanly);
    CHECK(timed_out);
    CHECK(withdrawn);
    REQUIRE(q_asked.has_value());
    CHECK(*q_asked == tip_hash);
    REQUIRE(q_asked_again.has_value());
    CHECK(*q_asked_again == next_hash);
    CHECK(count_command(p_sent, domain::message::ping::command) == filled);
    // The withdrawn stimulus, from 5, never leaves.
    CHECK(count_getheaders_from(p_sent, tip_hash) == 0u);
}

TEST_CASE("integrated: a stimulus the walk parks behind is withdrawn too",
          "[header_tip][integration][stimulus]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone.
    captured_log log;

    // P is the only peer and its queue is full. Its stimulus waits for room
    // until the deadline; with nobody else to ask, the walk parks, its retry a
    // minute away. Nothing replaces the stimulus — so ending the walk's active
    // stimulus is what has to withdraw it. When P's queue then drains, no
    // getheaders goes out.
    chain_fixture fixture{"tip_park_withdraws"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);
    auto const tip_hash = staged.trunk.back().hash();

    auto const peer_config = node_settings("tip_park_withdraws_peer");
    wire_peer p(peer_config, 9761, 6, true);
    auto const filled = p.fill_outbound();
    REQUIRE(filled > 0u);

    constexpr header_walk_timing short_deadline{
        std::chrono::milliseconds(300),
        std::chrono::milliseconds(60000),
        std::chrono::milliseconds(60000)};

    bool parked = false;
    bool withdrawn = false;
    std::vector<wire_peer::sent_message> p_sent;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_park_withdraws", short_deadline);
        run.connect(p.session);
        parked = wait_until([&] { return log.count("retrying in 60000ms") > 0; }, quick);
        REQUIRE(parked);

        // Parking asks the sender's task to withdraw the stimulus; room that
        // appeared before that task ran would let the queue take it. Wait for
        // the withdrawal itself, so the room below comes after it.
        withdrawn = wait_until([&] { return log.count("withdrawn before") > 0; }, quick);
        REQUIRE(withdrawn);

        p.start();
        p_sent = p.sent_until_quiet(quiet);

        stopped_cleanly = run.stop_with({p.session}, std::chrono::seconds(120));
    }
    log.dump("tip_park_withdraws");

    CHECK(stopped_cleanly);
    CHECK(count_command(p_sent, domain::message::ping::command) == filled);
    CHECK(count_getheaders_from(p_sent, tip_hash) == 0u);
    CHECK(count_command(p_sent, domain::message::get_headers::command) == 0u);
}

TEST_CASE("integrated: every queue full, then room: the waiting stimulus goes out and the debt is followed up",
          "[header_tip][integration][stimulus]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // P is the only peer and its outbound queue is full. The stimulus to P
    // waits for room; block 6 is announced meanwhile, and a follow-up is owed.
    // Nothing connects, disconnects or polls. Room returning on P is the event:
    // the waiting stimulus goes out, P answers with 6, the walk asks again from
    // 6 — the follow-up the debt needed — and 6 is in the index.
    chain_fixture fixture{"tip_all_full"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);
    auto const tip_hash = staged.trunk.back().hash();
    auto const next_hash = staged.next.hash();

    auto const peer_config = node_settings("tip_all_full_peer");
    wire_peer p(peer_config, 9751, 5, true);
    auto const filled = p.fill_outbound();
    REQUIRE(filled > 0u);

    bool owed = false;
    size_t peer_updates_before_room = 0;
    std::optional<hash_digest> asked;
    bool taken_in = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_all_full");
        run.connect(p.session);
        REQUIRE(wait_until([&] { return log.count("Header stimulus 1 (peers)") > 0; }, quick));

        run.deliver(p.session, p.inventory(next_hash));
        owed = wait_until([&] { return log.count("a follow-up from height 5 is owed") > 0; }, quick);
        REQUIRE(owed);
        peer_updates_before_room = log.count("Header peers updated");

        // Room on P, and nothing else.
        p.start();
        asked = p.next_getheaders(quick);
        if (asked) {
            run.deliver(p.session, p.headers({staged.next}));
            taken_in = wait_until([&] {
                return fixture.organizer().index().find(next_hash) != blockchain::header_index::null_index;
            }, quick);
        }
        CHECK(log.count("Header peers updated") == peer_updates_before_room);

        stopped_cleanly = run.stop_with({p.session}, std::chrono::seconds(120));
    }
    log.dump("tip_all_full");

    CHECK(stopped_cleanly);
    CHECK(peer_updates_before_room == 1u);
    REQUIRE(asked.has_value());
    CHECK(*asked == tip_hash);
    CHECK(taken_in);
}

TEST_CASE("integrated: a valid prefix from a peer not being asked restarts a parked walk",
          "[header_tip][integration][prefix]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // Both peers were asked and neither answered in time: the walk is parked,
    // its retry a minute away. Q, not being asked, sends block 6's header and
    // an invalid one after it. The prefix moves the tip; the walk restarts
    // from it and asks P, without waiting for anything else to happen; and Q
    // is reported for the invalid header exactly as before.
    chain_fixture fixture{"tip_prefix"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);
    auto const next_hash = staged.next.hash();
    auto const& next_header = staged.next.header();
    // Builds on 6 but with the wrong difficulty: rejected, and not for a
    // missing parent.
    domain::chain::header const invalid{next_header.version(), next_hash, next_header.merkle(),
        next_header.timestamp() + block_spacing, 0x1d00ffffu, 0u};

    auto const peer_config = node_settings("tip_prefix_peer");
    wire_peer p(peer_config, 9801, 7);
    wire_peer q(peer_config, 9802, 7);

    constexpr header_walk_timing short_deadline{
        std::chrono::milliseconds(300),
        std::chrono::milliseconds(60000),
        std::chrono::milliseconds(60000)};

    bool parked = false;
    bool taken_in = false;
    std::optional<hash_digest> p_asked;
    std::optional<hash_digest> p_asked_again;
    bool reported = false;
    std::optional<int> q_score;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_prefix", short_deadline);
        run.connect(p.session);
        REQUIRE(p.next_getheaders(quick).has_value());
        run.connect(q.session);
        REQUIRE(q.next_getheaders(quick).has_value());

        // Neither answered, nobody is left, and nothing is evidence.
        parked = wait_until([&] { return log.count("retrying in 60000ms") > 0; }, quick);
        REQUIRE(parked);

        run.deliver(q.session, q.raw_headers({next_header, invalid}));
        taken_in = wait_until([&] {
            return fixture.organizer().index().find(next_hash) != blockchain::header_index::null_index;
        }, quick);

        p_asked = p.next_getheaders(quick);
        p_asked_again = p.next_getheaders(quiet);

        reported = wait_until([&] { return log.count("Peer error") > 0; }, quick);
        auto const record = run.network.peer_db().get(q.session->authority());
        q_score = record ? std::optional<int>{record->reputation_score} : std::nullopt;

        stopped_cleanly = run.stop_with({p.session, q.session}, std::chrono::seconds(120));
    }
    log.dump("tip_prefix");

    CHECK(stopped_cleanly);
    CHECK(taken_in);
    REQUIRE(p_asked.has_value());
    CHECK(*p_asked == next_hash);           // from the tip the prefix made
    CHECK_FALSE(p_asked_again.has_value()); // and once
    CHECK(reported);
    CHECK(log.count("Peer error") == 1u);
    REQUIRE(q_score.has_value());
    CHECK(*q_score > 0);
    CHECK(log.count("confirming the tip") == 0u);
}

// -----------------------------------------------------------------------------
// Every peer timing out
// -----------------------------------------------------------------------------

namespace {

// Short waits, so these cases are about the walk and not about the clock.
constexpr header_walk_timing quick_walk{
    std::chrono::milliseconds(300),         // a peer's time to answer
    std::chrono::milliseconds(400),         // first retry of a parked walk
    std::chrono::milliseconds(3200)};

std::optional<int> reputation(node_run& run, peer_ptr const& peer) {
    auto const record = run.network.peer_db().get(peer->authority());
    return record ? std::optional<int>{record->reputation_score} : std::optional<int>{0};
}

} // namespace

TEST_CASE("integrated: every peer timing out is retried, and the answer is taken",
          "[header_tip][integration][retry]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // P and Q stay connected and claim 6; we hold 5. Both are asked and
    // neither answers in time. Nothing else happens: no peer comes or goes, no
    // block is announced. The walk's own retry asks P again, P answers this
    // time, and block 6 is taken in.
    chain_fixture fixture{"tip_all_timeout"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);
    auto const tip_hash = staged.trunk.back().hash();
    auto const next_hash = staged.next.hash();

    auto const peer_config = node_settings("tip_all_timeout_peer");
    wire_peer p(peer_config, 9901, 6);
    wire_peer q(peer_config, 9902, 6);

    std::optional<hash_digest> p_first;
    std::optional<hash_digest> q_first;
    bool retry_armed = false;
    size_t peer_updates = 0;
    std::optional<hash_digest> p_again;
    bool taken_in = false;
    std::optional<int> p_score;
    std::optional<int> q_score;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_all_timeout", quick_walk);
        run.connect(p.session);
        run.connect(q.session);
        REQUIRE(wait_until([&] { return log.count("Header peers updated") >= 2; }, quick));
        peer_updates = log.count("Header peers updated");

        p_first = p.next_getheaders(quick);                 // and P says nothing
        q_first = q.next_getheaders(quick);                 // nor does Q
        retry_armed = wait_until([&] { return log.count("none left to ask; retrying in") > 0; }, quick);

        p_again = p.next_getheaders(quick);                 // the retry's stimulus
        if (p_again) {
            run.deliver(p.session, p.headers({staged.next}));
            taken_in = wait_until([&] {
                return fixture.organizer().index().find(next_hash) != blockchain::header_index::null_index;
            }, quick);
        }
        CHECK(log.count("Header peers updated") == peer_updates);
        p_score = reputation(run, p.session);
        q_score = reputation(run, q.session);

        stopped_cleanly = run.stop_with({p.session, q.session}, std::chrono::seconds(120));
    }
    log.dump("tip_all_timeout");

    CHECK(stopped_cleanly);
    REQUIRE(p_first.has_value());
    REQUIRE(q_first.has_value());
    CHECK(retry_armed);
    REQUIRE(p_again.has_value());
    CHECK(*p_again == tip_hash);
    CHECK(taken_in);
    // Not confirmed on silence, and nobody scored for being slow.
    CHECK(log.count("confirming the tip") == 0u);
    CHECK(log.count("Peer error") == 0u);
    CHECK(p_score == std::optional<int>{0});
    CHECK(q_score == std::optional<int>{0});
}

TEST_CASE("integrated: peers that never answer are retried at a falling rate, unscored",
          "[header_tip][integration][retry]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // Nobody ever answers. The walk keeps trying — it must, nothing else will
    // move it — but each retry waits twice as long as the last, up to the cap:
    // bounded, not a hot loop, and not a reason to report anybody.
    chain_fixture fixture{"tip_never_answer"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    (void)stage(fixture, 5, 2);

    auto const peer_config = node_settings("tip_never_answer_peer");
    wire_peer p(peer_config, 9911, 6);

    constexpr header_walk_timing slow_down{
        std::chrono::milliseconds(100),
        std::chrono::milliseconds(200),
        std::chrono::milliseconds(800)};

    size_t asked = 0;
    std::optional<int> score;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_never_answer", slow_down);
        run.connect(p.session);

        // Four seconds of silence. Each round is 100ms of deadline plus the
        // retry delay: 200, 400, 800, 800, 800... — about seven rounds.
        auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (std::chrono::steady_clock::now() < until) {
            if (p.next_getheaders(std::chrono::milliseconds(100))) {
                ++asked;
            }
        }
        score = reputation(run, p.session);
        stopped_cleanly = run.stop_with({p.session}, std::chrono::seconds(120));
    }
    log.dump("tip_never_answer");

    CHECK(stopped_cleanly);
    CHECK(asked >= 3u);             // it does keep trying
    CHECK(asked <= 10u);            // at a rate the backoff sets, not as fast as it can
    // The delay grew and stopped at the cap.
    CHECK(log.count("retrying in 200ms (attempt 1)") == 1u);
    CHECK(log.count("retrying in 400ms (attempt 2)") == 1u);
    CHECK(log.count("retrying in 800ms") >= 1u);
    CHECK(log.count("retrying in 1600ms") == 0u);
    CHECK(log.count("confirming the tip") == 0u);
    CHECK(log.count("Peer error") == 0u);
    CHECK(score == std::optional<int>{0});
}

TEST_CASE("integrated: shutdown with a retry armed ends at once",
          "[header_tip][integration][retry][shutdown]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // The walk is parked with a retry a minute away. Stopping the node does
    // not wait for it, and the retry is never delivered.
    chain_fixture fixture{"tip_retry_shutdown"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    (void)stage(fixture, 5, 2);

    auto const peer_config = node_settings("tip_retry_shutdown_peer");
    wire_peer p(peer_config, 9921, 6);

    constexpr header_walk_timing long_retry{
        std::chrono::milliseconds(200),
        std::chrono::milliseconds(60000),
        std::chrono::milliseconds(60000)};

    bool armed = false;
    bool stopped_cleanly = false;
    std::chrono::steady_clock::duration took{};
    {
        node_run run(fixture, "tip_retry_shutdown", long_retry);
        run.connect(p.session);
        REQUIRE(p.next_getheaders(quick).has_value());
        armed = wait_until([&] { return log.count("retrying in 60000ms") > 0; }, quick);

        // The peer goes too, as on a real node, so nothing unrelated to the
        // retry — a body download waiting on it — is what is being timed.
        auto const started = std::chrono::steady_clock::now();
        stopped_cleanly = run.stop_with({p.session}, std::chrono::seconds(120));
        took = std::chrono::steady_clock::now() - started;
    }
    log.dump("tip_retry_shutdown");

    CHECK(armed);
    CHECK(stopped_cleanly);
    CHECK(took < std::chrono::seconds(8));
    CHECK(log.count("[sync_coordinator] Header stimulus") == 1u);   // the retry never ran
}

TEST_CASE("integrated: shutdown does not wait out a stimulus deadline",
          "[header_tip][integration][shutdown]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone: swapping the default logger under a
    // running thread is a data race.
    captured_log log;

    // A stimulus is out and its peer never answers: ten seconds of deadline
    // are left when the node stops. The orchestrator finishes long before.
    chain_fixture fixture{"tip_shutdown"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    (void)stage(fixture, 5, 2);

    auto const peer_config = node_settings("tip_shutdown_peer");
    wire_peer peer(peer_config, 9501, 5);

    bool stopped_cleanly = false;
    std::chrono::steady_clock::duration took{};
    {
        node_run run(fixture, "tip_shutdown");
        run.connect(peer.session);
        REQUIRE(peer.next_getheaders(quick).has_value());

        auto const started = std::chrono::steady_clock::now();
        stopped_cleanly = run.stop(std::chrono::seconds(120));
        took = std::chrono::steady_clock::now() - started;
    }
    log.dump("tip_shutdown");

    CHECK(stopped_cleanly);
    CHECK(took < std::chrono::seconds(8));
    // The deadline did not fire on the way out.
    CHECK(log.count("reached its deadline") == 0u);
}

// -----------------------------------------------------------------------------
// A height nobody backs
// -----------------------------------------------------------------------------

namespace {

enum class claimer_answer { empty, silent };

struct claim_outcome {
    hash_digest tip_hash{};
    std::optional<hash_digest> honest_asked;
    std::optional<hash_digest> claimer_asked;
    bool confirmed{false};
    bool completed{false};
    std::optional<hash_digest> asked_again;
    bool stopped_cleanly{false};
};

// H claims the height we hold and answers with what we hold. C claims a height
// nobody has — in its version message, which nothing verifies — and when it is
// asked answers empty, or not at all. H is asked first, C after it, both from
// our tip.
claim_outcome run_unbacked_claim(captured_log& log, std::string const& tag, claimer_answer answer) {
    chain_fixture fixture{tag.c_str()};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    // Headers ahead of the bodies, so header sync has something to complete.
    auto const staged = stage(fixture, 5, 2);

    auto const peer_config = node_settings(tag + "_peer");
    wire_peer honest(peer_config, 9931, 5);
    wire_peer claimer(peer_config, 9932, 4'000'000'000u);

    // A silent peer's deadline is short; a retry is a minute away, so nothing
    // here can be the retry's doing.
    constexpr header_walk_timing timing{
        std::chrono::milliseconds(300),
        std::chrono::milliseconds(60000),
        std::chrono::milliseconds(60000)};

    claim_outcome out;
    out.tip_hash = staged.trunk.back().hash();
    {
        node_run run(fixture, tag, timing);
        run.connect(honest.session);
        out.honest_asked = honest.next_getheaders(quick);
        REQUIRE(out.honest_asked.has_value());

        // C joins while H is being asked, so it is in the walk before H ends.
        run.connect(claimer.session);
        REQUIRE(wait_until([&] { return log.count("Header peers updated: 2 connected") > 0; }, quick));

        run.deliver(honest.session, honest.headers(staged.trunk));
        out.claimer_asked = claimer.next_getheaders(quick);
        if (out.claimer_asked && answer == claimer_answer::empty) {
            run.deliver(claimer.session, claimer.headers({}));
        }

        out.confirmed = wait_until([&] { return log.count("confirming the tip") > 0; }, quick);
        out.completed = wait_until([&] { return log.count("Header sync COMPLETE") > 0; }, quick);

        // Nothing goes on asking on the claim's behalf.
        out.asked_again = honest.next_getheaders(quiet);

        out.stopped_cleanly = run.stop_with({honest.session, claimer.session}, std::chrono::seconds(120));
    }
    log.dump(tag);
    return out;
}

void check_unbacked_claim(captured_log const& log, claim_outcome const& out) {
    CHECK(out.stopped_cleanly);
    // Both were asked, from our tip: what follows is about their answers.
    REQUIRE(out.honest_asked.has_value());
    CHECK(*out.honest_asked == out.tip_hash);
    REQUIRE(out.claimer_asked.has_value());
    CHECK(*out.claimer_asked == out.tip_hash);

    // The tip is confirmed on H's answer, and header sync completes on it.
    // Completing is what opens the download below the checkpoint, where
    // nothing else may: regtest has no checkpoint, so here the bodies past it
    // open through the UTXO build as well, and a range proves nothing.
    CHECK(out.confirmed);
    CHECK(out.completed);
    CHECK(log.count("confirming the tip") == 1u);
    CHECK(log.count("Header sync COMPLETE") == 1u);
    CHECK(log.count("none left to ask") == 0u);
    CHECK_FALSE(out.asked_again.has_value());

    // An empty or missing answer is not misbehaviour: nobody is reported.
    CHECK(log.count("Peer error") == 0u);
}

} // namespace

TEST_CASE("integrated: a height claim nobody backs does not hold block sync, empty answer",
          "[header_tip][integration][claim]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone.
    captured_log log;

    check_unbacked_claim(log,
        run_unbacked_claim(log, "tip_claim_empty", claimer_answer::empty));
}

TEST_CASE("integrated: a height claim nobody backs does not hold block sync, no answer",
          "[header_tip][integration][claim]") {
    captured_log log;

    check_unbacked_claim(log,
        run_unbacked_claim(log, "tip_claim_silent", claimer_answer::silent));
}

// -----------------------------------------------------------------------------
// Evidence has to come after the debt
// -----------------------------------------------------------------------------

namespace {

// Which of `peers` the node sends a getheaders to next, and from where: read
// off each socket in turn until one arrives or `limit` passes.
std::optional<std::pair<size_t, hash_digest>> next_asked(std::vector<wire_peer*> const& peers,
                                                        std::chrono::milliseconds limit) {
    auto const deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        for (size_t i = 0; i < peers.size(); ++i) {
            if (auto asked = peers[i]->next_getheaders(std::chrono::milliseconds(20))) {
                return std::pair{i, *asked};
            }
        }
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("integrated: an answer from before an announcement does not confirm the tip after it",
          "[header_tip][integration][announcements][evidence]") {
    // First, so it is installed before any thread that logs exists and
    // removed after all of them are gone.
    captured_log log;

    // P, Q and R at our tip. P is asked and has nothing new. The next peer is
    // asked, and while that stimulus is out a block is announced. That peer
    // then answers the stimulus it was sent, with what we hold; the last peer
    // is asked after the announcement and never answers. Nothing anyone asked
    // after the announcement said is in, so the tip is not confirmed: the walk
    // parks, its retry asks again from the tip, and the answers to that confirm.
    chain_fixture fixture{"tip_debt_three"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto const staged = stage(fixture, 5, 2);
    auto const tip_hash = staged.trunk.back().hash();

    auto const peer_config = node_settings("tip_debt_three_peer");
    wire_peer p(peer_config, 9941, 5);
    wire_peer q(peer_config, 9942, 5);
    wire_peer r(peer_config, 9943, 5);

    constexpr header_walk_timing timing{
        std::chrono::milliseconds(300),         // a peer's time to answer
        std::chrono::milliseconds(400),         // first retry of a parked walk
        std::chrono::milliseconds(3200)};

    std::optional<hash_digest> p_first;
    std::optional<std::pair<size_t, hash_digest>> before_debt;
    bool owed = false;
    std::optional<std::pair<size_t, hash_digest>> after_debt;
    bool retried = false;
    size_t confirmed_before_retry = 0;
    std::optional<hash_digest> p_again;
    bool confirmed_at_end = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "tip_debt_three", timing);
        run.connect(p.session);
        p_first = p.next_getheaders(quick);
        REQUIRE(p_first.has_value());

        // Q and R join while P is being asked.
        run.connect(q.session);
        run.connect(r.session);
        REQUIRE(wait_until([&] { return log.count("Header peers updated: 3 connected") > 0; }, quick));

        run.deliver(p.session, p.headers(staged.trunk));
        std::vector<wire_peer*> rest{&q, &r};
        before_debt = next_asked(rest, quick);
        REQUIRE(before_debt.has_value());
        auto& asked_before = *rest[before_debt->first];
        auto& asked_after = *rest[1 - before_debt->first];

        run.deliver(p.session, p.inventory(staged.next.hash()));
        owed = wait_until([&] { return log.count("unknown; a follow-up from height 5 is owed") > 0; }, quick);
        REQUIRE(owed);

        // The answer to the stimulus sent before the announcement.
        run.deliver(asked_before.session, asked_before.headers(staged.trunk));
        after_debt = next_asked({&asked_after}, quick);

        // And the last peer says nothing. The walk parks rather than confirm.
        retried = wait_until([&] { return log.count("none left to ask; retrying in") > 0; }, quick);
        confirmed_before_retry = log.count("confirming the tip");

        // The retry asks again from the tip, P first; answered after the
        // announcement, its answer counts.
        p_again = p.next_getheaders(quick);
        if (p_again) {
            run.deliver(p.session, p.headers(staged.trunk));
        }
        confirmed_at_end = wait_until([&] { return log.count("confirming the tip") > 0; }, quick);

        stopped_cleanly = run.stop_with({p.session, q.session, r.session}, std::chrono::seconds(120));
    }
    log.dump("tip_debt_three");

    CHECK(stopped_cleanly);
    REQUIRE(p_first.has_value());
    CHECK(*p_first == tip_hash);
    REQUIRE(before_debt.has_value());
    CHECK(before_debt->second == tip_hash);
    CHECK(owed);
    // Asked after the announcement, from the tip: the debt was carried out.
    REQUIRE(after_debt.has_value());
    CHECK(after_debt->second == tip_hash);

    CHECK(retried);
    CHECK(confirmed_before_retry == 0u);
    REQUIRE(p_again.has_value());
    CHECK(*p_again == tip_hash);
    CHECK(confirmed_at_end);
    CHECK(log.count("confirming the tip") == 1u);
    CHECK(log.count("Peer error") == 0u);
}


TEST_CASE("integrated: restart on an orphan tip locates a same-height peer fork",
          "[header_tip][integration][orphan_locator]") {
    captured_log log;
    chain_fixture fixture{"orphan_tip_locator"};
    REQUIRE(fixture.created());
    fixture.settings().max_checkpoint_height = 0;
    fixture.settings().max_reorg_depth = -1;
    REQUIRE(fixture.start());
    constexpr uint32_t common_height = kth::max_get_headers;
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const base = uint32_t(zulu_time()) - (common_height + 30) * block_spacing;
    std::vector<domain::chain::block> common;
    common.reserve(common_height);
    auto previous = genesis.hash();
    for (uint32_t height = 1; height <= common_height; ++height) {
        common.push_back(mine_block(previous, height, base + height * block_spacing, 0, {}, 0));
        previous = common.back().hash();
    }
    auto const orphan = mine_block(previous, common_height + 1,
        base + (common_height + 1) * block_spacing, 1, {}, 0);
    auto const sibling = mine_block(previous, common_height + 1,
        base + (common_height + 1) * block_spacing + 30, 2, {}, 0);
    auto const extension = mine_block(sibling.hash(), common_height + 2,
        base + (common_height + 2) * block_spacing + 30, 2, {}, 0);
    auto local = common;
    local.push_back(orphan);
    REQUIRE(fixture.organizer().add_headers(headers_of(local)).headers_added == local.size());
    persist_headers(fixture, local, 1);
    REQUIRE(fixture.restart());
    REQUIRE(fixture.organizer().header_tip_hash() == orphan.hash());
    REQUIRE(fixture.organizer().index().find(sibling.hash()) == blockchain::header_index::null_index);

    auto const peer_config = node_settings("orphan_tip_locator_peer");
    // Same advertised height, different tip: height claims cannot find the fork.
    wire_peer peer(peer_config, 9921, common_height + 1);
    std::optional<hash_list> first_locator;
    std::optional<hash_list> adopted_locator;
    bool learned_sibling = false;
    bool adopted = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "orphan_tip_locator");
        run.connect(peer.session);
        first_locator = peer.next_locator(quick);
        REQUIRE(first_locator);
        // Emulate the peer's normal locator matching: use the first known hash,
        // otherwise genesis. Its bounded response holds at most 2000 headers.
        uint32_t matched_height = 0;
        for (auto const& hash : *first_locator) {
            if (hash == sibling.hash()) { matched_height = common_height + 1; break; }
            if (hash == genesis.hash()) break;
            auto const known = std::find_if(common.begin(), common.end(), [&](auto const& block) {
                return block.hash() == hash;
            });
            if (known != common.end()) {
                matched_height = uint32_t(std::distance(common.begin(), known)) + 1;
                break;
            }
        }
        std::vector<domain::chain::block> reply;
        for (uint32_t height = matched_height + 1;
             height <= common_height + 1 && reply.size() < kth::max_get_headers; ++height) {
            reply.push_back(height <= common_height ? common[height - 1] : sibling);
        }
        run.deliver(peer.session, peer.headers(reply));
        learned_sibling = wait_until([&] {
            return fixture.organizer().index().find(sibling.hash()) != blockchain::header_index::null_index;
        }, quick);
        // Reproduce a getheaders message admitted before adoption but still
        // unread on the wire. Use the real session and its execution context.
        auto stale = ::asio::co_spawn(peer.ioc,
            [session = peer.session, tip = orphan.hash()]() -> ::asio::awaitable<code> {
                co_return co_await session->send(domain::message::get_headers{hash_list{tip}, null_hash});
            }, ::asio::use_future);
        auto const stale_ready = stale.wait_for(quick) == std::future_status::ready;
        CHECK(stale_ready);
        if (stale_ready) CHECK(stale.get() == error::success);
        // The sibling alone has equal work. Its later extension can be admitted
        // only if the initial locator let the peer supply that missing sibling.
        run.deliver(peer.session, peer.headers({extension}));
        adopted = wait_until([&] {
            return fixture.organizer().header_tip_hash() == extension.hash();
        }, quick);
        if (adopted) {
            auto const deadline = std::chrono::steady_clock::now() + quick;
            while (std::chrono::steady_clock::now() < deadline) {
                auto const remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now());
                auto next = peer.next_locator(remaining);
                if ( ! next) break;
                if ( ! next->empty() && next->front() == extension.hash()) {
                    adopted_locator = std::move(next);
                    break;
                }
            }
        }
        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    CHECK(stopped_cleanly);
    CHECK(learned_sibling);
    CHECK(adopted);
    REQUIRE(first_locator);
    CHECK(first_locator->front() == orphan.hash());
    CHECK(first_locator->back() == genesis.hash());
    CHECK(first_locator->size() <= kth::max_locator);
    CHECK(std::find(first_locator->begin(), first_locator->end(), common.back().hash()) != first_locator->end());
    REQUIRE(adopted_locator);
    REQUIRE(adopted_locator->size() >= 2);
    CHECK(adopted_locator->front() == extension.hash());
    CHECK((*adopted_locator)[1] == sibling.hash());
    CHECK(std::find(adopted_locator->begin(), adopted_locator->end(), orphan.hash()) == adopted_locator->end());
    auto const persisted = fixture.chain().get_header(common_height + 1);
    REQUIRE(persisted);
    CHECK(domain::chain::hash(*persisted) == sibling.hash());
}

TEST_CASE("integrated: a failed admission read retries without another publication",
          "[header_tip][integration][admission_retry]") {
    captured_log log;
    chain_fixture fixture{"admission_read_retry"};
    REQUIRE(fixture.created());
    fixture.settings().max_checkpoint_height = 0;
    REQUIRE(fixture.start());
    auto& chain = fixture.chain();
    auto const base = uint32_t(zulu_time()) - 30 * block_spacing;
    std::vector<domain::chain::block> headers_only;
    auto previous = domain::chain::block::genesis_regtest().hash();
    for (uint32_t height = 1; height <= 5; ++height) {
        headers_only.push_back(mine_block(previous, height,
            base + height * block_spacing, 0, {}, 0));
        previous = headers_only.back().hash();
    }
    REQUIRE(fixture.organizer().add_headers(headers_of(headers_only)).headers_added == 5);
    persist_headers(fixture, headers_only, 1);

    // Same metadata-fault boundary as the fail-closed body-range controls: a
    // populated set with no built-height marker cannot authorize a range. The
    // synthetic entry is never spent; this case only observes range admission.
    REQUIRE_FALSE(chain.get_utxo_built_height());
    {
        auto const window = chain.begin_utxo_write().value();
        blockchain::utxo_raw_delta delta;
        hash_digest key{};
        key.fill(0xAB);
        delta.inserts.emplace(
            utxoz::make_outpoint(std::span<uint8_t const, 32>{key.data(), 32}, 0),
            blockchain::utxo_raw_value{std::vector<uint8_t>(8, 0x11), 0});
        REQUIRE(chain.apply_utxo_inserts_raw(window, delta.inserts) == database::result_code::success);
    }
    REQUIRE(chain.utxo_count().value() > 0);
    auto const before = chain.chain_view();
    REQUIRE(before);
    auto const peer_config = node_settings("admission_read_retry_peer");
    wire_peer peer(peer_config, 9911, 5);
    bool recover = false;
    SECTION("metadata recovers at the same published height") { recover = true; }
    SECTION("shutdown cancels an owed admission deadline") {}
    bool held = false;
    bool requested = false;
    bool stopped_cleanly = false;
    std::vector<wire_peer::sent_message> before_recovery;
    std::vector<wire_peer::sent_message> after_recovery;
    {
        node_run run(fixture, "admission_read_retry");
        run.connect(peer.session);
        REQUIRE(peer.next_getheaders(quick).has_value());
        run.deliver(peer.session, peer.headers(headers_only));
        held = wait_until([&] {
            return log.count("height could not be read") > 0;
        }, quick);
        REQUIRE(held);
        before_recovery = peer.sent_until_quiet(std::chrono::milliseconds(100));
        // Restore metadata at the SAME connected height. No header, peer event
        // or builder publication follows: only the owned retry can drive it.
        if (recover) {
            REQUIRE(chain.set_utxo_built_height(0) == database::result_code::success);
            requested = wait_until([&] {
                return log.count("trigger=admission_retry") > 0;
            }, quick);
        }
        after_recovery = peer.sent_until_quiet(quiet);
        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    CHECK(stopped_cleanly);
    CHECK(held);
    CHECK(requested == recover);
    CHECK(chain.chain_view() == before);
    CHECK(std::none_of(before_recovery.begin(), before_recovery.end(), [](auto const& sent) {
        return sent.command == "getdata";
    }));
    CHECK(std::any_of(after_recovery.begin(), after_recovery.end(), [](auto const& sent) {
        return sent.command == "getdata";
    }) == recover);
    CHECK(log.count("block_range_request") == size_t(recover));
}

TEST_CASE("integrated: a refused stored block releases the pipeline for a valid replacement",
          "[header_tip][integration][body_recovery]") {
    captured_log log;
    chain_fixture fixture{"body_recovery"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto const prefix = GENERATE(0u, 2u);
    auto previous = domain::chain::block::genesis_regtest().hash();
    if (prefix != 0) {
        auto const staged = stage(fixture, prefix, prefix);
        previous = staged.trunk.back().hash();
    }
    auto const height = prefix + 1;
    auto const timestamp = uint32_t(zulu_time()) - 1200;
    // No paying transactions: claiming an extra satoshi fails in context,
    // while the header, serialization and merkle root remain valid.
    auto const refused = mine_block(previous, height, timestamp, 0, {}, 1);
    REQUIRE(fixture.organizer().add_headers(headers_of({refused})).headers_added == 1);
    persist_headers(fixture, {refused}, height);
    {
        ::asio::io_context io;
        block_storage_input_channel input(io.get_executor(), 2);
        chunk_validated_channel output(io.get_executor(), 2);
        std::atomic<uint32_t> contiguous{height};
        REQUIRE(input.try_send(std::error_code{}, downloaded_chunk{
            .start_height = height, .chunk_id = 0, .blocks = {to_light(refused)},
            .source_peer = nullptr, .generation = fixture.chain().chain_generation()}));
        REQUIRE(input.try_send(std::error_code{}, stop_request{}));
        auto storage = ::asio::co_spawn(io, block_storage_task(fixture.chain(), input,
            output, height, fixture.organizer(), &contiguous), ::asio::use_future);
        io.run();
        storage.get();
        REQUIRE(contiguous.load() == height + 1);
    }

    auto const replacement = mine_block(previous, height, timestamp, 8, {}, 0);
    auto const peer_config = node_settings("body_recovery_peer");
    wire_peer peer(peer_config, 9901, height);
    bool rewound = false;
    bool resumed = false;
    bool alive = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "body_recovery");
        run.start_connections();
        rewound = wait_until([&] {
            return fixture.organizer().header_height() == prefix &&
                log.count("Stepped the active chain off the rejected block") != 0;
        }, quick);
        alive = ! run.network.stopped() &&
            run.orchestrator.wait_for(std::chrono::seconds(0)) == std::future_status::timeout;
        REQUIRE(rewound);
        CHECK(run.received_version_height() == prefix);
        CHECK(run.network.top_block().hash() == previous);
        if (rewound && alive) {
            run.connect(peer.session);
            run.deliver(peer.session, peer.headers({replacement}));
            data_chunk bytes(replacement.serialized_size());
            byte_writer writer(bytes);
            REQUIRE(replacement.to_data(writer));
            REQUIRE(peer.session->block_responses().try_send(
                peer.message(domain::message::block::command, std::move(bytes))));
            resumed = wait_until([&] {
                auto const view = fixture.chain().chain_view();
                return view && view->connected_tip_height == height &&
                    view->tip_hash == replacement.hash();
            }, quick);
        }
        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    CHECK(rewound);
    CHECK(alive);
    CHECK(resumed);
    CHECK(stopped_cleanly);
    auto const retained = fixture.chain().get_header(prefix);
    REQUIRE(retained);
    CHECK(domain::chain::hash(*retained) == previous);
    auto const current = fixture.chain().get_header(height);
    REQUIRE(current);
    CHECK(domain::chain::hash(*current) == replacement.hash());
    auto const refused_idx = fixture.chain().headers().find(refused.hash());
    REQUIRE(refused_idx != blockchain::header_index::null_index);
    CHECK(fixture.chain().headers().has_status(refused_idx, blockchain::header_status::failed_valid));
}

TEST_CASE("integrated: a newly connected block is announced to every peer",
          "[header_tip][integration][tip_announcement]") {
    captured_log log;
    chain_fixture fixture{"announce_tip"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto const staged = stage(fixture, 3, 3);
    auto const& next = staged.next;

    // The block arrives from one peer; another asked for headers (BIP130),
    // and a third did not.
    wire_peer source(node_settings("announce_tip_source"), 9101, 3);
    wire_peer by_headers(node_settings("announce_tip_headers"), 9102, 3);
    wire_peer by_inventory(node_settings("announce_tip_inventory"), 9103, 3);
    by_headers.session->set_prefers_headers(true);

    bool connected = false;
    bool stopped_cleanly = false;
    std::vector<wire_peer::sent_message> to_headers;
    std::vector<wire_peer::sent_message> to_inventory;
    std::vector<std::future<void>> services;
    {
        node_run run(fixture, "announce_tip");
        // What full_node registers, and each peer's service, as p2p_node runs
        // it for its own sessions; these are the test's.
        run.network.set_tip_announcement_handler(
            [&fixture](network::peer_session& peer, hash_digest const& tip, std::optional<hash_digest>& last) {
                return node::sync::announce_tip(fixture.chain().headers(), peer, tip, last);
            });
        for (auto* peer : {&source, &by_headers, &by_inventory}) {
            services.push_back(::asio::co_spawn(peer->ioc,
                run.network.dispatcher().serve(*peer->session), ::asio::use_future));
        }
        run.connect(source.session);
        run.connect(by_headers.session);
        run.connect(by_inventory.session);
        // Whatever the start sends, so what follows is the announcement.
        (void)by_headers.sent_until_quiet(quiet);
        (void)by_inventory.sent_until_quiet(quiet);

        run.deliver(source.session, source.headers({next}));
        data_chunk bytes(next.serialized_size());
        byte_writer writer(bytes);
        REQUIRE(next.to_data(writer));
        REQUIRE(source.session->block_responses().try_send(
            source.message(domain::message::block::command, std::move(bytes))));
        connected = wait_until([&] {
            auto const view = fixture.chain().chain_view();
            return view && view->tip_hash == next.hash();
        }, quick);

        to_headers = by_headers.sent_until_quiet(quiet);
        to_inventory = by_inventory.sent_until_quiet(quiet);
        stopped_cleanly = run.stop_with({source.session, by_headers.session, by_inventory.session},
            std::chrono::seconds(120));
    }
    log.dump("announce_tip");
    REQUIRE(connected);
    CHECK(stopped_cleanly);
    // Every service ended with its session.
    for (auto& service : services) {
        REQUIRE(service.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
        service.get();
    }

    auto const version = by_headers.session->negotiated_version();
    size_t headers_seen = 0;
    for (auto const& sent : to_headers) {
        CHECK(sent.command != domain::message::inventory::command);
        if (sent.command != domain::message::headers::command) continue;
        byte_reader reader(sent.payload);
        auto const headers = domain::message::headers::from_data(reader, version);
        REQUIRE(headers);
        REQUIRE(headers->elements().size() == 1);
        CHECK(domain::chain::hash(headers->elements().front()) == next.hash());
        ++headers_seen;
    }
    CHECK(headers_seen == 1);

    size_t inventories_seen = 0;
    for (auto const& sent : to_inventory) {
        CHECK(sent.command != domain::message::headers::command);
        if (sent.command != domain::message::inventory::command) continue;
        byte_reader reader(sent.payload);
        auto const inventory = domain::message::inventory::from_data(reader, version);
        REQUIRE(inventory);
        REQUIRE(inventory->inventories().size() == 1);
        CHECK(inventory->inventories().front().hash() == next.hash());
        CHECK(inventory->inventories().front().type() ==
            domain::message::inventory_vector::type_id::block);
        ++inventories_seen;
    }
    CHECK(inventories_seen == 1);
}

// =============================================================================
// Compact blocks (BIP152)
// =============================================================================
//
// The node's compact block receiver, wired into the p2p_node as full_node
// wires it, takes what the read loop hands observe_block_message. With the
// orchestrator running and the chain's submission endpoint bound, a block it
// rebuilds is connected through block_chain::submit_block; one it cannot
// rebuild is downloaded through the ordinary range.

namespace {

// The payload of `message` as `peer` would put it on the wire.
template <typename Message>
data_chunk payload_of(wire_peer const& peer, Message const& message) {
    auto const version = peer.session->negotiated_version();
    data_chunk out(message.serialized_size(version));
    byte_writer writer(out);
    REQUIRE(message.to_data(writer, version).has_value());
    REQUIRE(writer.remaining_size() == 0u);
    return out;
}

template <typename Message>
network::raw_message from_peer(wire_peer const& peer, Message const& message) {
    return peer.message(Message::command, payload_of(peer, message));
}

// What the node writes to `peer` from now up to the first message with
// `command`, that one included, within `limit`. Ends early, without it, when
// nothing more arrives in time.
std::vector<network::raw_message> sent_through(wire_peer& peer, std::string_view command,
    std::chrono::milliseconds limit = quick) {

    std::vector<network::raw_message> out;
    auto const deadline = std::chrono::steady_clock::now() + limit;
    while (true) {
        data_chunk heading(24);
        if ( ! peer.read_exact(heading, deadline)) return out;
        char name[13] = {};
        std::memcpy(name, heading.data() + 4, 12);
        uint32_t length = 0;
        std::memcpy(&length, heading.data() + 16, 4);
        data_chunk payload(length);
        if (length > 0 && ! peer.read_exact(payload, deadline)) return out;
        out.push_back(network::raw_message{
            domain::message::heading(0xdab5bffa, std::string(name), length, 0), std::move(payload)});
        if (std::string(name) == command) return out;
    }
}

// The first message with `command` the node writes to `peer` within `limit`.
// The commands of those before it are kept in `skipped`.
std::optional<network::raw_message> next_sent(wire_peer& peer, std::string_view command,
    std::chrono::milliseconds limit = quick, std::vector<std::string>* skipped = nullptr) {

    auto sent = sent_through(peer, command, limit);
    if (sent.empty() || sent.back().heading.command() != command) {
        return std::nullopt;
    }
    if (skipped != nullptr) {
        for (size_t at = 0; at + 1 < sent.size(); ++at) {
            skipped->push_back(sent[at].heading.command());
        }
    }
    return std::move(sent.back());
}

// A block on `parent` that spends the coinbase of the staged chain's first
// block, mature at height 101, with that spend in the mempool when `pooled`.
domain::chain::block spending_block(chain_fixture& fixture, staged_chain const& staged,
    domain::chain::block const& parent, uint32_t height, bool pooled, uint32_t salt = 1) {

    auto const& coinbase = staged.trunk.front().transactions().front();
    constexpr uint64_t fee = 1000;
    auto const spend = spend_p2pkh(coinbase, 0, coinbase.outputs()[0].value() - fee,
        fixture.chain().chain_settings().enabled_flags());
    if (pooled) {
        auto const transaction = std::make_shared<domain::message::transaction const>(spend);
        REQUIRE(fixture.chain().mempool_ref().add(blockchain::mempool_entry{
            .tx = transaction,
            .fee = fee,
            .size = uint32_t(transaction->serialized_size(true)),
            .sigchecks = 1,
            .time_seen = uint64_t(zulu_time())}));
    }
    return mine_block(parent.hash(), height, parent.header().timestamp() + block_spacing, salt, {spend}, fee);
}

// The node's receiver, wired into `network` as full_node wires it and run on
// the network's pool. Ends with the network: the stop ends every wait a
// reconstruction has.
struct compact_receiver {
    p2p_node& network;
    compact_block_receiver receiver;
    std::future<void> running;

    compact_receiver(chain_fixture& fixture, p2p_node& p2p,
        std::chrono::milliseconds blocktxn_timeout = compact_block_receiver::default_blocktxn_timeout)
        : network(p2p)
        , receiver(fixture.chain(), p2p, blocktxn_timeout) {
        network.set_compact_block_receiver(&receiver);
        running = ::asio::co_spawn(network.thread_pool().get_executor(), receiver.run(), ::asio::use_future);
    }

    ~compact_receiver() {
        network.stop();
        bool const ended = running.wait_for(std::chrono::seconds(120)) == std::future_status::ready;
        CHECK(ended);
        if (ended) running.get();
        network.set_compact_block_receiver(nullptr);
    }

    // Reconstructions under way, as the receiver's own task counts them.
    size_t pending() {
        auto answer = ::asio::co_spawn(network.thread_pool().get_executor(), receiver.pending(), ::asio::use_future);
        REQUIRE(answer.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        return answer.get();
    }

    compact_receiver(compact_receiver const&) = delete;
    compact_receiver& operator=(compact_receiver const&) = delete;
};

// A started network with no orchestrator: what goes to the header ingest
// stays in its command channel, for the case to read.
struct started_network {
    network::settings const config;
    p2p_node network;

    explicit started_network(std::string const& tag)
        : config(node_settings(tag))
        , network(config) {
        auto started = ::asio::co_spawn(network.thread_pool().get_executor(),
            [this]() -> ::asio::awaitable<int> {
                auto const ec = co_await network.start();
                co_return ec.value();
            }, ::asio::use_future);
        REQUIRE(started.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        REQUIRE(started.get() == 0);
    }

    ~started_network() { network.stop(); }

    started_network(started_network const&) = delete;
    started_network& operator=(started_network const&) = delete;
};

// The header of `hash` went to the ingest from `peer`, as a cmpctblock's does
// when its block is to be downloaded. Taken off the channel: it holds the
// session, which must not outlive the peer's context.
void require_ingested(p2p_node& network, peer_ptr const& peer, hash_digest const& hash,
    std::chrono::milliseconds limit = quick) {

    std::optional<kth::node::detail::ingest_submit> submitted;
    REQUIRE(wait_until([&] {
        return network.header_ingest().commands.try_receive(
            [&](std::error_code ec, kth::node::detail::ingest_command command) {
                if (ec) return;
                if (auto const* batch = std::get_if<kth::node::detail::ingest_submit>(&command)) {
                    submitted = *batch;
                }
            });
    }, limit));
    REQUIRE(submitted.has_value());
    CHECK(submitted->peer == peer);
    REQUIRE(submitted->headers.size() == 1u);
    CHECK(domain::chain::hash(submitted->headers.front()) == hash);
}

bool nothing_ingested(p2p_node& network) {
    return ! network.header_ingest().commands.try_receive(
        [](std::error_code, kth::node::detail::ingest_command) {});
}

data_chunk serialized(domain::chain::block const& blk) {
    data_chunk bytes(blk.serialized_size());
    byte_writer writer(bytes);
    REQUIRE(blk.to_data(writer));
    return bytes;
}

// Answer the getheaders the connection starts with: nothing past the tip.
void confirm_tip(node_run& run, wire_peer& peer, captured_log const& log, uint32_t height) {
    run.connect(peer.session);
    REQUIRE(peer.next_getheaders(quick).has_value());
    run.deliver(peer.session, peer.headers({}));
    auto const synced = "Fully synced at height " + std::to_string(height);
    REQUIRE(wait_until([&] { return log.count(synced) > 0; }, quick));
}

bool connected_at(chain_fixture& fixture, domain::chain::block const& blk, size_t height) {
    auto const view = fixture.chain().chain_view();
    return view && view->connected_tip_height == height && view->tip_hash == blk.hash();
}

} // namespace

TEST_CASE("integrated: a compact block whose transactions are in the mempool connects without a download",
          "[header_tip][integration][compact_blocks]") {
    bool known_header = false;
    SECTION("the compact block brings its header") {}
    SECTION("its header is already the next one on the active chain") { known_header = true; }

    captured_log log;
    chain_fixture fixture{"compact_mempool"};
    REQUIRE(fixture.created());
    auto submissions = std::make_shared<blockchain::block_submission_channel>(4, 1);
    REQUIRE(fixture.start(submissions));
    auto const staged = stage(fixture, 100, 100);
    auto const block = spending_block(fixture, staged, staged.trunk.back(), 101, true);
    if (known_header) {
        REQUIRE(fixture.organizer().add_headers(headers_of({block})).headers_added == 1u);
        persist_headers(fixture, {block}, 101);
    }
    auto const compact = domain::message::compact_block::factory_from_block(domain::message::block{block});
    REQUIRE(compact.short_ids().size() == 1u);
    wire_peer peer(node_settings("compact_mempool_peer"), 9801, 100);

    bool connected = false;
    bool stopped_cleanly = false;
    std::vector<wire_peer::sent_message> sent;
    {
        node_run run(fixture, "compact_mempool", node_header_walk_timing, submissions.get());
        compact_receiver receiver(fixture, run.network);
        if (known_header) {
            // The walk from that header is under way and no body range is
            // open: the cmpctblock supplies the body.
            run.connect(peer.session);
            auto const asked = peer.next_getheaders(quick);
            REQUIRE(asked);
            CHECK(*asked == block.hash());
        } else {
            confirm_tip(run, peer, log, 100);
        }
        CHECK_FALSE(run.network.observe_block_message(peer.session, from_peer(peer, compact)));
        connected = wait_until([&] { return connected_at(fixture, block, 101); }, quick);
        sent = peer.sent_until_quiet(quiet);
        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    log.dump("compact_mempool");
    REQUIRE(connected);
    CHECK(stopped_cleanly);
    CHECK_FALSE(fixture.chain().mempool_ref().contains(block.transactions()[1].hash()));
    // Neither the block nor any of its transactions was asked for.
    CHECK(std::none_of(sent.begin(), sent.end(), [](wire_peer::sent_message const& message) {
        return message.command == domain::message::get_data::command ||
            message.command == domain::message::get_block_transactions::command;
    }));
    CHECK(log.count("block_range_request") == 0u);
}

TEST_CASE("integrated: missing transactions come with blocktxn, and a block that cannot be rebuilt is downloaded",
          "[header_tip][integration][compact_blocks]") {
    enum class answer { complete, wrong_transaction, other_block, other_block_first, none, truncated, trailing,
        collision, merkle };
    auto reply = answer::complete;
    SECTION("the requested transaction completes the block") {}
    SECTION("a wrong transaction") { reply = answer::wrong_transaction; }
    SECTION("an answer for another block") { reply = answer::other_block; }
    SECTION("an answer for another block, and then the block's own") { reply = answer::other_block_first; }
    SECTION("no answer in time") { reply = answer::none; }
    SECTION("an answer cut short") { reply = answer::truncated; }
    SECTION("an answer with a byte past its end") { reply = answer::trailing; }
    SECTION("a repeated short ID: nothing is asked for") { reply = answer::collision; }
    SECTION("every short ID matched, and the merkle root not") { reply = answer::merkle; }

    captured_log log;
    chain_fixture fixture{"compact_missing"};
    REQUIRE(fixture.created());
    auto submissions = std::make_shared<blockchain::block_submission_channel>(4, 1);
    REQUIRE(fixture.start(submissions));
    auto const staged = stage(fixture, 100, 100);
    auto const block = spending_block(fixture, staged, staged.trunk.back(), 101, false);
    auto compact = domain::message::compact_block::factory_from_block(domain::message::block{block});
    if (reply == answer::collision) {
        auto ids = compact.short_ids();
        ids.push_back(ids.front());
        compact = domain::message::compact_block(compact.header(), compact.nonce(),
            std::move(ids), compact.transactions());
    }
    if (reply == answer::merkle) {
        auto coinbase = domain::message::prefilled_transaction::create(0,
            coinbase_tx(101, 999, block.transactions()[0].outputs()[0].value()));
        REQUIRE(coinbase);
        compact = domain::message::compact_block(compact.header(), compact.nonce(),
            compact.short_ids(), {std::move(*coinbase)});
    }
    wire_peer peer(node_settings("compact_missing_peer"), 9802, 100);
    // An answer for another block is not the one waited for, either.
    bool const waits = reply == answer::none || reply == answer::truncated || reply == answer::trailing ||
        reply == answer::other_block;
    bool const completes = reply == answer::complete || reply == answer::other_block_first;

    bool rebuilt = false;
    bool downloaded = false;
    bool stopped_cleanly = false;
    std::vector<std::string> skipped;
    std::vector<wire_peer::sent_message> sent;
    {
        node_run run(fixture, "compact_missing", node_header_walk_timing, submissions.get());
        compact_receiver receiver(fixture, run.network,
            waits ? std::chrono::milliseconds(1000) : compact_block_receiver::default_blocktxn_timeout);
        confirm_tip(run, peer, log, 100);
        CHECK_FALSE(run.network.observe_block_message(peer.session, from_peer(peer, compact)));

        if (reply != answer::collision) {
            auto const asked = next_sent(peer, domain::message::get_block_transactions::command);
            REQUIRE(asked);
            byte_reader reader(asked->payload);
            auto const request = domain::message::get_block_transactions::from_data(reader,
                peer.session->negotiated_version());
            REQUIRE(request);
            CHECK(request->block_hash() == block.hash());
            CHECK(request->indexes() == std::vector<uint64_t>{1});
            CHECK(fixture.chain().chain_view()->connected_tip_height == 100u);

            if (reply == answer::other_block_first) {
                // As a late answer to a request the node gave up on: it takes
                // nothing from the reconstruction under way.
                domain::message::block_transactions const late(staged.trunk.back().hash(),
                    domain::chain::transaction::list{block.transactions()[0]});
                CHECK(run.network.observe_block_message(peer.session,
                    peer.message(domain::message::block_transactions::command, payload_of(peer, late))));
            }
            if (reply != answer::none) {
                domain::message::block_transactions const answered(
                    reply == answer::other_block ? staged.trunk.back().hash() : block.hash(),
                    domain::chain::transaction::list{reply == answer::wrong_transaction
                        ? block.transactions()[0] : block.transactions()[1]});
                auto payload = payload_of(peer, answered);
                if (reply == answer::truncated) payload.pop_back();
                if (reply == answer::trailing) payload.push_back(0);
                auto const taken = run.network.observe_block_message(peer.session,
                    peer.message(domain::message::block_transactions::command, std::move(payload)));
                // Taken whole by the reconstruction waiting for it; cut short or
                // with more, not taken at all, and the reconstruction waits it out.
                CHECK(taken == (reply != answer::truncated && reply != answer::trailing));
            }
        }

        if (completes) {
            rebuilt = wait_until([&] { return connected_at(fixture, block, 101); }, quick);
            sent = peer.sent_until_quiet(quiet);
        } else {
            // Downloaded the ordinary way: the header goes to the ingest, a
            // range asks the peer for the block, and the block connects.
            auto const full = next_sent(peer, domain::message::get_data::command, quick, &skipped);
            REQUIRE(full);
            byte_reader reader(full->payload);
            auto const request = domain::message::get_data::from_data(reader, peer.session->negotiated_version());
            REQUIRE(request);
            REQUIRE(request->inventories().size() == 1u);
            CHECK(request->inventories().front().hash() == block.hash());
            CHECK_FALSE(peer.session->stopped());
            REQUIRE(peer.session->block_responses().try_send(
                peer.message(domain::message::block::command, serialized(block))));
            downloaded = wait_until([&] { return connected_at(fixture, block, 101); }, quick);
        }
        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    log.dump("compact_missing");
    CHECK(stopped_cleanly);
    if (completes) {
        REQUIRE(rebuilt);
        CHECK(std::none_of(sent.begin(), sent.end(), [](wire_peer::sent_message const& message) {
            return message.command == domain::message::get_data::command;
        }));
        CHECK(log.count("block_range_request") == 0u);
    } else {
        REQUIRE(downloaded);
        if (reply == answer::collision) {
            CHECK(std::find(skipped.begin(), skipped.end(),
                domain::message::get_block_transactions::command) == skipped.end());
        }
    }
}

TEST_CASE("a cmpctblock is left to the header ingest during initial sync, and when its block cannot be rebuilt",
          "[header_tip][compact_blocks]") {
    enum class setup { initial_sync, queue_full, no_submission, trailing_byte, too_many, no_work, wrong_bits };
    auto when = setup::initial_sync;
    SECTION("headers ahead of the connected tip: initial sync") {}
    SECTION("a peer whose queue is full is not waited on for getblocktxn") { when = setup::queue_full; }
    SECTION("a chain that takes no submission") { when = setup::no_submission; }
    SECTION("a byte past the cmpctblock") { when = setup::trailing_byte; }
    SECTION("a header whose hash misses its target") { when = setup::no_work; }
    SECTION("a header that asks other work than the next block's") { when = setup::wrong_bits; }
#if defined(KTH_CURRENCY_BCH)
    SECTION("more transactions than the next block can hold") { when = setup::too_many; }
#endif

    chain_fixture fixture{"compact_refused"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());   // no submission endpoint
    auto const staged = stage(fixture, when == setup::initial_sync ? 102u : 100u, 100);
    if (when == setup::initial_sync) {
        REQUIRE_FALSE(fixture.chain().synchronization().caught_up);
    }
    // On the connected tip, as the next block would be.
    auto const& tip = staged.trunk[99];
    REQUIRE(tip.hash() == fixture.chain().chain_view()->tip_hash);
    auto const block = spending_block(fixture, staged, tip, 101, when == setup::no_submission, 7);
    auto compact = domain::message::compact_block::factory_from_block(domain::message::block{block});
#if defined(KTH_CURRENCY_BCH)
    if (when == setup::too_many) {
        auto const limit = size_t(fixture.chain().chain_view()->state->dynamic_max_block_size() /
            min_transaction_size_descartes);
        domain::message::compact_block::short_id_list ids(limit);
        for (size_t at = 0; at < limit; ++at) ids[at] = uint64_t(at);
        compact = domain::message::compact_block(compact.header(), compact.nonce(),
            std::move(ids), compact.transactions());
    }
#endif
    if (when == setup::no_work || when == setup::wrong_bits) {
        // The block's own transactions, under a header the chain refuses
        // before anything is rebuilt.
        auto const mined = compact.header();
        auto bits = mined.bits();
        if (when == setup::wrong_bits) {
            --bits;
        }
        auto nonce = mined.nonce();
        auto header = mined;
        do {
            header = domain::chain::header(mined.version(), mined.previous_block_hash(),
                mined.merkle(), mined.timestamp(), bits, ++nonce);
        } while (when == setup::no_work &&
                 header.is_valid_proof_of_work(domain::chain::hash(header), /*retarget*/ false));
        auto const refused = header.bits() != fixture.chain().chain_view()->state->work_required() ||
            ! header.is_valid_proof_of_work(domain::chain::hash(header), /*retarget*/ false);
        REQUIRE(refused);
        compact = domain::message::compact_block(header, compact.nonce(),
            compact.short_ids(), compact.transactions());
    }
    wire_peer peer(node_settings("compact_refused_peer"), 9803, 100, true);
    if (when == setup::queue_full) {
        REQUIRE(peer.fill_outbound() == network::peer_session::outbound_capacity);
    }

    started_network run("compact_refused");
    compact_receiver receiver(fixture, run.network);
    auto raw = from_peer(peer, compact);
    if (when == setup::trailing_byte) {
        raw.payload.push_back(0);
    }
    CHECK_FALSE(run.network.observe_block_message(peer.session, raw));
    require_ingested(run.network, peer.session, domain::chain::hash(compact.header()));
    CHECK(wait_until([&] { return receiver.pending() == 0u; }, quick));
    CHECK(fixture.chain().chain_view()->connected_tip_height == 100u);
    CHECK_FALSE(peer.session->stopped());
}

// Whoever asks the receiver something waits for its answer. One that asked
// just before the receiver's task ended is answered as it ends, and does not
// wait for a task that will never look at its question.
TEST_CASE("a question the receiver had not taken when it ended is answered", "[header_tip][compact_blocks]") {
    chain_fixture fixture{"compact_question_at_stop"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    started_network run("compact_question_at_stop");
    compact_block_receiver receiver(fixture.chain(), run.network);
    run.network.stop();
    REQUIRE(run.network.stopped());

    // One thread, in this order: the question is in the receiver's queue
    // before its task starts, and the task finds the network stopped.
    ::asio::io_context io;
    auto asked = ::asio::co_spawn(io, receiver.pending(), ::asio::use_future);
    // And a blocktxn no task took: the receiver holds its peer's session
    // until it ends, and no longer.
    wire_peer peer(node_settings("compact_question_at_stop_peer"), 9815, 100);
    auto const held = peer.session.use_count();
    REQUIRE(receiver.deliver(peer.session, domain::message::block_transactions{}));
    CHECK(peer.session.use_count() == held + 1);
    auto ended = ::asio::co_spawn(io, receiver.run(), ::asio::use_future);
    io.run_for(std::chrono::seconds(10));

    REQUIRE(ended.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    REQUIRE(asked.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    CHECK(asked.get() == 0u);
    CHECK(peer.session.use_count() == held);
}

TEST_CASE("at most three blocks are rebuilt at once, one per peer", "[header_tip][compact_blocks]") {
    chain_fixture fixture{"compact_bounds"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto const staged = stage(fixture, 100, 100);
    // Blocks at 101 whose spend the mempool lacks: each reconstruction asks
    // its peer and waits.
    std::vector<domain::chain::block> blocks;
    for (uint32_t salt = 1; salt <= 4; ++salt) {
        blocks.push_back(spending_block(fixture, staged, staged.trunk.back(), 101, false, salt));
    }
    wire_peer p(node_settings("compact_bounds_p"), 9811, 100);
    wire_peer q(node_settings("compact_bounds_q"), 9812, 100);
    wire_peer r(node_settings("compact_bounds_r"), 9813, 100);
    wire_peer s(node_settings("compact_bounds_s"), 9814, 100);
    started_network run("compact_bounds");
    compact_receiver receiver(fixture, run.network);

    auto const offer = [&](wire_peer& peer, domain::chain::block const& blk) {
        auto const compact = domain::message::compact_block::factory_from_block(domain::message::block{blk});
        CHECK_FALSE(run.network.observe_block_message(peer.session, from_peer(peer, compact)));
    };
    auto const asked = [](wire_peer& peer, std::chrono::milliseconds limit) {
        return next_sent(peer, domain::message::get_block_transactions::command, limit).has_value();
    };

    offer(p, blocks[0]);
    REQUIRE(asked(p, quick));
    // The same block again, from that peer or another: left alone, neither
    // asked for again nor downloaded beside the reconstruction.
    for (auto* peer : {&p, &q}) {
        offer(*peer, blocks[0]);
        CHECK_FALSE(asked(*peer, std::chrono::milliseconds(300)));
        CHECK(nothing_ingested(run.network));
    }
    // Another block from a peer already rebuilding one is downloaded instead.
    offer(p, blocks[1]);
    require_ingested(run.network, p.session, blocks[1].hash());
    // Two more peers take the other two reconstructions...
    offer(q, blocks[2]);
    REQUIRE(asked(q, quick));
    offer(r, blocks[3]);
    REQUIRE(asked(r, quick));
    CHECK(receiver.pending() == compact_block_receiver::max_reconstructions);
    // ...and a fourth peer's block is downloaded instead.
    offer(s, blocks[1]);
    require_ingested(run.network, s.session, blocks[1].hash());
    CHECK(fixture.chain().chain_view()->connected_tip_height == 100u);
}

namespace {

// Finish the version handshake with the node's session from the test's end,
// as a peer of `protocol_version`, and read what the node sends after it up
// to the fee filter: the peer's service sends its first one as it starts,
// after the handshake's sendheaders and sendcmpct. The sendcmpct among it, if
// any.
std::optional<domain::message::send_compact> handshake(wire_peer& peer, uint64_t nonce,
    uint32_t protocol_version, std::vector<std::string>* commands = nullptr) {

    domain::message::version version;
    version.set_value(protocol_version);
    version.set_services(domain::message::version::service::node_network);
    version.set_timestamp(uint64_t(zulu_time()));
    version.set_nonce(nonce);
    version.set_user_agent("/kth-compact-test/");
    version.set_start_height(0);
    version.set_relay(false);
    auto const hello = domain::message::serialize(protocol_version, version, 0xdab5bffa);
    auto const ready = domain::message::serialize(protocol_version, domain::message::verack{}, 0xdab5bffa);
    ::asio::write(peer.client, ::asio::buffer(hello));
    ::asio::write(peer.client, ::asio::buffer(ready));

    auto const sent = sent_through(peer, domain::message::fee_filter::command);
    REQUIRE_FALSE(sent.empty());
    REQUIRE(sent.back().heading.command() == domain::message::fee_filter::command);
    if (commands) {
        for (auto const& message : sent) {
            commands->push_back(message.heading.command());
        }
    }
    for (auto const& message : sent) {
        if (message.heading.command() != domain::message::send_compact::command) continue;
        byte_reader reader(message.payload);
        auto const parsed = domain::message::send_compact::from_data(reader, protocol_version);
        REQUIRE(parsed);
        CHECK(reader.remaining_size() == 0u);
        return *parsed;
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("integrated: up to three peers are asked for high-bandwidth compact blocks",
          "[header_tip][integration][compact_blocks]") {
    bool high_bandwidth = true;
    SECTION("with node.compact_blocks_high_bandwidth on") {}
    SECTION("with it off, every peer is asked for low bandwidth") { high_bandwidth = false; }

    auto config = node_settings("compact_asking");
    config.channel_handshake_seconds = 5;
    // Declared first, so they outlive the network: their contexts run the
    // tasks the supervisor gives the peers.
    std::vector<std::unique_ptr<wire_peer>> peers;
    p2p_node network(config);
    network.set_compact_high_bandwidth(high_bandwidth);
    // A fee filter for every peer, so each peer's service sends one as it
    // starts, after what the handshake sends.
    network.set_fee_filter_handler(
        [](kth::network::peer_session&) -> ::asio::awaitable<std::optional<uint64_t>> {
            co_return uint64_t{1000};
        });
    auto started = ::asio::co_spawn(network.thread_pool().get_executor(),
        [&network]() -> ::asio::awaitable<int> {
            auto const ec = co_await network.start();
            co_return ec.value();
        }, ::asio::use_future);
    REQUIRE(started.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    REQUIRE(started.get() == 0);
    auto running = ::asio::co_spawn(network.thread_pool().get_executor(),
        [&network]() -> ::asio::awaitable<int> {
            auto const ec = co_await network.run();
            co_return ec.value();
        }, ::asio::use_future);

    using seam = kth::node::detail::p2p_node_test_seam;
    auto const connect = [&](uint64_t nonce, uint32_t protocol_version) {
        peers.push_back(std::make_unique<wire_peer>(node_settings("compact_asking_peer"), 0, 0, true));
        REQUIRE(seam::queue_peer(network, peers.back()->session));
        return handshake(*peers.back(), nonce, protocol_version);
    };

    // A peer whose version predates BIP152 is not offered compact blocks,
    // and takes no slot.
    CHECK_FALSE(connect(0x151fff, domain::message::version::level::bip133));
    CHECK(seam::high_bandwidth_compact_peers(network) == 0u);
    for (uint64_t i = 0; i < 4; ++i) {
        CAPTURE(i);
        auto const asked = connect(0x152000 + i, domain::message::version::level::invalid_cb_no_ban);
        REQUIRE(asked);
        CHECK(asked->version() == 1u);
        CHECK(asked->high_bandwidth_mode() == (high_bandwidth && i < p2p_node::max_high_bandwidth_compact_peers));
    }
    CHECK(seam::high_bandwidth_compact_peers(network) ==
        (high_bandwidth ? p2p_node::max_high_bandwidth_compact_peers : 0u));

    if (high_bandwidth) {
        // A slot is given back when its peer goes, and the next peer takes it.
        peers[1]->session->stop();
        REQUIRE(wait_until([&] {
            return seam::high_bandwidth_compact_peers(network) == p2p_node::max_high_bandwidth_compact_peers - 1;
        }, quick));
        auto const replacement = connect(0x152004, domain::message::version::level::invalid_cb_no_ban);
        REQUIRE(replacement);
        CHECK(replacement->high_bandwidth_mode());
        CHECK(seam::high_bandwidth_compact_peers(network) == p2p_node::max_high_bandwidth_compact_peers);
    }

    network.stop();
    REQUIRE(running.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
    CHECK(running.get() == 0);
}

// A peer that connects later is told the connected tip's height in the
// version message, not the height the node started at: the height the
// handshake reads follows each block the coordinator connects.
TEST_CASE("integrated: the version message's height follows the connected tip",
          "[header_tip][integration][tip_announcement]") {
    captured_log log;
    chain_fixture fixture{"version_height"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    auto const staged = stage(fixture, 3, 3);
    auto const& next = staged.next;

    wire_peer source(node_settings("version_height_source"), 9111, 3);
    bool followed = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "version_height");
        run.start_connections();
        CHECK(run.received_version_height() == 3);
        run.connect(source.session);
        run.deliver(source.session, source.headers({next}));
        data_chunk bytes(next.serialized_size());
        byte_writer writer(bytes);
        REQUIRE(next.to_data(writer));
        REQUIRE(source.session->block_responses().try_send(
            source.message(domain::message::block::command, std::move(bytes))));
        followed = wait_until([&] {
            auto const top = run.network.top_block();
            return top.height() == 4 && top.hash() == next.hash();
        }, quick);
        REQUIRE(followed);
        CHECK(run.received_version_height() == 4);
        stopped_cleanly = run.stop_with({source.session}, std::chrono::seconds(120));
    }
    log.dump("version_height");
    REQUIRE(followed);
    CHECK(stopped_cleanly);
}

TEST_CASE("integrated: a new peer receives the rewound connected height before replacement bodies arrive",
          "[header_tip][integration][version_height]") {
    captured_log log;
    chain_fixture fixture{"version_height_rewind"};
    REQUIRE(fixture.created());
    fixture.settings().max_checkpoint_height = 0;
    fixture.settings().max_reorg_depth = -1;
    REQUIRE(fixture.start());
    auto const staged = stage(fixture, 5, 5);
    constexpr uint32_t fork_height = 3;
    auto previous = staged.trunk[fork_height - 1].hash();
    std::vector<domain::chain::block> branch;
    for (uint32_t height = fork_height + 1; height <= 6; ++height) {
        branch.push_back(mine_block(previous, height,
            staged.trunk.back().header().timestamp() + height * block_spacing, 1, {}, 0));
        previous = branch.back().hash();
    }
    wire_peer source(node_settings("version_height_rewind_source"), 9112, 6);
    {
        node_run run(fixture, "version_height_rewind");
        run.start_connections();
        CHECK(run.received_version_height() == 5);
        run.connect(source.session);
        run.deliver(source.session, source.headers(branch));
        REQUIRE(wait_until([&] {
            auto const view = fixture.chain().chain_view();
            return view && view->connected_tip_height == fork_height &&
                view->tip_hash == staged.trunk[fork_height - 1].hash() &&
                fixture.organizer().header_tip_hash() == branch.back().hash();
        }, quick));
        // No replacement body is sent. A later connection must already see
        // the connected fork, rather than either the old tip or the header tip.
        REQUIRE(wait_until([&] {
            auto const top = run.network.top_block();
            return top.height() == fork_height &&
                top.hash() == staged.trunk[fork_height - 1].hash();
        }, quick));
        CHECK(run.received_version_height() == fork_height);
        CHECK(run.stop_with({source.session}, std::chrono::seconds(120)));
    }
    log.dump("version_height_rewind");
}

TEST_CASE("integrated: a peer answering below a deep fork is followed to its heavier branch",
          "[header_tip][integration][held_batch]") {
    // The node holds a chain that leaves the peer's after `common_height`, by
    // more blocks than the locator lists densely. The first entry of its
    // locator the peer knows is then thousands of blocks below the fork, and
    // the peer answers with 2000 headers the node already holds (#927).
    captured_log log;
    chain_fixture fixture{"held_batch_fork"};
    REQUIRE(fixture.created());
    fixture.settings().max_checkpoint_height = 0;
    fixture.settings().max_reorg_depth = -1;
    REQUIRE(fixture.start());
    constexpr uint32_t common_height = 6000;
    constexpr uint32_t local_length = 6000;
    constexpr uint32_t peer_length = 8000;
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const base = uint32_t(zulu_time()) - (common_height + peer_length + 30) * block_spacing;
    std::vector<domain::chain::block> local;
    std::vector<domain::chain::block> remote;
    local.reserve(common_height + local_length);
    remote.reserve(common_height + peer_length);
    auto previous = genesis.hash();
    for (uint32_t height = 1; height <= common_height; ++height) {
        local.push_back(mine_block(previous, height, base + height * block_spacing, 0, {}, 0));
        previous = local.back().hash();
    }
    remote = local;
    auto local_previous = previous;
    for (uint32_t height = common_height + 1; height <= common_height + local_length; ++height) {
        local.push_back(mine_block(local_previous, height, base + height * block_spacing, 1, {}, 0));
        local_previous = local.back().hash();
    }
    auto remote_previous = previous;
    for (uint32_t height = common_height + 1; height <= common_height + peer_length; ++height) {
        remote.push_back(mine_block(remote_previous, height, base + height * block_spacing + 30, 2, {}, 0));
        remote_previous = remote.back().hash();
    }
    REQUIRE(fixture.organizer().add_headers(headers_of(local)).headers_added == local.size());
    persist_headers(fixture, local, 1);
    REQUIRE(fixture.restart());
    REQUIRE(fixture.organizer().header_tip_hash() == local.back().hash());

    // The peer's side of getheaders: the first locator entry on its chain,
    // then at most 2000 headers after it.
    std::map<hash_digest, uint32_t> remote_height;
    remote_height.emplace(genesis.hash(), 0);
    for (uint32_t i = 0; i < remote.size(); ++i) {
        remote_height.emplace(remote[i].hash(), i + 1);
    }
    auto answer = [&](hash_list const& locator) {
        uint32_t matched = 0;
        for (auto const& hash : locator) {
            if (auto const found = remote_height.find(hash); found != remote_height.end()) {
                matched = found->second;
                break;
            }
        }
        std::vector<domain::chain::block> reply;
        for (uint32_t height = matched + 1;
             height <= remote.size() && reply.size() < kth::max_get_headers; ++height) {
            reply.push_back(remote[height - 1]);
        }
        return std::pair{matched, std::move(reply)};
    };

    auto const peer_config = node_settings("held_batch_fork_peer");
    wire_peer peer(peer_config, 9951, common_height + peer_length);
    std::optional<uint32_t> first_match;
    bool adopted = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "held_batch_fork");
        run.connect(peer.session);
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ( ! adopted && std::chrono::steady_clock::now() < deadline) {
            auto const locator = peer.next_locator(quick);
            if ( ! locator) break;
            auto [matched, reply] = answer(*locator);
            if ( ! first_match) first_match = matched;
            run.deliver(peer.session, peer.headers(reply));
            adopted = wait_until([&] {
                return fixture.organizer().header_tip_hash() == remote.back().hash();
            }, std::chrono::milliseconds(200));
        }
        if ( ! adopted) log.dump("held_batch_fork");
        stopped_cleanly = run.stop_with({peer.session}, std::chrono::seconds(120));
    }
    CHECK(stopped_cleanly);
    // The scenario holds: the first answer is a full batch the node already
    // has, ending below the fork.
    REQUIRE(first_match);
    CHECK(*first_match + kth::max_get_headers <= common_height);
    CHECK(adopted);
    CHECK(fixture.organizer().header_tip_hash() == remote.back().hash());
}

TEST_CASE("integrated: the bodies past the checkpoint are asked for after a switch during header sync",
          "[header_tip][integration][fast_range]") {
    // The first peer serves a lighter branch past the checkpoint; before the
    // header walk is over, a second peer brings a heavier one and the chain
    // switches to it. The switch opens a range up to its branch head. Then the
    // walk completes and the FAST range to the checkpoint replaces it. Once the
    // FAST range is done, the bodies past the checkpoint are still owed.
    captured_log log;
    chain_fixture fixture{"fast_range_after_switch"};
    REQUIRE(fixture.created());
    constexpr uint32_t checkpoint = 20;
    constexpr uint32_t light_length = 5;
    constexpr uint32_t heavy_length = 10;
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const base = uint32_t(zulu_time()) - (checkpoint + heavy_length + 30) * block_spacing;
    std::vector<domain::chain::block> light;
    auto previous = genesis.hash();
    for (uint32_t height = 1; height <= checkpoint; ++height) {
        light.push_back(mine_block(previous, height, base + height * block_spacing, 0, {}, 0));
        previous = light.back().hash();
    }
    auto heavy = light;
    auto light_previous = previous;
    for (uint32_t height = checkpoint + 1; height <= checkpoint + light_length; ++height) {
        light.push_back(mine_block(light_previous, height, base + height * block_spacing, 1, {}, 0));
        light_previous = light.back().hash();
    }
    auto heavy_previous = previous;
    for (uint32_t height = checkpoint + 1; height <= checkpoint + heavy_length; ++height) {
        heavy.push_back(mine_block(heavy_previous, height, base + height * block_spacing + 30, 2, {}, 0));
        heavy_previous = heavy.back().hash();
    }
    fixture.settings().checkpoints.emplace_back(genesis.hash(), 0);
    fixture.settings().checkpoints.emplace_back(heavy[checkpoint - 1].hash(), checkpoint);
    fixture.settings().derive_checkpoints();
    fixture.settings().max_reorg_depth = -1;
    REQUIRE(fixture.settings().trusted_checkpoint_height() == checkpoint);
    REQUIRE(fixture.start());

    std::map<hash_digest, domain::chain::block const*> bodies;
    for (auto const& block : light) bodies.emplace(block.hash(), &block);
    for (auto const& block : heavy) bodies.emplace(block.hash(), &block);

    auto const light_config = node_settings("fast_range_light_peer");
    auto const heavy_config = node_settings("fast_range_heavy_peer");
    wire_peer light_peer(light_config, 9971, checkpoint + light_length);
    wire_peer heavy_peer(heavy_config, 9972, checkpoint + heavy_length);

    // A peer's side of getheaders and getdata, over its own chain.
    auto answer_headers = [&](wire_peer& peer, std::vector<domain::chain::block> const& chain,
                              data_chunk const& payload) {
        byte_reader reader(payload);
        auto request = domain::message::get_headers::from_data(reader, peer.session->negotiated_version());
        REQUIRE(request);
        size_t matched = 0;
        for (auto const& hash : request->start_hashes()) {
            auto const found = std::find_if(chain.begin(), chain.end(),
                [&](auto const& block) { return block.hash() == hash; });
            if (found != chain.end()) {
                matched = size_t(std::distance(chain.begin(), found)) + 1;
                break;
            }
        }
        return peer.headers({chain.begin() + matched, chain.end()});
    };
    // getdata is held until the FAST range has replaced the range the switch
    // opened: on mainnet the switch's range had barely started when it was
    // replaced, so the bodies past the checkpoint were never stored by it.
    std::vector<std::pair<wire_peer*, data_chunk>> held_getdata;
    auto send_bodies = [&](wire_peer& peer, data_chunk const& payload) {
        byte_reader reader(payload);
        auto request = domain::message::get_data::from_data(reader, peer.session->negotiated_version());
        REQUIRE(request);
        for (auto const& item : request->inventories()) {
            auto const found = bodies.find(item.hash());
            if (found == bodies.end()) continue;
            // Where the session's read loop puts a block for the download
            // task waiting on it.
            data_chunk bytes(found->second->serialized_size());
            byte_writer writer(bytes);
            REQUIRE(found->second->to_data(writer));
            REQUIRE(peer.session->block_responses().try_send(
                peer.message(domain::message::block::command, std::move(bytes))));
        }
    };
    auto serve = [&](wire_peer& peer, std::vector<domain::chain::block> const& chain,
                     node_run& run) {
        bool const fast_started = log.count("Starting FAST block sync") > 0;
        for (auto const& sent : peer.sent_until_quiet(std::chrono::milliseconds(20))) {
            if (sent.command == domain::message::get_headers::command) {
                run.deliver(peer.session, answer_headers(peer, chain, sent.payload));
            } else if (sent.command == domain::message::get_data::command) {
                if (fast_started) {
                    send_bodies(peer, sent.payload);
                } else {
                    held_getdata.emplace_back(&peer, sent.payload);
                }
            }
        }
        if (fast_started) {
            for (auto const& [held_peer, payload] : held_getdata) {
                send_bodies(*held_peer, payload);
            }
            held_getdata.clear();
        }
    };

    bool switched = false;
    bool reached = false;
    bool stopped_cleanly = false;
    {
        node_run run(fixture, "fast_range_after_switch");
        run.connect(light_peer.session);
        // The light branch first, then the heavy peer arrives before the walk
        // has asked the light peer again.
        auto const first = light_peer.next_locator(quick);
        REQUIRE(first);
        run.deliver(light_peer.session, light_peer.headers(light));
        REQUIRE(wait_until([&] {
            return fixture.organizer().header_tip_hash() == light.back().hash();
        }, quick));
        run.connect(heavy_peer.session);

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ( ! reached && std::chrono::steady_clock::now() < deadline) {
            serve(light_peer, light, run);
            serve(heavy_peer, heavy, run);
            auto const view = fixture.chain().chain_view();
            reached = view && view->connected_tip_height == checkpoint + heavy_length;
        }
        switched = log.count("Reorg complete") > 0;
        if ( ! reached) log.dump("fast_range_after_switch");
        stopped_cleanly = run.stop_with({light_peer.session, heavy_peer.session}, std::chrono::seconds(120));
    }
    CHECK(stopped_cleanly);
    // The scenario holds: the switch happened before the FAST range was opened.
    REQUIRE(switched);
    CHECK(log.first_index("Reorg complete") < log.first_index("Starting FAST block sync"));
    CHECK(reached);
    CHECK(fixture.organizer().header_tip_hash() == heavy.back().hash());
}

#if defined(KTH_WITH_EXPERIMENTAL_BLOCK_RELAY)
TEST_CASE("integrated: experimental relay negotiates and admits a block on its normal path",
          "[header_tip][integration][experimental_relay]") {
    bool corrupt = false;
    bool gaps = false;
    bool prepared = false;
    SECTION("bitmap selects an acknowledged transaction") {}
    SECTION("gaps select an acknowledged transaction") { gaps = true; }
    SECTION("a prepared template admits the block with just its header and coinbase") { prepared = true; }
    SECTION("an unknown prepared template falls back to BIP152") { prepared = true; corrupt = true; }
    SECTION("an unreconstructible announcement falls back to BIP152") { corrupt = true; }

    captured_log log;
    chain_fixture fixture{"experimental_relay"};
    REQUIRE(fixture.created());
    auto submissions = std::make_shared<blockchain::block_submission_channel>(4, 1);
    REQUIRE(fixture.start(submissions));
    auto const staged = stage(fixture, 100, 100);
    auto const blk = spending_block(fixture, staged, staged.trunk.back(), 101, true);
    auto const config = node_settings("experimental_relay_peer");
    wire_peer peer(config, 0, 0, true);
    node_run run(fixture, "experimental_relay", node_header_walk_timing, submissions.get());
    compact_receiver native(fixture, run.network);
    register_experimental_relay(run.network, fixture.chain());
    run.network.enable_experimental_block_relay(true);
    run.network.set_fee_filter_handler(
        [](network::peer_session&) -> ::asio::awaitable<std::optional<uint64_t>> {
            co_return uint64_t{1000};
        });
    run.start_connections();
    REQUIRE(kth::node::detail::p2p_node_test_seam::queue_peer(run.network, peer.session));
    constexpr auto version = domain::message::version::level::invalid_cb_no_ban;
    std::vector<std::string> handshake_commands;
    REQUIRE(handshake(peer, 0x116620, version, &handshake_commands));
    CHECK(std::ranges::count(handshake_commands, relay_command::command) == 2);
    auto const send = [&](auto const& packet) {
        auto const bytes = domain::message::serialize(version, packet, 0xdab5bffa);
        ::asio::write(peer.client, ::asio::buffer(bytes));
    };
    auto const empty_headers = domain::message::headers::create({});
    REQUIRE(empty_headers);
    send(*empty_headers);
    REQUIRE(wait_until([&] { return log.count("Fully synced at height 100") > 0; }, quick));
    send(relay_hello());

    constexpr uint64_t generation = 42;
    relay_command offer{data_chunk(1 + 8 + 4 + 4 + hash_size)};
    byte_writer writer(offer.payload);
    REQUIRE(writer.write_byte(1));
    REQUIRE(writer.write_little_endian(generation));
    REQUIRE(writer.write_little_endian(uint32_t{0}));
    REQUIRE(writer.write_little_endian(uint32_t{1}));
    REQUIRE(writer.write_bytes(blk.transactions()[1].hash()));
    send(offer);
    auto const ack = next_sent(peer, relay_command::command);
    REQUIRE(ack);
    REQUIRE(ack->payload.size() == 18);
    CHECK(ack->payload.front() == 2);
    CHECK(ack->payload.back() == 1);

    auto const& coinbase = blk.transactions().front();
    if (prepared) {
        send(template_relay_hello());
        constexpr uint64_t template_id = 60;
        relay_command prepare{data_chunk(1 + 8 + hash_size + 4 + 8 + 4 + 1)};
        byte_writer candidate(prepare.payload);
        REQUIRE(candidate.write_byte(4));
        REQUIRE(candidate.write_little_endian(template_id));
        REQUIRE(candidate.write_bytes(blk.header().previous_block_hash()));
        REQUIRE(candidate.write_little_endian(uint32_t{1}));
        REQUIRE(candidate.write_little_endian(generation));
        REQUIRE(candidate.write_little_endian(uint32_t{1}));
        REQUIRE(candidate.write_byte(1));
        send(prepare);
        auto const ready = next_sent(peer, relay_command::command);
        REQUIRE(ready);
        byte_reader note(ready->payload);
        CHECK(note.read_byte() == uint8_t{5});
        CHECK(note.read_little_endian<uint64_t>() == template_id);
        REQUIRE(note.remaining_size() == 0);

        relay_command solved{data_chunk(1 + 80 + 8 + coinbase.serialized_size(true))};
        byte_writer encoded(solved.payload);
        REQUIRE(encoded.write_byte(6));
        REQUIRE(blk.header().to_data(encoded, true));
        REQUIRE(encoded.write_little_endian(corrupt ? template_id + 1 : template_id));
        REQUIRE(coinbase.to_data(encoded, true));
        send(solved);
    } else {
        relay_command announce{data_chunk(1 + 80 + 4 + 8 + 4 + 4 + 2 + coinbase.serialized_size(true))};
        byte_writer encoded(announce.payload);
        REQUIRE(encoded.write_byte(3));
        REQUIRE(blk.header().to_data(encoded, true));
        REQUIRE(encoded.write_little_endian(uint32_t{2}));
        REQUIRE(encoded.write_little_endian(corrupt ? generation + 1 : generation));
        REQUIRE(encoded.write_little_endian(uint32_t{1}));
        REQUIRE(encoded.write_little_endian(uint32_t{1}));
        REQUIRE(encoded.write_byte(gaps ? 1 : 0));
        REQUIRE(encoded.write_byte(gaps ? 0 : 1));
        REQUIRE(coinbase.to_data(encoded, true));
        send(announce);
    }

    if (corrupt) {
        auto const request = next_sent(peer, domain::message::get_data::command);
        REQUIRE(request);
        byte_reader reader(request->payload);
        auto const requested = domain::message::get_data::from_data(reader, version);
        REQUIRE(requested);
        REQUIRE(requested->inventories().size() == 1);
        CHECK(requested->inventories().front().type() == domain::message::inventory_vector::type_id::compact_block);
        CHECK(requested->inventories().front().hash() == blk.hash());
        domain::message::prefilled_transaction::list prefilled;
        for (size_t i = 0; i < blk.transactions().size(); ++i) {
            auto tx = domain::message::prefilled_transaction::create(i, blk.transactions()[i]);
            REQUIRE(tx);
            prefilled.push_back(std::move(*tx));
        }
        send(domain::message::compact_block{blk.header(), 42, {}, std::move(prefilled)});
    }
    REQUIRE(wait_until([&] { return connected_at(fixture, blk, 101); }, quick));
    CHECK(run.stop_with({peer.session}, std::chrono::seconds(120)));
}

TEST_CASE("integrated: opted-in Knuth sends a native experimental tip to a supporting peer",
          "[header_tip][integration][experimental_relay]") {
    chain_fixture fixture{"experimental_relay_sender"};
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    constexpr uint32_t tx_count = 220;
    auto const staged = stage(fixture, 319, 319);
    domain::chain::transaction::list spends;
    spends.reserve(tx_count);
    for (size_t i = 0; i < tx_count; ++i) {
        auto const& coinbase = staged.trunk[i].transactions().front();
        spends.push_back(spend_p2pkh(coinbase, 0, coinbase.outputs().front().value() - 1000,
            fixture.chain().chain_settings().enabled_flags()));
    }
    std::ranges::sort(spends, [](auto const& left, auto const& right) {
        auto const lhs = left.hash();
        auto const rhs = right.hash();
        return std::lexicographical_compare(lhs.rbegin(), lhs.rend(), rhs.rbegin(), rhs.rend());
    });
    auto const& parent = staged.trunk.back();
    auto const blk = mine_block(parent.hash(), 320, parent.header().timestamp() + block_spacing,
        923, std::move(spends), 1000u * tx_count);
    REQUIRE(fixture.organizer().add_headers(headers_of({blk})).headers_added == 1u);
    persist_headers(fixture, {blk}, 320);
    connect_bodies(fixture, {blk}, 320);
    REQUIRE(connected_at(fixture, blk, 320));

    auto const config = node_settings("experimental_relay_sink");
    wire_peer peer(config, 0, 0, true);
    node_run run(fixture, "experimental_relay_sender");
    register_experimental_relay(run.network, fixture.chain());
    run.network.enable_experimental_block_relay();
    run.network.set_fee_filter_handler(
        [](network::peer_session&) -> ::asio::awaitable<std::optional<uint64_t>> {
            co_return uint64_t{1000};
        });
    run.network.set_tip_announcement_handler(
        [&fixture, &blk](network::peer_session& session, hash_digest const& hash, std::optional<hash_digest>& last) {
            return announce_tip(fixture.chain().headers(), session, hash, last,
                [&blk](hash_digest const&) -> ::asio::awaitable<domain::message::compact_block::const_ptr> {
                    co_return std::make_shared<domain::message::compact_block const>(
                        domain::message::compact_block::factory_from_block(blk));
                },
                [&fixture](network::peer_session& receiver, hash_digest const& tip) {
                    return announce_experimental_block(fixture.chain(), receiver, tip);
                });
        });
    run.start_connections();
    REQUIRE(kth::node::detail::p2p_node_test_seam::queue_peer(run.network, peer.session));
    constexpr auto version = domain::message::version::level::invalid_cb_no_ban;
    REQUIRE(handshake(peer, 0x116621, version));
    auto const send = [&](auto const& packet) {
        auto const bytes = domain::message::serialize(version, packet, 0xdab5bffa);
        ::asio::write(peer.client, ::asio::buffer(bytes));
    };
    send(domain::message::send_compact{true, 1});
    send(relay_hello());

    // The test supplies one candidate offer as a barrier behind its hello.
    relay_command peer_offer{data_chunk(1 + 8 + 4 + 4 + hash_size)};
    byte_writer first(peer_offer.payload);
    REQUIRE(first.write_byte(1));
    REQUIRE(first.write_little_endian(uint64_t{1}));
    REQUIRE(first.write_little_endian(uint32_t{0}));
    REQUIRE(first.write_little_endian(uint32_t{1}));
    REQUIRE(first.write_bytes(blk.transactions()[1].hash()));
    send(peer_offer);
    REQUIRE(next_sent(peer, relay_command::command));

    hash_list txids;
    for (auto const& tx : std::span{blk.transactions()}.subspan(1)) {
        txids.push_back(tx.hash());
    }
    // A dense bitmap also works when acknowledged slots are not in block order.
    std::ranges::reverse(std::span{txids}.first(txids.size() - 1));
    auto offered = ::asio::co_spawn(peer.session->get_executor(), [&]() -> ::asio::awaitable<bool> {
        co_return offer_relay_inventory(*peer.session, txids);
    }, ::asio::use_future);
    REQUIRE(offered.wait_for(quick) == std::future_status::ready);
    REQUIRE(offered.get());
    auto const inventory = next_sent(peer, relay_command::command);
    REQUIRE(inventory);
    byte_reader inventory_reader(inventory->payload);
    CHECK(inventory_reader.read_byte() == uint8_t{1});
    auto const generation = inventory_reader.read_little_endian<uint64_t>();
    REQUIRE(generation);
    CHECK(inventory_reader.read_little_endian<uint32_t>() == 0u);
    CHECK(inventory_reader.read_little_endian<uint32_t>() == tx_count);
    data_chunk accepted((tx_count + 7) / 8, 0xff);
    bool use_compact = false;
    SECTION("one unacknowledged transaction fits inline") {
        accepted.back() = 0x07;
    }
    SECTION("too many unacknowledged bytes fall back to BIP152") {
        std::ranges::fill(accepted, 0);
        accepted.front() = 1;
        use_compact = true;
    }
    relay_command ack{data_chunk(1 + 8 + 4 + 4 + accepted.size())};
    byte_writer verified(ack.payload);
    REQUIRE(verified.write_byte(2));
    REQUIRE(verified.write_little_endian(*generation));
    REQUIRE(verified.write_little_endian(uint32_t{0}));
    REQUIRE(verified.write_little_endian(tx_count));
    REQUIRE(verified.write_bytes(accepted));
    send(ack);

    // Advance the peer's incoming generation and wait for its acknowledgment.
    // The served queue processes the earlier ACK before it can reply to this.
    peer_offer.payload[1] = 2;
    send(peer_offer);
    REQUIRE(next_sent(peer, relay_command::command));

    peer.session->announce_tip(blk.hash());
    if (use_compact) {
        REQUIRE(next_sent(peer, domain::message::compact_block::command));
        CHECK(run.stop_with({peer.session}, std::chrono::seconds(120)));
        return;
    }
    auto const note = next_sent(peer, relay_command::command);
    REQUIRE(note);
    byte_reader reader(note->payload);
    CHECK(reader.read_byte() == uint8_t{3});
    auto const candidate = domain::chain::header::from_data(reader);
    REQUIRE(candidate);
    CHECK(domain::chain::hash(*candidate) == blk.hash());

    CHECK(reader.read_little_endian<uint32_t>() == tx_count + 1);
    CHECK(reader.read_little_endian<uint64_t>() == *generation);
    auto const slots = reader.read_little_endian<uint32_t>();
    REQUIRE(slots == tx_count - 1);
    CHECK(reader.read_little_endian<uint32_t>() == 2u);
    CHECK(reader.read_byte() == uint8_t{0});
    REQUIRE(reader.skip((*slots + 7) / 8));
    auto const coinbase = domain::chain::transaction::from_data(reader);
    auto const inline_tx = domain::chain::transaction::from_data(reader);
    REQUIRE(coinbase);
    REQUIRE(inline_tx);
    CHECK(coinbase->hash() == blk.transactions().front().hash());
    CHECK(inline_tx->hash() == blk.transactions().back().hash());
    CHECK(reader.remaining_size() == 0);

    CHECK(run.stop_with({peer.session}, std::chrono::seconds(120)));
}
#endif
