// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include "child_process_harness.hpp"

#include <chrono>
#include <algorithm>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <asio/co_spawn.hpp>
#include <asio/as_tuple.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include <kth/domain/message/messages.hpp>
#include <kth/infrastructure/formats/base_64.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/infrastructure/utility/timer.hpp>
#include <kth/node/p2p_node.hpp>
#include <kth/node/parser.hpp>

using namespace kth;
using namespace kth::network;
using namespace kth::node;
using namespace kth::test;
using namespace std::chrono_literals;

namespace {

int process_id() {
#if defined(_WIN32)
    return ::_getpid();
#else
    return ::getpid();
#endif
}

// Writes a flat config file for the duration of a test.
struct config_file {
    explicit config_file(std::string const& tag, std::string const& text)
        : path_(std::filesystem::temp_directory_path() / ("kth_cfg_" + tag + "_" + std::to_string(process_id()) + ".cfg"))
    {
        std::ofstream(path_) << text << "\n";
    }
    ~config_file() { std::error_code ec; std::filesystem::remove(path_, ec); }
    std::filesystem::path const& path() const { return path_; }
private:
    std::filesystem::path path_;
};

template <typename T>
struct completion {
    T value{};
    bool done{false};
    std::exception_ptr exception;
};

template <typename Predicate>
bool pump_until(::asio::io_context& ctx, Predicate predicate, std::chrono::milliseconds timeout = 5s) {
    auto const deadline = std::chrono::steady_clock::now() + timeout;
    while ( ! predicate() && std::chrono::steady_clock::now() < deadline) {
        ctx.restart();
        ctx.run_for(2ms);
        std::this_thread::sleep_for(1ms);
    }
    return predicate();
}

// No listener, no seeds and no dials of its own: the only peers of the node are
// the ones the fake bridge carries.
network::settings i2p_settings() {
    network::settings settings(domain::config::network::regtest);
    settings.inbound_port = 0;
    settings.outbound_connections = 0;
    settings.host_pool_capacity = 100;
    settings.threads = 1;
    settings.channel_handshake_seconds = 10;
    settings.hosts_file.clear();
    settings.banlist_file.clear();
    settings.seeds.clear();
    return settings;
}

// A wake-up for the coroutines of the bridge, on its one thread: a waiter
// suspends until notify(). No time is involved.
struct fixture_event {
    explicit fixture_event(::asio::io_context& ctx) : timer(ctx) {
        timer.expires_at(::asio::steady_timer::time_point::max());
    }
    ::asio::awaitable<void> wait() {
        (void)co_await timer.async_wait(::asio::as_tuple(::asio::use_awaitable));
    }
    void notify() {
        timer.cancel();
        timer.expires_at(::asio::steady_timer::time_point::max());
    }
    ::asio::steady_timer timer;
};

struct node_sam_bridge {
    ::asio::io_context& ctx;
    ::asio::ip::tcp::acceptor listener;
    ::asio::steady_timer lifetime;
    fixture_event changed;
    std::vector<std::shared_ptr<::asio::ip::tcp::socket>> sockets;
    std::vector<std::exception_ptr> exceptions;
    bool available{false};
    bool stopped{false};
    bool serve_done{false};
    bool timeout_done{false};
    size_t active{0};
    size_t unavailable{0};
    size_t controls{0};
    size_t outbound_attempts{0};
    size_t inbound_attempts{0};
    bool banned_refused{false};
    bool duplicate_refused{false};
    bool outbound_advertised{false};
    bool inbound_advertised{false};
    bool send_duplicate{false};
    data_chunk destination = data_chunk(391, 0);
    std::string public_key;
    std::string private_key;
    uint32_t const protocol = domain::message::version::level::maximum;
    uint32_t const magic;

    explicit node_sam_bridge(::asio::io_context& context, uint32_t magic_)
        : ctx(context)
        , listener(ctx, {::asio::ip::address_v4::loopback(), 0})
        , lifetime(ctx)
        , changed(ctx)
        , magic(magic_)
    {
        destination[384] = 5;
        destination[386] = 4;
        destination[388] = 7;
        public_key = base64(destination);
        auto secret = destination;
        secret.insert(secret.end(), 288, 0x4a);
        private_key = base64(secret);
        ::asio::co_spawn(ctx, serve(), [this](std::exception_ptr e) {
            if (e) exceptions.push_back(e);
            serve_done = true;
        });
        // Closing the sockets bounds every bridge read, including a missing BCH
        // response. The child watchdog also covers the eventual join of the node.
        lifetime.expires_after(30s);
        ::asio::co_spawn(ctx, [this]() -> ::asio::awaitable<void> {
            auto [ec] = co_await lifetime.async_wait(::asio::as_tuple(::asio::use_awaitable));
            if ( ! ec) close();
        }, [this](std::exception_ptr e) {
            if (e) exceptions.push_back(e);
            timeout_done = true;
        });
    }

