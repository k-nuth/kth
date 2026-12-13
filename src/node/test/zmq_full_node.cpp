// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The ZeroMQ publisher inside a real node: the node checks the settings before
// it opens the database, binds the addresses before the network starts, and
// publishes the tips its chain connects. The cases that start a node run in
// their own process, as the other executor cases do, since the node owns
// process-wide logging.

#include <test_helpers.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/connect.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>

#include <fmt/format.h>
#include <spdlog/sinks/callback_sink.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include "child_process_harness.hpp"
#include "zmq_test_client.hpp"
#include "../../blockchain/test/regtest_miner.hpp"

#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/formats/base_64.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>
#include <kth/infrastructure/utility/timer.hpp>
#include <kth/node/configuration.hpp>
#include <kth/node/executor/executor.hpp>
#include <kth/node/full_node.hpp>

using namespace kth;
using namespace kth::test;
using tcp = ::asio::ip::tcp;

namespace {

node::configuration make_config(std::filesystem::path const& base) {
    node::configuration cfg{domain::config::network::regtest};
    cfg.database.directory = base / "chain";
    cfg.database.db_max_size = 64ULL << 20;
    cfg.network.threads = 1;
    cfg.network.outbound_connections = 0;
    cfg.network.inbound_connections = 0;
    cfg.network.inbound_port = 0;
    cfg.network.debug_file = base / "debug.log";
    cfg.network.error_file = base / "error.log";
    cfg.rpc.enabled = false;
    return cfg;
}

void make_startable_database(node::configuration const& cfg) {
    node::executor initialiser(cfg, false);
    REQUIRE(initialiser.do_initchain("zmq full node"));
}

#if defined(KTH_WITH_RPC)
uint16_t free_port() {
    ::asio::io_context context;
    tcp::acceptor probe(context, {::asio::ip::make_address("127.0.0.1"), 0});
    auto const port = probe.local_endpoint().port();
    probe.close();
    return port;
}

// One JSON-RPC call over HTTP, answered on a connection the server closes.
std::string rpc_call(uint16_t port, std::string_view body) {
    ::asio::io_context io;
    tcp::socket socket(io);
    socket.connect({::asio::ip::make_address("127.0.0.1"), port});
    auto const request = fmt::format("POST / HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Authorization: Basic {}\r\nContent-Type: application/json\r\n"
        "Content-Length: {}\r\nConnection: close\r\n\r\n{}",
        encode_base64(test::zmq::text("node-user:node-secret")), body.size(), body);
    ::asio::write(socket, ::asio::buffer(request));
    std::string reply;
    std::error_code ec;
    ::asio::read(socket, ::asio::dynamic_buffer(reply), ec);
    REQUIRE(ec == ::asio::error::eof);
    auto const header_end = reply.find("\r\n\r\n");
    REQUIRE(header_end != std::string::npos);
    // The body, without the line end the server puts after it.
    auto answer = reply.substr(header_end + 4);
    while ( ! answer.empty() && (answer.back() == '\n' || answer.back() == '\r')) {
        answer.pop_back();
    }
    return answer;
}

data_chunk read_exactly(tcp::socket& socket, size_t size) {
    data_chunk bytes(size);
    ::asio::read(socket, ::asio::buffer(bytes));
    return bytes;
}
#endif

} // namespace

TEST_CASE("a node refuses a zmq address it cannot publish on before it opens the database", "[zmq full_node]") {
    auto const base = claimed_dir("kth_zmq_node_refused");
    auto cfg = make_config(base);
    cfg.network.threads = 0;
    cfg.zmq.pubhashblock = "ipc:///tmp/kth-zmq.sock";

    // The log tells the refusal from a start that got as far as the database.
    auto const sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(256);
    auto const previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("captured", sink));
    code result;
    {
        node::full_node node{cfg};
        ::asio::io_context io;
        auto started = ::asio::co_spawn(io, node.start(), ::asio::use_future);
        io.run();
        result = started.get();
    }
    spdlog::set_default_logger(previous);
    auto const lines = sink->last_formatted();
    auto const wrote = [&lines](std::string_view text) {
        return std::ranges::any_of(lines, [text](std::string const& line) {
            return line.find(text) != std::string::npos;
        });
    };
    CHECK(result == error::operation_failed);
    CHECK(wrote("zmq.pubhashblock: 'ipc:///tmp/kth-zmq.sock' is not a tcp:// address"));
    CHECK_FALSE(wrote("Failed to open database"));
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
}

TEST_CASE("executor child: a node that cannot bind its zmq address does not start", "[.executor-child]") {
    watchdog guard(full_start_limit, "zmq bind failure");
    auto const base = claimed_dir("kth_zmq_node_bind");
    // A port held by a listener of this process for the whole start.
    ::asio::io_context holder;
    tcp::acceptor held(holder, {::asio::ip::make_address("127.0.0.1"), 0});
    auto cfg = make_config(base);
    cfg.zmq.pubrawtx = fmt::format("tcp://127.0.0.1:{}", held.local_endpoint().port());
    make_startable_database(cfg);

    {
        node::executor host(cfg, false);
        // Asked for and impossible: a failed start, as in BCHN, not a node
        // that runs without the notifications it was configured to send.
        CHECK(host.start() == error::listen_failed);
        host.stop();
    }

    announce_completion();
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
}