    static std::string base64(data_chunk const& bytes) {
        auto text = encode_base64(bytes);
        for (auto& c : text) {
            if (c == '+') c = '-';
            else if (c == '/') c = '~';
        }
        return text;
    }

    data_chunk peer_destination(uint8_t identity) const {
        auto bytes = destination;
        bytes[0] = identity;
        return bytes;
    }

    infrastructure::config::authority address(uint8_t identity) const {
        return infrastructure::message::network_address(0, 0,
            infrastructure::message::address_network::i2p, sha256_hash(peer_destination(identity)), 0);
    }

    std::string bridge() const {
        return "127.0.0.1:" + std::to_string(listener.local_endpoint().port());
    }

    ::asio::awaitable<std::string> line(::asio::ip::tcp::socket& socket) {
        std::string text;
        while (text.size() < 65536) {
            char c;
            co_await ::asio::async_read(socket, ::asio::buffer(&c, 1), ::asio::use_awaitable);
            if (c == '\n') co_return text;
            text.push_back(c);
        }
        throw std::runtime_error("Oversized SAM command");
    }

    ::asio::awaitable<void> text(::asio::ip::tcp::socket& socket, std::string message) {
        co_await ::asio::async_write(socket, ::asio::buffer(message), ::asio::use_awaitable);
    }

    template <typename Message>
    ::asio::awaitable<void> send(::asio::ip::tcp::socket& socket, Message message) {
        auto const bytes = domain::message::serialize(protocol, message, magic);
        co_await ::asio::async_write(socket, ::asio::buffer(bytes), ::asio::use_awaitable);
    }

    // A BCH peer at the other end of a stream: it completes the handshake,
    // asks for addrv2, and records the I2P address the node gives as its own.
    ::asio::awaitable<void> bch_peer(::asio::ip::tcp::socket& socket, bool inbound) {
        domain::message::version version;
        version.set_value(protocol);
        version.set_services(domain::message::version::service::node_network);
        version.set_timestamp(uint64_t(zulu_time()));
        version.set_nonce(inbound ? 123 : 456);
        version.set_user_agent(std::string("/I2P-test:1/"));
        version.set_relay(true);
        co_await send(socket, version);
        co_await send(socket, domain::message::send_addrv2{});
        co_await send(socket, domain::message::verack{});
        for (;;) {
            data_chunk header(domain::message::heading::satoshi_fixed_size());
            co_await ::asio::async_read(socket, ::asio::buffer(header), ::asio::use_awaitable);
            byte_reader header_reader(header);
            auto const heading = domain::message::heading::from_data(header_reader, protocol);
            if ( ! heading || heading->magic() != magic || heading->payload_size() > 65536) {
                throw std::runtime_error("Invalid BCH heading over SAM stream");
            }
            data_chunk payload(heading->payload_size());
            if ( ! payload.empty()) co_await ::asio::async_read(socket, ::asio::buffer(payload), ::asio::use_awaitable);
            if (heading->command() == domain::message::addrv2::command) {
                byte_reader reader(payload);
                auto const addresses = domain::message::addrv2::from_data(reader, protocol);
                if ( ! addresses) throw std::runtime_error("Invalid I2P self advertisement");
                for (auto const& entry : addresses->addresses()) {
                    auto const converted = entry.to_network_address();
                    if (converted && infrastructure::config::authority(*converted) == address(0)) {
                        if (inbound) inbound_advertised = true;
                        else outbound_advertised = true;
                    }
                }
            }
        }
    }

    ::asio::awaitable<void> connection(std::shared_ptr<::asio::ip::tcp::socket> socket) {
        try {
            if (co_await line(*socket) != "HELLO VERSION MIN=3.1 MAX=3.1") throw std::runtime_error("Missing SAM hello");
            if ( ! available) {
                ++unavailable;
                changed.notify();
                co_await text(*socket, "HELLO REPLY RESULT=I2P_ERROR\n");
                std::error_code ignored;
                socket->shutdown(::asio::ip::tcp::socket::shutdown_send, ignored);
                co_return;
            }
            co_await text(*socket, "HELLO REPLY RESULT=OK VERSION=3.1\n");
            auto command = co_await line(*socket);
            if (command == "DEST GENERATE SIGNATURE_TYPE=7") {
                co_await text(*socket, "DEST REPLY PUB=" + public_key + " PRIV=" + private_key + "\n");
                command = co_await line(*socket);
            }
            if (command.starts_with("SESSION CREATE STYLE=STREAM ID=")) {
                ++controls;
                changed.notify();
                co_await text(*socket, "SESSION STATUS RESULT=OK DESTINATION=" + private_key + "\n");
                char c;
                co_await socket->async_read_some(::asio::buffer(&c, 1), ::asio::use_awaitable);
            } else if (command == "NAMING LOOKUP NAME=" + address(1).to_hostname()) {
                co_await text(*socket, "NAMING REPLY RESULT=OK NAME=" + address(1).to_hostname() +
                    " VALUE=" + base64(peer_destination(1)) + "\n");
                command = co_await line(*socket);
                if ( ! command.starts_with("STREAM CONNECT ID=")) throw std::runtime_error("Missing SAM connect");
                if (++outbound_attempts == 1) {
                    // The session is gone: the node makes a new one.
                    co_await text(*socket, "STREAM STATUS RESULT=INVALID_ID\n");
                    std::error_code ignored;
                    socket->shutdown(::asio::ip::tcp::socket::shutdown_send, ignored);
                } else {
                    co_await text(*socket, "STREAM STATUS RESULT=OK\n");
                    co_await bch_peer(*socket, false);
                }
            } else if (command.starts_with("STREAM ACCEPT ID=")) {
                // The accept of the first session waits for no caller: the node
                // makes a new session (the INVALID_ID above), and opens its
                // accept again under it. A lost session must not count as a ban.
                auto const generation = controls;
                co_await text(*socket, "STREAM STATUS RESULT=OK\n");
                if (generation < 2) {
                    char c;
                    (void)co_await socket->async_read_some(::asio::buffer(&c, 1), ::asio::as_tuple(::asio::use_awaitable));
                    co_return;
                }
                auto const index = ++inbound_attempts;
                while (index >= 3 && ( ! send_duplicate || index > 3) && ! stopped) {
                    co_await changed.wait();
                }
                if (stopped) co_return;
                co_await text(*socket, base64(peer_destination(index == 1 ? 2 : 3)) + "\n");
                if (index == 2) {
                    co_await bch_peer(*socket, true);
                } else {
                    char c;
                    auto [ec, count] = co_await socket->async_read_some(::asio::buffer(&c, 1), ::asio::as_tuple(::asio::use_awaitable));
                    if (ec && count == 0) {
                        if (index == 1) banned_refused = true;
                        if (index == 3) duplicate_refused = true;
                    }
                }
            } else throw std::runtime_error("Unexpected SAM command");
        } catch (std::system_error const&) {
            // Session recovery and fixture shutdown close pending streams.
        }
    }

    ::asio::awaitable<void> serve() {
        while ( ! stopped) {
            auto socket = std::make_shared<::asio::ip::tcp::socket>(ctx);
            auto [ec] = co_await listener.async_accept(*socket, ::asio::as_tuple(::asio::use_awaitable));
            if (ec) co_return;
            sockets.push_back(socket);
            ++active;
            ::asio::co_spawn(ctx, connection(socket), [this](std::exception_ptr e) {
                if (e) exceptions.push_back(e);
                --active;
            });
        }
    }

    void release_duplicate() {
        send_duplicate = true;
        changed.notify();
    }

    void close() {
        stopped = true;
        changed.notify();
        std::error_code ignored;
        listener.close(ignored);
        lifetime.cancel();
        for (auto const& socket : sockets) socket->close(ignored);
    }

    void finish() {
        close();
        REQUIRE(pump_until(ctx, [&] { return serve_done && timeout_done && active == 0; }));
    }

    ~node_sam_bridge() {
        close();
        pump_until(ctx, [&] { return serve_done && timeout_done && active == 0; });
    }
};

struct node_run_driver {
    struct run_state {
        code start_result{error::unknown};
        code run_result{error::unknown};
        bool started{false};
        bool done{false};
        std::exception_ptr exception;
    };
    p2p_node& node;
    ::asio::io_context& ctx;
    node_sam_bridge& bridge;
    std::shared_ptr<run_state> state = std::make_shared<run_state>();