TEST_CASE("a node that cannot bind its zmq address does not start", "[zmq full_node]") {
    require_clean_child(run_child("executor child: a node that cannot bind its zmq address does not start"));
}

#if defined(KTH_WITH_RPC)
TEST_CASE("executor child: a node publishes the tip it connects and lists its zmq addresses", "[.executor-child]") {
    namespace z = test::zmq;
    watchdog guard(full_start_limit, "zmq publishes a connected tip");
    auto const base = claimed_dir("kth_zmq_node_publishes");
    auto cfg = make_config(base);
    cfg.rpc.enabled = true;
    cfg.rpc.bind = "127.0.0.1";
    cfg.rpc.port = free_port();
    cfg.rpc.user = "node-user";
    cfg.rpc.password = "node-secret";
    auto const zmq_port = free_port();
    auto const address = fmt::format("tcp://127.0.0.1:{}", zmq_port);
    cfg.zmq.pubhashblock = address;
    make_startable_database(cfg);

    // A readiness event, not a delay: the JSON-RPC server says when it
    // listens, as in internal_shutdown_exit.cpp. The ZeroMQ addresses are
    // bound before start() returns.
    std::promise<void> listening;
    auto ready = listening.get_future();
    bool heard = false;
    auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
        [&](spdlog::details::log_msg const& message) {
            std::string_view text(message.payload.data(), message.payload.size());
            if ( ! heard && text.find("JSON-RPC server listening") != std::string_view::npos) {
                heard = true;
                listening.set_value();
            }
        });
    struct restore_logging {
        std::shared_ptr<spdlog::logger> previous = spdlog::default_logger();
        ~restore_logging() {
            spdlog::drop("zmq-node-control");
            spdlog::set_default_logger(std::move(previous));
        }
    } restore;

    {
        node::executor host(cfg, false);
        // The executor constructor installs its own logger; observe after that.
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("zmq-node-control", sink));
        REQUIRE(host.start() == error::success);
        REQUIRE(ready.wait_for(std::chrono::seconds(60)) == std::future_status::ready);

        // getzmqnotifications from the node's own JSON-RPC server.
        CHECK(rpc_call(cfg.rpc.port, R"({"method":"getzmqnotifications","id":1})")
            == fmt::format(R"({{"result":[{{"type":"pubhashblock","address":"{}","hwm":1000}}],)"
                R"("error":null,"id":1}})", address));

        // A subscriber to hashblock. The publisher reads what one connection
        // sends in order, so its PONG to the PING sent after the
        // subscription says the subscription is held.
        ::asio::io_context io;
        tcp::socket subscriber(io);
        subscriber.connect({::asio::ip::make_address("127.0.0.1"), zmq_port});
        ::asio::write(subscriber, ::asio::buffer(z::greeting()));
        REQUIRE(read_exactly(subscriber, 64)[0] == 0xff);
        ::asio::write(subscriber, ::asio::buffer(z::ready("SUB")));
        REQUIRE(read_exactly(subscriber, z::pub_ready().size()) == z::pub_ready());
        ::asio::write(subscriber, ::asio::buffer(z::join({z::subscription("hashblock"),
            z::command("PING", z::join({{0, 0}, z::text("held")}))})));
        auto const pong = z::command("PONG", z::text("held"));
        REQUIRE(read_exactly(subscriber, pong.size()) == pong);

        // The genesis block is years old, so the node is in initial block
        // download until a block of today connects; that one is published.
        auto const genesis = domain::chain::block::genesis_regtest();
        auto const block = test::mine_block(genesis.hash(), 1, uint32_t(zulu_time()), 1, {}, 0);
        auto const submitted = rpc_call(cfg.rpc.port, fmt::format(
            R"({{"method":"submitblock","params":["{}"],"id":2}})", encode_base16(to_data_chunk(block))));
        REQUIRE(submitted == R"({"result":null,"error":null,"id":2})");

        auto const hash = block.hash();
        auto const expected = z::join({{0x01, 9}, z::text("hashblock"),
            {0x01, 32}, data_chunk(hash.rbegin(), hash.rend()), {0x00, 4, 0, 0, 0, 0}});
        CHECK(read_exactly(subscriber, expected.size()) == expected);

        host.stop();
        CHECK(host.stopped());
    }

    announce_completion();
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
}

TEST_CASE("a node publishes the tip it connects and lists its zmq addresses", "[zmq full_node]") {
    require_clean_child(run_child("executor child: a node publishes the tip it connects and lists its zmq addresses"));
}
#endif