    node_run_driver(p2p_node& target, ::asio::io_context& context, node_sam_bridge& router)
        : node(target), ctx(context), bridge(router)
    {
        ::asio::co_spawn(ctx, [&target, result = state]() -> ::asio::awaitable<void> {
            result->start_result = co_await target.start();
            result->started = true;
            if (result->start_result == error::success) result->run_result = co_await target.run();
        }, [result = state](std::exception_ptr e) { result->exception = e; result->done = true; });
    }

    void finish() {
        node.stop();
        bridge.close();
        REQUIRE(pump_until(ctx, [&] { return state->done; }));
        REQUIRE( ! state->exception);
        REQUIRE(state->run_result == error::success);
        bridge.finish();
        node.join();
    }

    ~node_run_driver() {
        node.stop();
        bridge.close();
        pump_until(ctx, [&] { return state->done; });
        node.join();
    }
};

} // namespace

TEST_CASE("i2p child: SAM recovery reaches manual and inbound peers and the node gives its I2P address", "[.i2p-child]") {
    watchdog guard(60s, "I2P node integration");
    auto const directory = claimed_dir("kth_i2p_node");
    {
        ::asio::io_context ctx;
        auto settings = i2p_settings();
        settings.peers_file = directory / "peers.dat";
        settings.i2p_private_key_file = directory / "i2p_private_key";
        node_sam_bridge bridge(ctx, settings.identifier);
        settings.i2psam = bridge.bridge();
        settings.peers.emplace_back(bridge.address(1));
        p2p_node node(settings);
        auto banned = std::make_shared<peer_session>(::asio::ip::tcp::socket(ctx), settings, true,
            infrastructure::config::endpoint(bridge.address(2)));
        node.ban_peer(banned, 60s);
        node_run_driver driver(node, ctx, bridge);

        // The router is not there yet: the node starts, and makes its session
        // once it is.
        REQUIRE(pump_until(ctx, [&] { return driver.state->started && bridge.unavailable != 0; }));
        CHECK(driver.state->start_result == error::success);
        CHECK( ! node.stopped());
        CHECK(node.connection_count() == 0);
        CHECK(bridge.controls == 0);

        bridge.available = true;
        REQUIRE(pump_until(ctx, [&] {
            return bridge.outbound_advertised && bridge.inbound_advertised && node.connection_count() == 2;
        }, 15s));
        CHECK(bridge.controls >= 2);
        CHECK(bridge.outbound_attempts >= 2);
        CHECK(bridge.banned_refused);
        CHECK(node.is_banned(bridge.address(2)));
        REQUIRE(node.peer_db().get(bridge.address(3)));
        CHECK(node.peer_db().get(bridge.address(3))->connection_successes >= 1);
        CHECK(std::filesystem::exists(settings.i2p_private_key_file));

        auto peers = std::make_shared<completion<std::vector<peer_session::ptr>>>();
        ::asio::co_spawn(ctx, [&node, peers]() -> ::asio::awaitable<void> {
            peers->value = co_await node.peers().all();
        }, [peers](std::exception_ptr e) { peers->exception = e; peers->done = true; });
        REQUIRE(pump_until(ctx, [&] { return peers->done; }));
        REQUIRE( ! peers->exception);
        REQUIRE(peers->value.size() == 2);
        CHECK(std::any_of(peers->value.begin(), peers->value.end(), [&](auto const& peer) {
            return peer->is_inbound() && peer->authority() == bridge.address(3);
        }));
        CHECK(std::any_of(peers->value.begin(), peers->value.end(), [&](auto const& peer) {
            return peer->is_outbound() && peer->authority() == bridge.address(1);
        }));

        bridge.release_duplicate();
        REQUIRE(pump_until(ctx, [&] { return bridge.duplicate_refused; }));
        CHECK(node.connection_count() == 2);
        driver.finish();
        CHECK(bridge.exceptions.empty());
    }
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    announce_completion();
}

TEST_CASE("SAM recovery connects manual and inbound peers, and the node gives them its I2P address", "[p2p_node][i2p]") {
    require_clean_child(run_child("i2p child: SAM recovery reaches manual and inbound peers and the node gives its I2P address"));
}

TEST_CASE("a node refuses to start with a bridge that is not a numeric IP and port", "[p2p_node][i2p]") {
    // The parser refuses it too; settings built without it get here.
    auto settings = i2p_settings();
    settings.peers_file.clear();
    settings.i2psam = "sam.invalid:7656";
    p2p_node node(settings);
    ::asio::io_context ctx;
    auto state = std::make_shared<completion<code>>();
    ::asio::co_spawn(ctx, [&node, state]() -> ::asio::awaitable<void> {
        state->value = co_await node.start();
    }, [state](std::exception_ptr e) { state->exception = e; state->done = true; });
    REQUIRE(pump_until(ctx, [&] { return state->done; }));
    REQUIRE( ! state->exception);
    CHECK(state->value == error::operation_failed);
}

TEST_CASE("I2P settings retain defaults and command line values", "[configuration tests][parser][i2p]") {
    node::parser defaults(domain::config::network::regtest);
    CHECK(defaults.configured.network.i2psam.empty());
    CHECK(defaults.configured.network.i2p_accept_incoming);
    CHECK(defaults.configured.network.i2p_private_key_file.empty());
    node::parser parser(domain::config::network::mainnet);
    auto const peer = std::string(52, 'a') + ".b32.i2p:0";
    char const* argv[]{"kth", "--network", "regtest", "--net.i2psam", "[::1]:7656",
        "--net.i2p_accept_incoming", "false", "--net.i2p_private_key_file", "private/i2p_key",
        "--net.peer", peer.c_str()};
    std::ostringstream error;
    REQUIRE(parser.parse(11, argv, error));
    CHECK(parser.configured.network.i2psam == "[::1]:7656");
    CHECK_FALSE(parser.configured.network.i2p_accept_incoming);
    CHECK(parser.configured.network.i2p_private_key_file == path("private/i2p_key"));
    REQUIRE(parser.configured.network.peers.size() == 1);
    CHECK(parser.configured.network.peers.front().port() == 0);
}

TEST_CASE("I2P settings take a bridge with uppercase hexadecimal IPv6", "[configuration tests][parser][i2p]") {
    // Hexadecimal digits of an IPv6 address are taken in either case.
    for (auto const& bridge : {std::string("[::FFFF:127.0.0.1]:7656"), std::string("[::ffff:127.0.0.1]:7656"),
            std::string("[2001:DB8::1]:7656")}) {
        CAPTURE(bridge);
        node::parser parser(domain::config::network::regtest);
        char const* argv[]{"kth", "--net.i2psam", bridge.c_str()};
        std::ostringstream error;
        CHECK(parser.parse(3, argv, error));
    }
}

TEST_CASE("I2P settings load config keys and reject invalid values", "[configuration tests][parser][i2p]") {
    config_file file("i2p", "net.i2psam=127.0.0.1:7656\nnet.i2p_accept_incoming=false\nnet.i2p_private_key_file=private/i2p_key");
    node::parser parser(domain::config::network::regtest);
    std::ostringstream error;
    REQUIRE(parser.parse_from_file(file.path(), error));
    CHECK(parser.configured.network.i2psam == "127.0.0.1:7656");
    CHECK_FALSE(parser.configured.network.i2p_accept_incoming);
    CHECK(parser.configured.network.i2p_private_key_file == path("private/i2p_key"));
    node::parser invalid(domain::config::network::regtest);
    char const* argv[]{"kth", "--net.i2p_accept_incoming", "sometimes"};
    CHECK_FALSE(invalid.parse(3, argv, error));
    node::parser bad_peer(domain::config::network::regtest);
    char const* bad[]{"kth", "--net.peer", "bad.b32.i2p"};
    CHECK_FALSE(bad_peer.parse(3, bad, error));
    for (auto const& bridge : {std::string("sam.invalid:7656"), std::string("127.0.0.1:0"),
        std::string(52, 'a') + ".b32.i2p:7656", std::string("[::GGGG]:7656")}) {
        node::parser bad_sam(domain::config::network::regtest);
        char const* values[]{"kth", "--net.i2psam", bridge.c_str()};
        CHECK_FALSE(bad_sam.parse(3, values, error));
    }
    config_file bad_file("bad_i2p", "net.i2psam=bridge.invalid:7656");
    node::parser bad_config(domain::config::network::regtest);
    CHECK_FALSE(bad_config.parse_from_file(bad_file.path(), error));
    node::parser off(domain::config::network::regtest);
    char const* empty[]{"kth", "--net.i2psam", ""};
    REQUIRE(off.parse(3, empty, error));
    CHECK(off.configured.network.i2psam.empty());
}
