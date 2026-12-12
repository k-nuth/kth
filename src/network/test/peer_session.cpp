// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <chrono>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include <test_helpers.hpp>
#include <array>

#include <kth/network.hpp>

#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/detached.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>

using namespace kth;
using namespace kth::network;
using namespace std::chrono_literals;

// =============================================================================
// Test helpers
// =============================================================================

// Create a connected socket pair for testing (client, server)
// Uses a background thread to handle the accept
std::pair<::asio::ip::tcp::socket, ::asio::ip::tcp::socket>
make_connected_sockets(::asio::io_context& ctx) {
    ::asio::ip::tcp::acceptor acceptor(ctx, {::asio::ip::tcp::v4(), 0});
    auto port = acceptor.local_endpoint().port();

    ::asio::ip::tcp::socket client(ctx);
    ::asio::ip::tcp::socket server(ctx);

    // Run accept in a thread
    std::thread accept_thread([&]() {
        server = acceptor.accept();
    });

    // Connect from main thread
    client.connect({::asio::ip::address_v4::loopback(), port});

    accept_thread.join();

    return {std::move(client), std::move(server)};
}

// Helper to run context with timeout and stop condition
template<typename Predicate>
void run_until(::asio::io_context& ctx, Predicate pred, std::chrono::milliseconds timeout = 1000ms) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline) {
        ctx.run_for(10ms);
    }
}

// Create default settings for testing
network::settings make_test_settings() {
    network::settings settings;
    settings.identifier = 0xe8f3e1e3;  // BCH testnet magic
    settings.protocol_maximum = 70015;
    settings.validate_checksum = true;
    settings.channel_inactivity_minutes = 1;
    settings.channel_expiration_minutes = 5;
    settings.inbound_port = 18333;
    return settings;
}

// Build a valid Bitcoin protocol message
data_chunk build_message(std::string const& command, data_chunk const& payload, uint32_t magic) {
    data_chunk message;
    message.reserve(24 + payload.size());

    // Magic (4 bytes, little-endian)
    auto const magic_le = to_little_endian(magic);
    message.insert(message.end(), magic_le.begin(), magic_le.end());

    // Command (12 bytes, null-padded)
    std::array<uint8_t, 12> cmd{};
    std::copy_n(command.begin(), std::min(command.size(), size_t{12}), cmd.begin());
    message.insert(message.end(), cmd.begin(), cmd.end());

    // Payload size (4 bytes, little-endian)
    auto const size_le = to_little_endian(uint32_t(payload.size()));
    message.insert(message.end(), size_le.begin(), size_le.end());

    // Checksum (4 bytes) - first 4 bytes of double SHA256
    auto const hash = bitcoin_hash(payload);
    message.insert(message.end(), hash.begin(), hash.begin() + 4);

    // Payload
    message.insert(message.end(), payload.begin(), payload.end());

    return message;
}

// =============================================================================
// Construction and Properties Tests
// =============================================================================

TEST_CASE("peer_session construction", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    REQUIRE(!session->stopped());
    REQUIRE(session->negotiated_version() == settings.protocol_maximum);
}

TEST_CASE("peer_session authority is populated", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    auto const& auth = session->authority();
    REQUIRE(auth.port() != 0);
}

TEST_CASE("peer_session negotiated version get set", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    REQUIRE(session->negotiated_version() == 70015);

    session->set_negotiated_version(70001);
    REQUIRE(session->negotiated_version() == 70001);

    session->set_negotiated_version(31402);
    REQUIRE(session->negotiated_version() == 31402);
}

TEST_CASE("peer_session ping tracker reserves zero for no ping in flight", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    // Nothing sent yet, so any pong is unsolicited.
    REQUIRE( ! session->record_pong_received(0));
    REQUIRE( ! session->record_pong_received(42u));

    // A real nonce round-trips, and only the matching one does.
    session->record_ping_sent(42u);
    REQUIRE( ! session->record_pong_received(43u));
    REQUIRE(session->record_pong_received(42u));

    // ...and is consumed: the echo only counts once.
    REQUIRE( ! session->record_pong_received(42u));

    // This is why p2p_node::generate_ping_nonce never hands out zero: recording
    // a zero ping is indistinguishable from having sent nothing, so the peer's
    // own echo comes back looking unsolicited and the latency sample is lost.
    session->record_ping_sent(0);
    REQUIRE( ! session->record_pong_received(0));
}

TEST_CASE("peer_session nonce get set", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    REQUIRE(session->nonce() == 0);

    session->set_nonce(0x123456789ABCDEF0);
    REQUIRE(session->nonce() == 0x123456789ABCDEF0);

    session->set_nonce(42);
    REQUIRE(session->nonce() == 42);
}

TEST_CASE("peer_session notify get set", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    REQUIRE(session->notify() == true);

    session->set_notify(false);
    REQUIRE(session->notify() == false);

    session->set_notify(true);
    REQUIRE(session->notify() == true);
}

TEST_CASE("peer_session peer version get set", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    REQUIRE(session->peer_version() == nullptr);

    auto version = std::make_shared<domain::message::version>();
    version->set_value(70015);
    version->set_services(1);
    version->set_user_agent("/Knuth:0.1.0/");

    session->set_peer_version(version);

    auto retrieved = session->peer_version();
    REQUIRE(retrieved != nullptr);
    REQUIRE(retrieved->value() == 70015);
    REQUIRE(retrieved->user_agent() == "/Knuth:0.1.0/");
}

// =============================================================================
// Lifecycle Tests
// =============================================================================

TEST_CASE("peer_session stop", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    REQUIRE(!session->stopped());
    session->stop();
    REQUIRE(session->stopped());
}

TEST_CASE("peer_session stop is idempotent", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    session->stop();
    REQUIRE(session->stopped());

    // Multiple stops should not crash
    session->stop();
    session->stop(error::channel_timeout);
    REQUIRE(session->stopped());
}

TEST_CASE("peer_session stop with error code", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    session->stop(error::channel_timeout);
    REQUIRE(session->stopped());
}

TEST_CASE("peer_session run returns when stopped", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);
    std::atomic<bool> run_completed{false};

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // Run a bit
    ctx.run_for(20ms);
    REQUIRE(!run_completed);

    // Stop and let it complete
    session->stop();
    run_until(ctx, [&]{ return run_completed.load(); });

    REQUIRE(run_completed);
}

// =============================================================================
// Message Send Tests
// =============================================================================

TEST_CASE("peer_session send raw data", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    // Prepare to receive on client
    std::array<uint8_t, 1024> recv_buffer;
    std::atomic<size_t> bytes_received{0};

    client.async_read_some(::asio::buffer(recv_buffer),
        [&](auto ec, size_t n) {
            if (!ec) bytes_received = n;
        });

    // Start session and send data
    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    data_chunk pong_payload;
    auto pong_msg = build_message("pong", pong_payload, settings.identifier);

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        co_await session->send_raw(pong_msg);
    }, ::asio::detached);

    run_until(ctx, [&]{ return bytes_received.load() > 0; });

    session->stop();
    kth::test::drain_context(ctx);

    REQUIRE(bytes_received == pong_msg.size());
}

TEST_CASE("peer_session send typed message ping", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    // Prepare to receive on client
    std::array<uint8_t, 1024> recv_buffer;
    std::atomic<size_t> bytes_received{0};

    client.async_read_some(::asio::buffer(recv_buffer),
        [&](auto ec, size_t n) {
            if (!ec) bytes_received = n;
        });

    // Start session
    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    // Send typed ping message
    domain::message::ping ping_msg(12345);

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        co_await session->send(ping_msg);
    }, ::asio::detached);

    run_until(ctx, [&]{ return bytes_received.load() > 0; });

    session->stop();
    kth::test::drain_context(ctx);

    // Should have received header (24 bytes) + payload (8 bytes for nonce)
    REQUIRE(bytes_received == 32);
}

TEST_CASE("peer_session send returns error when stopped", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);
    session->stop();

    std::atomic<bool> done{false};
    code send_result = error::success;

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        send_result = co_await session->send(domain::message::ping(0));
        done = true;
    }, ::asio::detached);

    run_until(ctx, [&]{ return done.load(); });

    REQUIRE(send_result == error::channel_stopped);
}

// =============================================================================
// Message Receive Tests
// =============================================================================

TEST_CASE("peer_session receive message", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> message_received{false};
    std::string received_command;

    // Start the session and receiver
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};

        if (!ec) {
            message_received = true;
            received_command = msg.heading.command();
        }
    }, ::asio::detached);

    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    // Give session time to start
    ctx.run_for(10ms);

    // Send a ping message from client
    data_chunk ping_payload;
    auto ping_msg = build_message("ping", ping_payload, settings.identifier);

    std::error_code write_ec;
    ::asio::write(client, ::asio::buffer(ping_msg), write_ec);
    REQUIRE(!write_ec);

    run_until(ctx, [&]{ return message_received.load(); });

    session->stop();
    kth::test::drain_context(ctx);

    REQUIRE(message_received);
    REQUIRE(received_command == "ping");
}

TEST_CASE("peer_session receive multiple messages", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<int> messages_received{0};

    // Start receiver
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!session->stopped() && messages_received < 5) {
            auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};
            if (!ec) {
                ++messages_received;
            } else {
                break;
            }
        }
    }, ::asio::detached);

    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    // Give session time to start
    ctx.run_for(10ms);

    // Send multiple messages
    for (int i = 0; i < 5; ++i) {
        auto msg = build_message("ping", {}, settings.identifier);
        std::error_code write_ec;
        ::asio::write(client, ::asio::buffer(msg), write_ec);
        REQUIRE(!write_ec);
    }

    run_until(ctx, [&]{ return messages_received.load() >= 5; });

    session->stop();
    kth::test::drain_context(ctx);

    REQUIRE(messages_received == 5);
}

TEST_CASE("peer_session receive message with payload", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> message_received{false};
    data_chunk received_payload;

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};
        if (!ec) {
            message_received = true;
            received_payload = std::move(msg.payload);
        }
    }, ::asio::detached);

    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    ctx.run_for(10ms);

    // Send ping with nonce payload (8 bytes)
    data_chunk ping_payload = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    auto msg = build_message("ping", ping_payload, settings.identifier);

    std::error_code write_ec;
    ::asio::write(client, ::asio::buffer(msg), write_ec);
    REQUIRE(!write_ec);

    run_until(ctx, [&]{ return message_received.load(); });

    session->stop();
    kth::test::drain_context(ctx);

    REQUIRE(message_received);
    REQUIRE(received_payload.size() == 8);
    REQUIRE(received_payload == ping_payload);
}

// =============================================================================
// Protocol Validation Tests
// =============================================================================

TEST_CASE("peer_session invalid magic rejected", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    ctx.run_for(10ms);

    // Send message with wrong magic
    uint32_t wrong_magic = 0xdeadbeef;
    data_chunk bad_msg = build_message("ping", {}, wrong_magic);

    std::error_code write_ec;
    ::asio::write(client, ::asio::buffer(bad_msg), write_ec);
    REQUIRE(!write_ec);

    run_until(ctx, [&]{ return session->stopped(); });

    REQUIRE(session->stopped());
}

TEST_CASE("peer_session invalid checksum rejected", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    ctx.run_for(10ms);

    // Build message then corrupt checksum
    auto msg = build_message("ping", {}, settings.identifier);
    msg[20] ^= 0xFF;

    std::error_code write_ec;
    ::asio::write(client, ::asio::buffer(msg), write_ec);
    REQUIRE(!write_ec);

    run_until(ctx, [&]{ return session->stopped(); });

    REQUIRE(session->stopped());
}

TEST_CASE("peer_session oversized payload rejected", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    ctx.run_for(10ms);

    // Build header claiming huge payload
    data_chunk bad_header;

    auto magic_le = to_little_endian(settings.identifier);
    bad_header.insert(bad_header.end(), magic_le.begin(), magic_le.end());

    std::array<uint8_t, 12> cmd{};
    std::copy_n("ping", 4, cmd.begin());
    bad_header.insert(bad_header.end(), cmd.begin(), cmd.end());

    // 100 MB - way too big
    auto size_le = to_little_endian(uint32_t{100 * 1024 * 1024});
    bad_header.insert(bad_header.end(), size_le.begin(), size_le.end());

    bad_header.insert(bad_header.end(), {0, 0, 0, 0});

    std::error_code write_ec;
    ::asio::write(client, ::asio::buffer(bad_header), write_ec);
    REQUIRE(!write_ec);

    run_until(ctx, [&]{ return session->stopped(); });

    REQUIRE(session->stopped());
}

// =============================================================================
// Connection Close Tests
// =============================================================================

TEST_CASE("peer_session connection closed by peer", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_completed{false};

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    ctx.run_for(50ms);

    // Close client connection
    client.close();

    run_until(ctx, [&]{ return session->stopped(); });

    REQUIRE(session->stopped());
}

TEST_CASE("peer_session graceful shutdown", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);
    std::atomic<bool> run_completed{false};

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    ctx.run_for(50ms);

    session->stop(error::service_stopped);

    run_until(ctx, [&]{ return run_completed.load(); });

    REQUIRE(session->stopped());
    REQUIRE(run_completed);
}

// =============================================================================
// Concurrent Access Tests (thread safety)
// =============================================================================

TEST_CASE("peer_session concurrent property access", "[peer_session][concurrent]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    // Multiple threads accessing properties concurrently
    std::vector<std::thread> threads;

    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&, i]() {
            for (int j = 0; j < 100; ++j) {
                session->set_negotiated_version(70000 + i);
                [[maybe_unused]] auto v = session->negotiated_version();

                session->set_nonce(i * 1000 + j);
                [[maybe_unused]] auto n = session->nonce();

                session->set_notify(j % 2 == 0);
                [[maybe_unused]] auto notify = session->notify();
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    // No crashes = success
    REQUIRE(true);
}

// =============================================================================
// Timer Tests
// =============================================================================

TEST_CASE("peer_session inactivity timeout", "[peer_session][timer]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    // Very short inactivity timeout for testing (0 minutes = immediate)
    settings.channel_inactivity_minutes = 0;

    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_completed{false};

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // With 0 minutes timeout, session should stop due to inactivity
    run_until(ctx, [&]{ return session->stopped(); }, 2000ms);

    REQUIRE(session->stopped());
}

// =============================================================================
// Bidirectional Communication Tests
// =============================================================================

TEST_CASE("peer_session bidirectional communication", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<int> messages_received{0};
    std::atomic<int> messages_sent{0};

    // Receiver coroutine - receives pings and sends pongs back
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!session->stopped() && messages_received < 3) {
            auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};
            if (!ec) {
                ++messages_received;
                // Echo back a pong for each ping
                co_await session->send(domain::message::pong(0));
                ++messages_sent;
            } else {
                break;
            }
        }
    }, ::asio::detached);

    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    // Give session time to start
    ctx.run_for(10ms);

    // Client receives pongs
    std::array<uint8_t, 1024> recv_buffer;
    std::atomic<int> pongs_received{0};

    std::function<void(std::error_code, size_t)> read_handler;
    read_handler = [&](std::error_code ec, size_t n) {
        if (!ec && n >= 24) {
            ++pongs_received;
            if (pongs_received < 3) {
                client.async_read_some(::asio::buffer(recv_buffer), read_handler);
            }
        }
    };
    client.async_read_some(::asio::buffer(recv_buffer), read_handler);

    // Send 3 pings from client
    for (int i = 0; i < 3; ++i) {
        auto ping_msg = build_message("ping", {}, settings.identifier);
        std::error_code write_ec;
        ::asio::write(client, ::asio::buffer(ping_msg), write_ec);
        REQUIRE(!write_ec);
    }

    run_until(ctx, [&]{ return messages_received.load() >= 3 && pongs_received.load() >= 1; }, 2000ms);

    session->stop();
    kth::test::drain_context(ctx);

    REQUIRE(messages_received == 3);
    REQUIRE(messages_sent == 3);
    REQUIRE(pongs_received >= 1);  // At least some pongs received
}

// =============================================================================
// Destructor Test
// =============================================================================

TEST_CASE("peer_session destructor stops session", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    {
        auto session = std::make_shared<peer_session>(std::move(server), settings);
        ::asio::co_spawn(ctx, session->run(), ::asio::detached);
        ctx.run_for(50ms);

        // Stop session and drain context before destroying
        // This ensures all coroutines complete before the object is freed
        session->stop();
        kth::test::drain_context(ctx);
    }

    REQUIRE(true);
}

// =============================================================================
// async_listen / async_accept Tests
// =============================================================================

TEST_CASE("async_listen creates acceptor on port", "[peer_session][helpers]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();

    std::atomic<bool> done{false};
    std::expected<::asio::ip::tcp::acceptor, code> result = std::unexpected(error::unknown);

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        result = co_await async_listen(ctx.get_executor(), 0);  // Port 0 = random available port
        done = true;
    }, ::asio::detached);

    run_until(ctx, [&]{ return done.load(); });

    REQUIRE(result.has_value());
    REQUIRE(result->is_open());

    auto port = result->local_endpoint().port();
    REQUIRE(port != 0);

    result->close();
}

TEST_CASE("async_accept accepts connection", "[peer_session][helpers]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();

    // Create acceptor directly (simpler than async_listen for this test)
    ::asio::ip::tcp::acceptor acceptor(ctx, {::asio::ip::tcp::v4(), 0});
    auto port = acceptor.local_endpoint().port();
    REQUIRE(port != 0);

    std::atomic<bool> accept_done{false};
    std::expected<peer_session::ptr, code> accept_result = std::unexpected(error::unknown);

    // Connect from a separate thread (so it doesn't block io_context)
    std::thread client_thread([port]() {
        ::asio::io_context client_ctx;
        ::asio::ip::tcp::socket client(client_ctx);
        std::error_code ec;
        client.connect({::asio::ip::address_v4::loopback(), port}, ec);
        // Keep socket alive briefly
        std::this_thread::sleep_for(100ms);
    });

    // Accept in coroutine
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        accept_result = co_await async_accept(acceptor, settings);
        accept_done = true;
    }, ::asio::detached);

    run_until(ctx, [&]{ return accept_done.load(); }, 2000ms);
    client_thread.join();

    REQUIRE(accept_result.has_value());
    REQUIRE(accept_result.value() != nullptr);
    REQUIRE(!accept_result.value()->stopped());

    accept_result.value()->stop();
    acceptor.close();
}

TEST_CASE("async_accept returns error when acceptor closed", "[peer_session][helpers]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();

    std::atomic<bool> done{false};
    std::expected<peer_session::ptr, code> result = std::unexpected(error::unknown);

    // Create and close acceptor
    auto listen_result = ::asio::ip::tcp::acceptor(ctx, {::asio::ip::tcp::v4(), 0});
    auto port = listen_result.local_endpoint().port();

    // Start accept then close
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        result = co_await async_accept(listen_result, settings);
        done = true;
    }, ::asio::detached);

    ctx.run_for(10ms);
    listen_result.close();

    run_until(ctx, [&]{ return done.load(); });

    REQUIRE(!result.has_value());
    REQUIRE(result.error() == error::service_stopped);
}

// =============================================================================
// async_connect Tests (these are [integration] since they need network)
// =============================================================================

TEST_CASE("async_connect to local acceptor", "[peer_session][helpers]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();

    // Setup: create a listening socket
    ::asio::ip::tcp::acceptor acceptor(ctx, {::asio::ip::tcp::v4(), 0});
    auto port = acceptor.local_endpoint().port();

    std::atomic<bool> connect_done{false};
    std::expected<peer_session::ptr, code> connect_result = std::unexpected(error::unknown);

    // Accept in background thread
    std::thread accept_thread([&]() {
        acceptor.accept();
    });

    // Connect
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        connect_result = co_await async_connect(
            ctx.get_executor(),
            "127.0.0.1",
            port,
            settings,
            std::chrono::seconds{5});
        connect_done = true;
    }, ::asio::detached);

    run_until(ctx, [&]{ return connect_done.load(); }, 5000ms);
    accept_thread.join();

    REQUIRE(connect_result.has_value());
    REQUIRE(connect_result.value() != nullptr);
    REQUIRE(!connect_result.value()->stopped());

    connect_result.value()->stop();
    acceptor.close();
}

TEST_CASE("async_connect timeout", "[peer_session][helpers]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();

    std::atomic<bool> done{false};
    std::expected<peer_session::ptr, code> result = std::unexpected(error::unknown);

    // Connect to a non-routable IP with short timeout
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        result = co_await async_connect(
            ctx.get_executor(),
            "10.255.255.1",  // Non-routable, will timeout
            12345,
            settings,
            std::chrono::seconds{1});  // Short timeout
        done = true;
    }, ::asio::detached);

    run_until(ctx, [&]{ return done.load(); }, 3000ms);

    REQUIRE(!result.has_value());
    REQUIRE(result.error() == error::channel_timeout);
}

TEST_CASE("async_connect with authority", "[peer_session][helpers]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();

    // Setup: create a listening socket
    ::asio::ip::tcp::acceptor acceptor(ctx, {::asio::ip::tcp::v4(), 0});
    auto port = acceptor.local_endpoint().port();

    std::atomic<bool> done{false};
    std::expected<peer_session::ptr, code> result = std::unexpected(error::unknown);

    std::thread accept_thread([&]() {
        acceptor.accept();
    });

    // Create authority
    auto auth = infrastructure::config::authority::parse_from("127.0.0.1", port).value();

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        result = co_await async_connect(
            ctx.get_executor(),
            auth,
            settings,
            std::chrono::seconds{5});
        done = true;
    }, ::asio::detached);

    run_until(ctx, [&]{ return done.load(); }, 5000ms);
    accept_thread.join();

    REQUIRE(result.has_value());
    REQUIRE(result.value() != nullptr);

    result.value()->stop();
    acceptor.close();
}

TEST_CASE("async_connect neither resolves nor dials an I2P or onion name", "[peer_session][helpers][i2p][onion]") {
    // Without a proxy nothing reaches either network, and a name that only
    // looks like one of them is refused: none of these gets to a resolver,
    // which would answer resolve_failed.
    ::asio::io_context ctx;
    auto const settings = make_test_settings();
    auto const i2p = std::string(52, 'a') + ".b32.i2p";
    std::string const onion = "duckduckgogg42xjoc72x3sjasowoarfbgcmvfimaftt6twagswzczad.onion";
    struct attempt {
        std::string host;
        uint16_t port;
        code expected;
    };
    std::vector<attempt> const attempts{
        {i2p, 0, error::operation_failed},
        {onion, 8333, error::operation_failed},
        {onion + ".", 8333, error::illegal_value},
        {"bad.b32.i2p", 0, error::illegal_value},
        {"bad.onion", 8333, error::illegal_value},
        {"BAD.ONION..", 8333, error::illegal_value},
        {std::string(52, 'A') + ".b32.i2p", 0, error::illegal_value},
        {i2p + '\0' + ".example.com", 0, error::illegal_value},
        {std::string{}, 8333, error::illegal_value}};
    for (auto const& [host, port, expected] : attempts) {
        CAPTURE(host);
        bool done = false;
        std::expected<peer_session::ptr, code> result = std::unexpected(error::unknown);
        ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
            result = co_await async_connect(ctx.get_executor(), host, port, settings, std::chrono::seconds{1});
            done = true;
        }, ::asio::detached);
        ctx.restart();
        ctx.run();
        REQUIRE(done);
        REQUIRE( ! result);
        CHECK(result.error() == expected);
    }
}

// =============================================================================
// Concurrent Shutdown Tests (regression test for segfault during Ctrl-C)
// =============================================================================

// 2026-01-28: Test for segfault during concurrent shutdown of multiple peers.
// Symptom: When Ctrl-C is pressed during sync, multiple peer_sessions are stopped
// concurrently. The log shows crash mid-word during stop():
//   "[peer_session] Stopping session [31.220.93.253:8333]: channel stoppe"
// This test simulates that scenario by creating multiple sessions and stopping
// them all at once from different "threads" (coroutines).

TEST_CASE("peer_session concurrent shutdown of multiple sessions", "[peer_session][concurrent][shutdown]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();

    constexpr size_t num_peers = 10;

    // Create multiple socket pairs and sessions
    std::vector<std::pair<::asio::ip::tcp::socket, ::asio::ip::tcp::socket>> socket_pairs;
    std::vector<peer_session::ptr> sessions;

    for (size_t i = 0; i < num_peers; ++i) {
        socket_pairs.push_back(make_connected_sockets(ctx));
        sessions.push_back(std::make_shared<peer_session>(
            std::move(socket_pairs.back().second), settings));
    }

    // Track how many sessions completed their run()
    std::atomic<size_t> run_completed{0};

    // Start all sessions running
    for (auto& session : sessions) {
        ::asio::co_spawn(ctx, [&, s = session]() -> ::asio::awaitable<void> {
            co_await s->run();
            run_completed.fetch_add(1, std::memory_order_relaxed);
        }, ::asio::detached);
    }

    // Let them run for a bit
    ctx.run_for(50ms);

    // Now stop ALL sessions concurrently from multiple coroutines
    // This simulates what happens during Ctrl-C: peer_manager stops all peers,
    // each peer's run() completes, and cleanup happens concurrently
    for (auto& session : sessions) {
        // Stop from multiple "sources" like in real shutdown:
        // 1. Direct stop call (like peer_manager.stop_all())
        session->stop(error::service_stopped);

        // 2. Another stop call (like from peer cleanup path)
        ::asio::co_spawn(ctx, [s = session]() -> ::asio::awaitable<void> {
            s->stop(error::channel_stopped);
            co_return;
        }, ::asio::detached);
    }

    // Wait for all sessions to complete
    run_until(ctx, [&]{ return run_completed.load() >= num_peers; }, 2000ms);

    // Drain any remaining work
    kth::test::drain_context(ctx);

    // Verify all sessions stopped
    for (auto const& session : sessions) {
        REQUIRE(session->stopped());
    }

    // If we get here without crashing, the test passes
    REQUIRE(run_completed == num_peers);
}

TEST_CASE("peer_session stop called from destructor during active run", "[peer_session][concurrent][shutdown]") {
    // This test verifies that destroying a peer_session while run() is active
    // doesn't cause a crash. The destructor calls stop() which should be safe.
    ::asio::io_context ctx;
    auto settings = make_test_settings();

    std::atomic<bool> run_started{false};
    std::atomic<bool> test_done{false};

    {
        auto [client, server] = make_connected_sockets(ctx);
        auto session = std::make_shared<peer_session>(std::move(server), settings);

        ::asio::co_spawn(ctx, [&, s = session]() -> ::asio::awaitable<void> {
            run_started = true;
            co_await s->run();
        }, ::asio::detached);

        // Wait for run to start
        run_until(ctx, [&]{ return run_started.load(); });

        // Stop the session explicitly before it goes out of scope
        session->stop();

        // The session shared_ptr is still held by the coroutine, so it won't
        // be destroyed yet. Let the context drain.
        kth::test::drain_context(ctx);
    }

    test_done = true;
    REQUIRE(test_done);
}

TEST_CASE("peer_session multiple stop calls from different threads", "[peer_session][concurrent][shutdown]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_completed{false};

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    ctx.run_for(20ms);

    // Call stop from multiple threads simultaneously
    std::vector<std::thread> threads;
    for (int i = 0; i < 5; ++i) {
        threads.emplace_back([&, i]() {
            // Small random delay to increase race condition likelihood
            std::this_thread::sleep_for(std::chrono::microseconds(i * 10));
            session->stop(error::channel_stopped);
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    run_until(ctx, [&]{ return run_completed.load(); });
    kth::test::drain_context(ctx);

    REQUIRE(session->stopped());
    REQUIRE(run_completed);
}

// =============================================================================
// ASAN Segfault Replication Test - parallel_group cancellation bug
// =============================================================================

// 2026-01-28: Test for ASAN segfault in asio::cancellation_signal::emit()
// when using the || operator with awaitable coroutines.
//
// Root cause from ASAN log (segfault-1.log):
//   #0 asio::cancellation_signal::emit(asio::cancellation_type)
//   #4 asio::experimental::detail::parallel_group_cancellation_handler<wait_for_one_success, ...>
//
// The || operator internally uses parallel_group with wait_for_one_success.
// When one coroutine completes, parallel_group tries to cancel the others via
// cancellation_signal::emit(). The bug manifests as a use-after-free when:
// 1. peer_session::run() is waiting on co_await (read_loop || write_loop || ...)
// 2. External stop() is called, which closes socket and channels
// 3. One loop completes due to the closure
// 4. parallel_group tries to cancel other loops but memory is already freed
//
// This test attempts to replicate the exact pattern by:
// - Creating peer_sessions with active run() coroutines
// - Rapidly stopping them while the || operator is active
// - Running many iterations to increase race condition probability

#include <asio/experimental/awaitable_operators.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/post.hpp>
#include <asio/thread_pool.hpp>

TEST_CASE("peer_session ASAN segfault replication - parallel_group cancellation",
          "[peer_session][concurrent][shutdown][asan]") {
    using namespace ::asio::experimental::awaitable_operators;

    // Run multiple iterations to increase chance of hitting the race
    constexpr int num_iterations = 100;
    constexpr size_t num_peers_per_iteration = 10;
    constexpr size_t num_threads = 4;

    for (int iter = 0; iter < num_iterations; ++iter) {
        // Use a single io_context with multiple threads running it.
        // This avoids cross-context executor issues that occur when mixing
        // io_context (for sockets) with thread_pool (for coroutines).
        ::asio::io_context ctx;

        auto settings = make_test_settings();
        settings.channel_inactivity_minutes = 1;
        settings.channel_expiration_minutes = 1;

        std::vector<std::pair<::asio::ip::tcp::socket, ::asio::ip::tcp::socket>> socket_pairs;
        std::vector<peer_session::ptr> sessions;
        std::atomic<size_t> runs_started{0};
        std::atomic<size_t> runs_completed{0};

        // Create sessions
        for (size_t i = 0; i < num_peers_per_iteration; ++i) {
            socket_pairs.push_back(make_connected_sockets(ctx));
            sessions.push_back(std::make_shared<peer_session>(
                std::move(socket_pairs.back().second), settings));
        }

        // Start all sessions
        for (auto& session : sessions) {
            ::asio::co_spawn(ctx, [&, s = session]() -> ::asio::awaitable<void> {
                runs_started.fetch_add(1, std::memory_order_relaxed);
                co_await s->run();
                runs_completed.fetch_add(1, std::memory_order_relaxed);
            }, ::asio::detached);
        }

        // Run context on multiple threads for true parallelism
        std::vector<std::thread> ctx_threads;
        for (size_t i = 0; i < num_threads; ++i) {
            ctx_threads.emplace_back([&ctx]() {
                ctx.run();
            });
        }

        // Wait for all sessions to start
        while (runs_started.load() < num_peers_per_iteration) {
            std::this_thread::sleep_for(1ms);
        }

        // Brief delay to ensure they're deep in the || operator
        std::this_thread::sleep_for(5ms);

        // Now rapidly stop all sessions from MULTIPLE THREADS simultaneously
        std::vector<std::thread> stop_threads;
        for (size_t i = 0; i < num_peers_per_iteration; ++i) {
            stop_threads.emplace_back([&, idx = i]() {
                sessions[idx]->stop(error::service_stopped);
            });
        }

        // Also close client sockets from another set of threads
        for (size_t i = 0; i < num_peers_per_iteration; ++i) {
            stop_threads.emplace_back([&, idx = i]() {
                boost_code ignored;
                socket_pairs[idx].first.close(ignored);
            });
        }

        // Join all stop threads
        for (auto& t : stop_threads) {
            t.join();
        }

        // Wait for all runs to complete or timeout
        auto deadline = std::chrono::steady_clock::now() + 5s;
        while (runs_completed.load() < num_peers_per_iteration &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }

        // Stop the context and wait for threads
        ctx.stop();
        for (auto& t : ctx_threads) {
            t.join();
        }

        // Verify all sessions stopped
        for (auto const& session : sessions) {
            REQUIRE(session->stopped());
        }
    }

    REQUIRE(true);
}

// Additional stress test: rapid create/destroy cycles with active run()
TEST_CASE("peer_session rapid create destroy with active run",
          "[peer_session][concurrent][shutdown][asan]") {
    constexpr int num_iterations = 50;
    constexpr size_t num_threads = 4;

    for (int iter = 0; iter < num_iterations; ++iter) {
        ::asio::io_context ctx;
        auto settings = make_test_settings();

        std::atomic<bool> run_started{false};
        std::atomic<bool> run_completed{false};
        std::weak_ptr<peer_session> weak_session;

        auto [client, server] = make_connected_sockets(ctx);
        auto session = std::make_shared<peer_session>(std::move(server), settings);
        weak_session = session;

        ::asio::co_spawn(ctx, [&, s = session]() -> ::asio::awaitable<void> {
            run_started = true;
            co_await s->run();
            run_completed = true;
        }, ::asio::detached);

        // Run context on multiple threads
        std::vector<std::thread> ctx_threads;
        for (size_t i = 0; i < num_threads; ++i) {
            ctx_threads.emplace_back([&ctx]() { ctx.run(); });
        }

        // Wait for run() to start
        while (!run_started.load()) {
            std::this_thread::sleep_for(1ms);
        }
        std::this_thread::sleep_for(2ms);

        // Stop from a different thread while run() is active
        std::thread stop_thread([&]() {
            session->stop(error::service_stopped);
        });

        // Close the client socket from yet another thread
        std::thread close_thread([&]() {
            boost_code ignored;
            client.close(ignored);
        });

        stop_thread.join();
        close_thread.join();

        // Release our reference
        session.reset();

        // Wait for run to complete
        auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!run_completed.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }

        ctx.stop();
        for (auto& t : ctx_threads) {
            t.join();
        }

        REQUIRE(weak_session.expired());
    }
}

// Test with interleaved stop/cleanup pattern
TEST_CASE("peer_session interleaved stop cleanup pattern",
          "[peer_session][concurrent][shutdown][asan]") {
    constexpr size_t num_peers = 16;
    constexpr size_t num_threads = 4;
    constexpr int num_iterations = 50;

    for (int iter = 0; iter < num_iterations; ++iter) {
        ::asio::io_context ctx;
        auto settings = make_test_settings();

        std::vector<std::pair<::asio::ip::tcp::socket, ::asio::ip::tcp::socket>> socket_pairs;
        std::vector<peer_session::ptr> sessions;
        std::atomic<size_t> runs_started{0};
        std::atomic<size_t> runs_completed{0};

        // Create all sessions
        for (size_t i = 0; i < num_peers; ++i) {
            socket_pairs.push_back(make_connected_sockets(ctx));
            sessions.push_back(std::make_shared<peer_session>(
                std::move(socket_pairs.back().second), settings));
        }

        // Start all sessions
        for (auto& session : sessions) {
            ::asio::co_spawn(ctx, [&, s = session]() -> ::asio::awaitable<void> {
                runs_started.fetch_add(1, std::memory_order_relaxed);
                co_await s->run();
                runs_completed.fetch_add(1, std::memory_order_relaxed);
            }, ::asio::detached);
        }

        // Run context on multiple threads
        std::vector<std::thread> ctx_threads;
        for (size_t i = 0; i < num_threads; ++i) {
            ctx_threads.emplace_back([&ctx]() { ctx.run(); });
        }

        // Wait for all to start
        while (runs_started.load() < num_peers) {
            std::this_thread::sleep_for(1ms);
        }
        std::this_thread::sleep_for(5ms);

        // Interleaved stop pattern from multiple threads
        std::vector<std::thread> stop_threads;

        // Stop odd-indexed sessions from separate threads
        for (size_t i = 1; i < num_peers; i += 2) {
            stop_threads.emplace_back([&, idx = i]() {
                sessions[idx]->stop(error::service_stopped);
            });
        }

        // Tiny delay
        std::this_thread::sleep_for(100us);

        // Stop even-indexed sessions from separate threads
        for (size_t i = 0; i < num_peers; i += 2) {
            stop_threads.emplace_back([&, idx = i]() {
                sessions[idx]->stop(error::service_stopped);
            });
        }

        // Close all client sockets from separate threads
        for (size_t i = 0; i < num_peers; ++i) {
            stop_threads.emplace_back([&, idx = i]() {
                boost_code ignored;
                socket_pairs[idx].first.close(ignored);
            });
        }

        // Join all threads
        for (auto& t : stop_threads) {
            t.join();
        }

        // Wait for completion
        auto deadline = std::chrono::steady_clock::now() + 5s;
        while (runs_completed.load() < num_peers &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }

        ctx.stop();
        for (auto& t : ctx_threads) {
            t.join();
        }

        REQUIRE(runs_completed == num_peers);
    }
}

// =============================================================================
// Slow Shutdown Test - reproduces issue #6 from SYNC_ISSUES_2026-01-28.md
// =============================================================================
//
// 2026-01-29: Test for slow shutdown when protocols are waiting on response channels
//
// Root cause from debug.log analysis:
//   - Ctrl-C at 23:58:00
//   - "Timeout waiting for headers" at 23:58:30 (30 seconds later!)
//   - Shutdown completes at 00:00:00 (2 minutes total)
//
// The problem is that when stop() is called, coroutines waiting on response
// channels with timers (like request_blocks) don't get interrupted. They
// wait for the full timeout (30s) before returning.
//
// This test simulates the exact pattern:
//   1. Start peer_session::run()
//   2. Start a coroutine that waits on block_responses()
//   3. Call stop() while the coroutine is waiting
//   4. Verify shutdown completes in < 2 seconds, not 30 seconds

TEST_CASE("peer_session slow shutdown with pending response channel wait",
          "[peer_session][shutdown][slow]") {
    using namespace std::chrono_literals;
    using namespace ::asio::experimental::awaitable_operators;

    ::asio::io_context ctx;
    auto settings = make_test_settings();

    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_started{false};
    std::atomic<bool> run_completed{false};
    std::atomic<bool> protocol_started{false};
    std::atomic<bool> protocol_completed{false};

    // Start the session's run() loop
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        run_started = true;
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // Simulate a protocol waiting on block_responses() with a long timeout
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        // Wait for run() to start first
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }

        protocol_started = true;

        // Simulate waiting for a block with 30 second timeout
        // This is the pattern that causes slow shutdown:
        //   co_await (channel.async_receive(...) || timer.async_wait(...))
        // We wrap async_receive to return void to match timer signature
        auto executor = co_await ::asio::this_coro::executor;
        ::asio::steady_timer timer(executor, 30s);  // 30 second timeout like real code

        // Use lambdas that return void to make || operator work
        auto receive_op = [&]() -> ::asio::awaitable<void> {
            auto ex = co_await ::asio::this_coro::executor;
            auto completion = co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(session->block_responses())
            ).async_wait(ex, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            (void)completion;
            co_return;
        };

        auto timer_op = [&]() -> ::asio::awaitable<void> {
            co_await timer.async_wait(::asio::use_awaitable);
        };

        co_await (receive_op() || timer_op());

        // We should get here quickly after stop(), not after 30 seconds
        protocol_completed = true;
    }, ::asio::detached);

    // Run context in background thread
    std::thread ctx_thread([&ctx]() { ctx.run(); });

    // Wait for both run() and protocol to start
    while (!run_started.load() || !protocol_started.load()) {
        std::this_thread::sleep_for(1ms);
    }

    // Give them a moment to settle into their co_await
    std::this_thread::sleep_for(10ms);

    // Now stop the session - this should cause quick termination
    auto stop_start = std::chrono::steady_clock::now();
    session->stop(error::service_stopped);

    // Also close the client socket to ensure socket operations complete
    boost_code ignored;
    client.close(ignored);

    // Wait for both coroutines to complete with a reasonable timeout
    // The bug would cause this to take 30 seconds; the fix should make it < 2 seconds
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((!run_completed.load() || !protocol_completed.load()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }

    auto stop_duration = std::chrono::steady_clock::now() - stop_start;
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stop_duration).count();

    ctx.stop();
    ctx_thread.join();

    // Verify everything completed
    REQUIRE(run_completed);
    REQUIRE(protocol_completed);

    // The critical assertion: shutdown should be fast, not 30 seconds
    // Allow 2 seconds for reasonable completion time
    INFO("Shutdown took " << stop_ms << "ms (should be < 2000ms, bug causes ~30000ms)");
    REQUIRE(stop_ms < 2000);
}

// Additional test with multiple protocols waiting on different channels
TEST_CASE("peer_session slow shutdown with multiple pending protocols",
          "[peer_session][shutdown][slow]") {
    using namespace std::chrono_literals;
    using namespace ::asio::experimental::awaitable_operators;

    ::asio::io_context ctx;
    auto settings = make_test_settings();

    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_started{false};
    std::atomic<bool> run_completed{false};
    std::atomic<int> protocols_started{0};
    std::atomic<int> protocols_completed{0};

    constexpr int num_protocols = 2;  // blocks, addr

    // Start the session's run() loop
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        run_started = true;
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // Spawn protocol waiting on block_responses
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }
        protocols_started.fetch_add(1);

        auto executor = co_await ::asio::this_coro::executor;
        ::asio::steady_timer timer(executor, 30s);

        auto receive_op = [&]() -> ::asio::awaitable<void> {
            auto ex = co_await ::asio::this_coro::executor;
            auto completion = co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(session->block_responses())
            ).async_wait(ex, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            (void)completion;
            co_return;
        };
        auto timer_op = [&]() -> ::asio::awaitable<void> {
            co_await timer.async_wait(::asio::use_awaitable);
        };

        co_await (receive_op() || timer_op());
        protocols_completed.fetch_add(1);
    }, ::asio::detached);

    // Spawn protocol waiting on addr_responses
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }
        protocols_started.fetch_add(1);

        auto executor = co_await ::asio::this_coro::executor;
        ::asio::steady_timer timer(executor, 30s);

        auto receive_op = [&]() -> ::asio::awaitable<void> {
            auto ex = co_await ::asio::this_coro::executor;
            auto completion = co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(session->addr_responses())
            ).async_wait(ex, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            (void)completion;
            co_return;
        };
        auto timer_op = [&]() -> ::asio::awaitable<void> {
            co_await timer.async_wait(::asio::use_awaitable);
        };

        co_await (receive_op() || timer_op());
        protocols_completed.fetch_add(1);
    }, ::asio::detached);

    // Run context in background thread
    std::thread ctx_thread([&ctx]() { ctx.run(); });

    // Wait for all to start
    while (!run_started.load() || protocols_started.load() < num_protocols) {
        std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(10ms);

    // Stop and measure time
    auto stop_start = std::chrono::steady_clock::now();
    session->stop(error::service_stopped);

    boost_code ignored;
    client.close(ignored);

    // Wait for completion
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((!run_completed.load() || protocols_completed.load() < num_protocols) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }

    auto stop_duration = std::chrono::steady_clock::now() - stop_start;
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stop_duration).count();

    ctx.stop();
    ctx_thread.join();

    REQUIRE(run_completed);
    REQUIRE(protocols_completed == num_protocols);

    INFO("Shutdown with " << num_protocols << " protocols took " << stop_ms << "ms");
    REQUIRE(stop_ms < 2000);
}

// =============================================================================
// Slow Shutdown Test #2 - inbound channel (messages()) not closed
// =============================================================================
//
// 2026-01-29: Test for slow shutdown when protocols are waiting on messages()
//
// Root cause from debug.log analysis:
//   - Ctrl-C at 11:35:00
//   - "Ending protocols for peer" at 11:36:59 (2 minutes later!)
//
// The problem is that run_peer_protocols() in p2p_node.cpp waits on:
//   co_await (peer->messages().async_receive() || ping_timer(2 minutes))
//
// When stop() is called, it closes response channels (block_responses, etc.)
// but does NOT close the inbound_ channel (messages()). So the coroutine
// waits for the full 2-minute ping timer before exiting.
//
// This test simulates the exact pattern from run_peer_protocols():
//   1. Start peer_session::run()
//   2. Start a coroutine that waits on messages() || timer(2 minutes)
//   3. Call stop() while the coroutine is waiting
//   4. Verify shutdown completes in < 2 seconds, not 2 minutes

TEST_CASE("peer_session slow shutdown with pending messages channel wait",
          "[peer_session][shutdown][slow]") {
    using namespace std::chrono_literals;
    using namespace ::asio::experimental::awaitable_operators;

    ::asio::io_context ctx;
    auto settings = make_test_settings();

    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_started{false};
    std::atomic<bool> run_completed{false};
    std::atomic<bool> protocol_started{false};
    std::atomic<bool> protocol_completed{false};

    // Start the session's run() loop
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        run_started = true;
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // Simulate run_peer_protocols() waiting on messages() || ping_timer
    // This is exactly what p2p_node.cpp does in run_peer_protocols():656-659
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        // Wait for run() to start first
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }

        protocol_started = true;

        // Simulate the ping timer interval (2 minutes in real code)
        // We use 30 seconds here to make the test faster while still demonstrating the bug
        auto executor = co_await ::asio::this_coro::executor;
        ::asio::steady_timer ping_timer(executor, 30s);

        // This is the pattern from run_peer_protocols() that causes slow shutdown:
        auto receive_op = [&]() -> ::asio::awaitable<void> {
            auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};
            co_return;
        };

        auto timer_op = [&]() -> ::asio::awaitable<void> {
            co_await ping_timer.async_wait(::asio::use_awaitable);
        };

        co_await (receive_op() || timer_op());

        // We should get here quickly after stop(), not after 30 seconds
        protocol_completed = true;
    }, ::asio::detached);

    // Run context in background thread
    std::thread ctx_thread([&ctx]() { ctx.run(); });

    // Wait for both run() and protocol to start
    while (!run_started.load() || !protocol_started.load()) {
        std::this_thread::sleep_for(1ms);
    }

    // Give them a moment to settle into their co_await
    std::this_thread::sleep_for(10ms);

    // Now stop the session - this should cause quick termination
    auto stop_start = std::chrono::steady_clock::now();
    session->stop(error::service_stopped);

    // Also close the client socket to ensure socket operations complete
    boost_code ignored;
    client.close(ignored);

    // Wait for both coroutines to complete with a reasonable timeout
    // The bug would cause this to take 30 seconds; the fix should make it < 2 seconds
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((!run_completed.load() || !protocol_completed.load()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }

    auto stop_duration = std::chrono::steady_clock::now() - stop_start;
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stop_duration).count();

    ctx.stop();
    ctx_thread.join();

    // Verify everything completed
    REQUIRE(run_completed);
    REQUIRE(protocol_completed);

    // The critical assertion: shutdown should be fast, not 30 seconds
    INFO("Shutdown took " << stop_ms << "ms (should be < 2000ms, bug causes ~30000ms)");
    REQUIRE(stop_ms < 2000);
}

// =============================================================================
// Multi-threaded shutdown test
// =============================================================================
// This test simulates the REAL production scenario more accurately:
// - Uses a thread_pool with multiple threads (like p2p_node)
// - Runs peer->run() on one executor
// - Runs "protocol" coroutine on pool executor (like run_peer_protocols)
// - Calls stop() from external thread (like executor::stop_async cleanup thread)
//
// The previous test uses single-threaded io_context which may not reproduce
// race conditions that occur in multi-threaded scenarios.

namespace {

// What the multi-threaded shutdown case runs on, owned in one place. The
// members are declared in the order they must outlive each other, and the
// teardown is the destructor body: it runs before any member is destroyed, so
// every promise, socket and session a handler or a coroutine refers to is
// still alive when the threads that run them are joined — on every way out of
// the case, a failed REQUIRE included.
struct multithread_session_fixture {
    using clock = std::chrono::steady_clock;

    // Hold the peer thread at a gate until the teardown opens it, so a handler
    // posted after it is retained: the failure path, made to happen.
    explicit multithread_session_fixture(bool hold_peer_thread) {
        if (hold_peer_thread) {
            ::asio::post(peer_ctx, [gate = gate]() { gate.wait(); });
        }
        peer_thread = std::thread([this]() {
            peer_ctx.run();
            peer_exited_promise.set_value();
        });
    }

    ~multithread_session_fixture() {
        using namespace std::chrono_literals;
        open_gate();
        // Stopped while the guard is still held: stop() posts the timers'
        // cancellation to the session's strand, holding the session until it
        // has run, so the peer thread has to be there to run it. Released
        // first, the thread can run out of work and return, and what is posted
        // after that is never run — the session it holds outlives the members
        // it depends on and goes only with the context.
        session->stop(error::service_stopped);
        guard.reset();
        if (after_guard_released) {
            after_guard_released();
        }
        boost_code ignored;
        client().close(ignored);

        // The peer thread runs what is still queued — retained handlers
        // included, with everything they touch alive — and returns on its own
        // once the guard is gone and the session has stopped. Stopped outright
        // only if it does not.
        if (peer_exited.wait_for(5s) != std::future_status::ready) {
            peer_ctx.stop();
        }
        peer_thread.join();

        // The same for the pool: what runs there ends once the session has
        // stopped.
        if (protocol_spawned && protocol_completed.wait_for(5s) != std::future_status::ready) {
            pool.stop();
        }
        pool.join();

        // Both threads are gone, so the fixture's is the only reference left
        // to the session — unless something queued on the peer context holds
        // one: a handler posted that nothing ran, still owning the session.
        if (observed) {
            observed->session_owners_after_join = session.use_count();
        }
    }

    multithread_session_fixture(multithread_session_fixture const&) = delete;
    multithread_session_fixture& operator=(multithread_session_fixture const&) = delete;

    ::asio::ip::tcp::socket& client() { return sockets.first; }

    void open_gate() {
        if ( ! gate_opened) {
            gate_opened = true;
            gate_promise.set_value();
        }
    }

    // Use thread_pool like p2p_node does
    ::asio::thread_pool pool{4};

    // A separate io_context for the peer session (like in production)
    ::asio::io_context peer_ctx;

    network::settings settings = make_test_settings();
    std::pair<::asio::ip::tcp::socket, ::asio::ip::tcp::socket> sockets = make_connected_sockets(peer_ctx);
    std::shared_ptr<peer_session> session =
        std::make_shared<peer_session>(std::move(sockets.second), settings);

    std::promise<void> idle_promise;
    std::shared_future<void> idle = idle_promise.get_future().share();
    std::promise<void> run_started_promise;
    std::shared_future<void> run_started = run_started_promise.get_future().share();
    std::promise<void> run_completed_promise;
    std::shared_future<void> run_completed = run_completed_promise.get_future().share();
    std::promise<void> protocol_started_promise;
    std::shared_future<void> protocol_started = protocol_started_promise.get_future().share();
    std::promise<void> protocol_completed_promise;
    std::shared_future<void> protocol_completed = protocol_completed_promise.get_future().share();
    bool protocol_spawned{false};

    std::promise<void> gate_promise;
    std::shared_future<void> gate = gate_promise.get_future().share();
    bool gate_opened{false};

    // The peer context's life is explicit: its thread runs it for as long as
    // the work guard is held — run() with nothing to do returns at once, and
    // whatever is posted after that never runs — and the guard is released
    // only by the teardown.
    ::asio::executor_work_guard<::asio::io_context::executor_type> guard = ::asio::make_work_guard(peer_ctx);
    std::promise<void> peer_exited_promise;
    std::shared_future<void> peer_exited = peer_exited_promise.get_future().share();
    std::thread peer_thread;

    // For the case that checks the teardown itself: what it saw, and a point
    // right after the guard is released at which the case can wait for the
    // peer thread to have run out of work — the order the race allows, made
    // to happen.
    struct observation {
        long session_owners_after_join{-1};    // after both joins
    };
    observation* observed{nullptr};
    std::function<void()> after_guard_released;
};

} // namespace

TEST_CASE("peer_session shutdown with multi-threaded executor",
          "[peer_session][shutdown][slow][multithread]") {
    using namespace std::chrono_literals;
    using namespace ::asio::experimental::awaitable_operators;

    multithread_session_fixture fx{false};

    // The order that used to break this case, made to happen rather than
    // hoped against: the peer thread is already inside run(), has run
    // everything posted so far and is idle — and only then is the session's
    // run() posted. Held by the guard, the thread is still there to run it.
    ::asio::post(fx.peer_ctx, [&fx]() { fx.idle_promise.set_value(); });
    REQUIRE(fx.idle.wait_for(5s) == std::future_status::ready);
    REQUIRE(fx.peer_exited.wait_for(200ms) == std::future_status::timeout);

    // Start the session's run() loop on peer_ctx
    ::asio::co_spawn(fx.peer_ctx, [&fx]() -> ::asio::awaitable<void> {
        fx.run_started_promise.set_value();
        co_await fx.session->run();
        fx.run_completed_promise.set_value();
    }, ::asio::detached);
    REQUIRE(fx.run_started.wait_for(5s) == std::future_status::ready);

    // Simulate run_peer_protocols() on the POOL executor (different from peer_ctx!)
    // This is key: in production, run_peer_protocols runs on pool_.get_executor(),
    // not on the peer's io_context.
    fx.protocol_spawned = true;
    ::asio::co_spawn(fx.pool.get_executor(), [&fx]() -> ::asio::awaitable<void> {
        fx.protocol_started_promise.set_value();

        // Simulate the ping timer (30 seconds to make bug obvious if it exists)
        auto executor = co_await ::asio::this_coro::executor;
        ::asio::steady_timer ping_timer(executor, 30s);

        // This is the pattern from run_peer_protocols():
        // co_await (peer->messages().async_receive() || ping_timer)
        //
        // NOTE: messages() channel and ping_timer are on DIFFERENT executors!
        // - messages() channel operations go through peer_ctx
        // - ping_timer is on pool_executor
        // This cross-executor || operation may have issues.
        auto receive_op = [&fx]() -> ::asio::awaitable<void> {
            auto received = co_await fx.session->receive();
            (void)received;
            co_return;
        };

        auto timer_op = [&ping_timer]() -> ::asio::awaitable<void> {
            co_await ping_timer.async_wait(::asio::use_awaitable);
        };

        co_await (receive_op() || timer_op());

        fx.protocol_completed_promise.set_value();
    }, ::asio::detached);
    REQUIRE(fx.protocol_started.wait_for(5s) == std::future_status::ready);

    // Give them time to settle into their co_await
    std::this_thread::sleep_for(50ms);

    // Now stop from THIS thread (simulates cleanup thread calling stop)
    auto stop_start = std::chrono::steady_clock::now();
    fx.session->stop(error::service_stopped);

    // Close client socket
    boost_code ignored;
    fx.client().close(ignored);

    // Both end, within the bound — or the case fails, and the fixture's
    // teardown still joins everything.
    bool const run_done = fx.run_completed.wait_for(10s) == std::future_status::ready;
    bool const protocol_done = fx.protocol_completed.wait_for(10s) == std::future_status::ready;

    auto stop_duration = std::chrono::steady_clock::now() - stop_start;
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stop_duration).count();

    // Verify
    INFO("run_completed: " << run_done);
    INFO("protocol_completed: " << protocol_done);
    INFO("Shutdown took " << stop_ms << "ms");

    REQUIRE(run_done);
    REQUIRE(protocol_done);
    REQUIRE(stop_ms < 2000);  // Should be fast, not 30 seconds
}

TEST_CASE("peer_session multi-threaded fixture: a handler left behind by a failed wait runs on live state",
          "[peer_session][shutdown][multithread]") {
    // The path a failed REQUIRE takes: a handler that touches the fixture's
    // state is posted, the wait for it fails because the peer thread has not
    // got to it, and the case is left with the handler still queued. The
    // teardown must let it run while what it touches is alive, and join — no
    // use after free, no std::terminate.
    using namespace std::chrono_literals;

    std::promise<void> ran_promise;            // outlives the fixture
    auto ran = ran_promise.get_future();
    {
        multithread_session_fixture fx{true};  // peer thread held at the gate

        ::asio::post(fx.peer_ctx, [&fx, &ran_promise]() {
            fx.idle_promise.set_value();
            ran_promise.set_value();
        });

        // The wait the case would REQUIRE: it fails, and nothing has run.
        CHECK(fx.idle.wait_for(0s) == std::future_status::timeout);
        CHECK(ran.wait_for(0s) == std::future_status::timeout);
    }   // leaving the scope as a failed REQUIRE would

    // The retained handler ran during the teardown, on live state.
    CHECK(ran.wait_for(0s) == std::future_status::ready);
}

TEST_CASE("peer_session multi-threaded fixture: a session stopped in the teardown is let go before its context",
          "[peer_session][shutdown][multithread]") {
    // Stopping a session posts the cancellation of its timers to its strand,
    // holding the session until that has run. In the teardown that has to
    // happen while the peer thread is still running the context: once the
    // thread has run out of work and returned, what is posted is never run,
    // and the session it holds outlives the members it depends on, to be
    // destroyed only with the context. Right after the guard is released, the
    // case waits for the peer thread to run out of work and return — the
    // order the race allows, made to happen — and then looks at who still
    // holds the session once the teardown is over.
    using namespace std::chrono_literals;

    multithread_session_fixture::observation seen;
    bool thread_returned = false;
    std::weak_ptr<peer_session> session;
    {
        multithread_session_fixture fx{true};   // the failure path: a held thread
        fx.observed = &seen;
        fx.after_guard_released = [&fx, &thread_returned]() {
            thread_returned = fx.peer_exited.wait_for(5s) == std::future_status::ready;
        };
        session = fx.session;
    }

    // The thread did run out of work and return within the teardown.
    REQUIRE(thread_returned);
    // And nothing it left on the context holds the session: what the stop
    // posted ran before it returned.
    CHECK(seen.session_owners_after_join == 1);
    CHECK(session.expired());
}

// =============================================================================
// Short Check Interval Test - verifies fix for issue where || operator
// doesn't wake up when channels are closed
// =============================================================================
//
// 2026-01-29: Test for the specific fix that uses short check_interval (5s)
// instead of long ping_interval (2 minutes) for responsive shutdown.
//
// Root cause: In some race conditions, the asio || operator doesn't complete
// when channels are closed. The fix changes run_peer_protocols() to use a
// short check_interval timer instead of long ping_interval, so even if the
// channel close notification doesn't wake up the || operator, the stopped
// flag will be checked within check_interval seconds.
//
// This test simulates the EXACT pattern that was failing:
//   1. Peer dies during normal operation (not during explicit shutdown)
//   2. peer->stop() is called from read_loop error handler
//   3. Channels are closed
//   4. But || operator doesn't wake up
//   5. With the fix, the loop should exit within check_interval (5s)
//   6. Without the fix, it would wait for ping_interval (2 minutes)

TEST_CASE("peer_session check_interval responsive to peer death",
          "[peer_session][shutdown][check_interval]") {
    using namespace std::chrono_literals;
    using namespace ::asio::experimental::awaitable_operators;

    ::asio::io_context ctx;
    auto settings = make_test_settings();

    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_started{false};
    std::atomic<bool> run_completed{false};
    std::atomic<bool> protocol_started{false};
    std::atomic<bool> protocol_completed{false};

    // Start the session's run() loop
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        run_started = true;
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // Simulate run_peer_protocols() with the NEW pattern:
    // - Uses short check_interval (5s) for responsive stopped flag detection
    // - Tracks ping timing separately from the wait loop
    // This matches the fix in p2p_node.cpp::run_peer_protocols()
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }

        protocol_started = true;

        auto executor = co_await ::asio::this_coro::executor;

        // Use SHORT check_interval like the fix (5 seconds)
        // This is the key change: use short timer for responsive shutdown
        constexpr auto check_interval = 5s;

        while (!session->stopped()) {
            ::asio::steady_timer check_timer(executor, check_interval);

            auto receive_op = [&]() -> ::asio::awaitable<void> {
                auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};
                co_return;
            };

            auto timer_op = [&]() -> ::asio::awaitable<void> {
                co_await check_timer.async_wait(::asio::use_awaitable);
            };

            co_await (receive_op() || timer_op());

            // Check stopped flag after each || iteration
            // This is the key: even if channel close didn't wake up ||,
            // we'll detect stopped within check_interval seconds
            if (session->stopped()) {
                break;
            }
        }

        protocol_completed = true;
    }, ::asio::detached);

    // Run context in background thread
    std::thread ctx_thread([&ctx]() { ctx.run(); });

    // Wait for both to start
    while (!run_started.load() || !protocol_started.load()) {
        std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(10ms);

    // Simulate peer death: close the client socket (causes read error)
    // This will trigger peer->stop() from read_loop's error handler
    auto stop_start = std::chrono::steady_clock::now();
    {
        boost_code ignored;
        client.close(ignored);
    }

    // Also call stop explicitly (like supervisor does during shutdown)
    std::this_thread::sleep_for(10ms);
    session->stop(error::service_stopped);

    // Wait for completion
    // With the fix: should complete within check_interval (5s) + overhead
    // Without the fix: would take 2 minutes (ping_interval)
    auto deadline = std::chrono::steady_clock::now() + 10s;
    while ((!run_completed.load() || !protocol_completed.load()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }

    auto stop_duration = std::chrono::steady_clock::now() - stop_start;
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stop_duration).count();

    ctx.stop();
    ctx_thread.join();

    // Verify everything completed
    REQUIRE(run_completed);
    REQUIRE(protocol_completed);

    // The critical assertion: shutdown should complete within check_interval + overhead
    // With 5s check_interval, allow up to 7s for safety margin
    INFO("Shutdown took " << stop_ms << "ms (should be < 7000ms with 5s check_interval)");
    REQUIRE(stop_ms < 7000);
}

// Test that verifies the OLD buggy behavior would fail
// This test uses the OLD pattern (long ping_interval without check_interval)
// and demonstrates that it takes too long when channel close doesn't work
// =============================================================================
// Channel cancel() vs close() test - Issue #6 fix verification
// =============================================================================
//
// 2026-02-02: Test for the specific fix where cancel() must be called BEFORE close()
//
// Root cause from debug.log analysis:
//   - peer_tasks.join() hangs indefinitely
//   - 8 peer tasks stuck in run_peer_protocols()
//   - Channels were closed but async_receive() || timer didn't complete
//
// According to Boost.Asio documentation:
//   - close() - marks channel as closed but doesn't cancel pending operations
//   - cancel() - "cancels all asynchronous operations waiting on the channel"
//
// The fix: call cancel() BEFORE close() in peer_session::stop()
//
// This test verifies that the fix works by simulating the exact deadlock scenario

TEST_CASE("peer_session channel cancel before close prevents deadlock",
          "[peer_session][shutdown][cancel]") {
    using namespace std::chrono_literals;
    using namespace ::asio::experimental::awaitable_operators;

    ::asio::io_context ctx;
    auto settings = make_test_settings();

    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_started{false};
    std::atomic<bool> run_completed{false};
    std::atomic<bool> protocol_started{false};
    std::atomic<bool> protocol_completed{false};

    // Start the session's run() loop
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        run_started = true;
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // Simulate run_peer_protocols() - the exact pattern that was deadlocking:
    //   co_await (peer->messages().async_receive() || check_timer)
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }

        protocol_started = true;

        auto executor = co_await ::asio::this_coro::executor;
        // Use 30 second timer to make the bug obvious if cancel() doesn't work
        ::asio::steady_timer check_timer(executor, 30s);

        auto receive_op = [&]() -> ::asio::awaitable<void> {
            auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};
            // This should return with error::channel_cancelled when cancel() is called
            co_return;
        };

        auto timer_op = [&]() -> ::asio::awaitable<void> {
            co_await check_timer.async_wait(::asio::use_awaitable);
        };

        // This is the || operator pattern that was hanging
        co_await (receive_op() || timer_op());

        protocol_completed = true;
    }, ::asio::detached);

    // Run context in background thread
    std::thread ctx_thread([&ctx]() { ctx.run(); });

    // Wait for both to start
    while (!run_started.load() || !protocol_started.load()) {
        std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(50ms);  // Let them settle into co_await

    // Now stop the session
    // The fix: stop() calls cancel() before close() on all channels
    auto stop_start = std::chrono::steady_clock::now();
    session->stop(error::service_stopped);

    // Also close client socket
    boost_code ignored;
    client.close(ignored);

    // Wait for completion
    // Bug: would hang for 30 seconds (timer duration)
    // Fix: should complete almost immediately (< 2 seconds)
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((!run_completed.load() || !protocol_completed.load()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }

    auto stop_duration = std::chrono::steady_clock::now() - stop_start;
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stop_duration).count();

    ctx.stop();
    ctx_thread.join();

    // Verify everything completed
    REQUIRE(run_completed);
    REQUIRE(protocol_completed);

    // Critical assertion: shutdown should be fast, not 30 seconds
    INFO("Shutdown took " << stop_ms << "ms (should be < 2000ms, bug would cause ~30000ms)");
    REQUIRE(stop_ms < 2000);
}

// Test with multiple channels - all should be cancelled properly
TEST_CASE("peer_session all channels cancelled on stop",
          "[peer_session][shutdown][cancel]") {
    using namespace std::chrono_literals;
    using namespace ::asio::experimental::awaitable_operators;

    ::asio::io_context ctx;
    auto settings = make_test_settings();

    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_started{false};
    std::atomic<bool> run_completed{false};
    std::atomic<int> protocols_started{0};
    std::atomic<int> protocols_completed{0};

    constexpr int num_protocols = 3;  // messages, blocks, addr

    // Start the session's run() loop
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        run_started = true;
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // Spawn protocol waiting on messages()
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }
        protocols_started.fetch_add(1);

        auto executor = co_await ::asio::this_coro::executor;
        ::asio::steady_timer timer(executor, 30s);

        auto receive_op = [&]() -> ::asio::awaitable<void> {
            auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};
            co_return;
        };
        auto timer_op = [&]() -> ::asio::awaitable<void> {
            co_await timer.async_wait(::asio::use_awaitable);
        };

        co_await (receive_op() || timer_op());
        protocols_completed.fetch_add(1);
    }, ::asio::detached);

    // Spawn protocol waiting on block_responses()
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }
        protocols_started.fetch_add(1);

        auto executor = co_await ::asio::this_coro::executor;
        ::asio::steady_timer timer(executor, 30s);

        auto receive_op = [&]() -> ::asio::awaitable<void> {
            auto ex = co_await ::asio::this_coro::executor;
            auto completion = co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(session->block_responses())
            ).async_wait(ex, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            (void)completion;
            co_return;
        };
        auto timer_op = [&]() -> ::asio::awaitable<void> {
            co_await timer.async_wait(::asio::use_awaitable);
        };

        co_await (receive_op() || timer_op());
        protocols_completed.fetch_add(1);
    }, ::asio::detached);

    // Spawn protocol waiting on addr_responses()
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }
        protocols_started.fetch_add(1);

        auto executor = co_await ::asio::this_coro::executor;
        ::asio::steady_timer timer(executor, 30s);

        auto receive_op = [&]() -> ::asio::awaitable<void> {
            auto ex = co_await ::asio::this_coro::executor;
            auto completion = co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(session->addr_responses())
            ).async_wait(ex, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            (void)completion;
            co_return;
        };
        auto timer_op = [&]() -> ::asio::awaitable<void> {
            co_await timer.async_wait(::asio::use_awaitable);
        };

        co_await (receive_op() || timer_op());
        protocols_completed.fetch_add(1);
    }, ::asio::detached);

    // Run context in background thread
    std::thread ctx_thread([&ctx]() { ctx.run(); });

    // Wait for all to start
    while (!run_started.load() || protocols_started.load() < num_protocols) {
        std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(50ms);

    // Stop and measure time
    auto stop_start = std::chrono::steady_clock::now();
    session->stop(error::service_stopped);

    boost_code ignored;
    client.close(ignored);

    // Wait for completion
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((!run_completed.load() || protocols_completed.load() < num_protocols) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }

    auto stop_duration = std::chrono::steady_clock::now() - stop_start;
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stop_duration).count();

    ctx.stop();
    ctx_thread.join();

    REQUIRE(run_completed);
    REQUIRE(protocols_completed == num_protocols);

    INFO("Shutdown with " << num_protocols << " protocols took " << stop_ms << "ms");
    REQUIRE(stop_ms < 2000);
}

TEST_CASE("peer_session OLD pattern without check_interval is slow",
          "[peer_session][shutdown][check_interval][.][bug_demo]") {
    using namespace std::chrono_literals;
    using namespace ::asio::experimental::awaitable_operators;

    // This test is marked [.] so it's hidden by default - run with [bug_demo] tag
    // It demonstrates the BUG in the old code pattern
    // It is NOT expected to pass - it's here to document the bug

    ::asio::io_context ctx;
    auto settings = make_test_settings();

    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> run_started{false};
    std::atomic<bool> run_completed{false};
    std::atomic<bool> protocol_started{false};
    std::atomic<bool> protocol_completed{false};

    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        run_started = true;
        co_await session->run();
        run_completed = true;
    }, ::asio::detached);

    // OLD PATTERN: Uses long ping_interval directly, no short check_interval
    // This is the buggy pattern that takes 2 minutes to shutdown
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        while (!run_started.load()) {
            auto timer = ::asio::steady_timer(co_await ::asio::this_coro::executor, 1ms);
            co_await timer.async_wait(::asio::use_awaitable);
        }

        protocol_started = true;

        auto executor = co_await ::asio::this_coro::executor;

        // OLD PATTERN: Long ping_interval (15s for test, would be 2min in prod)
        // Without check_interval, this causes slow shutdown
        constexpr auto ping_interval = 15s;  // Use 15s for test, not 2min

        while (!session->stopped()) {
            ::asio::steady_timer ping_timer(executor, ping_interval);

            auto receive_op = [&]() -> ::asio::awaitable<void> {
                auto received = co_await session->receive();
        auto const ec = received ? error::success : received.error();
        raw_message msg = received ? std::move(*received) : raw_message{};
                co_return;
            };

            auto timer_op = [&]() -> ::asio::awaitable<void> {
                co_await ping_timer.async_wait(::asio::use_awaitable);
            };

            co_await (receive_op() || timer_op());

            if (session->stopped()) {
                break;
            }
        }

        protocol_completed = true;
    }, ::asio::detached);

    std::thread ctx_thread([&ctx]() { ctx.run(); });

    while (!run_started.load() || !protocol_started.load()) {
        std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(10ms);

    auto stop_start = std::chrono::steady_clock::now();
    {
        boost_code ignored;
        client.close(ignored);
    }
    std::this_thread::sleep_for(10ms);
    session->stop(error::service_stopped);

    // Wait with a short timeout - this will likely FAIL because old pattern is slow
    auto deadline = std::chrono::steady_clock::now() + 7s;
    while ((!run_completed.load() || !protocol_completed.load()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }

    auto stop_duration = std::chrono::steady_clock::now() - stop_start;
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stop_duration).count();

    // Force cleanup
    ctx.stop();
    ctx_thread.join();

    INFO("Shutdown took " << stop_ms << "ms");
    INFO("This test demonstrates the BUG - it should take ~15s (ping_interval)");
    INFO("If channel close works correctly, it would be fast. If not, it's slow.");

    // This assertion may or may not pass depending on whether channel close works
    // The test is here to demonstrate that the old pattern CAN be slow
    // We don't REQUIRE it to fail, but we document that it CAN be slow
    if (stop_ms >= 7000) {
        INFO("OLD PATTERN IS SLOW as expected - took " << stop_ms << "ms");
    } else {
        INFO("Channel close worked correctly this time - took " << stop_ms << "ms");
    }
}

// =============================================================================
// Regression (0xaudron report): an inbound `block` message carrying an
// overflowing script_len must be rejected by the real node download path
// without hanging the worker thread. Drives the actual
// `request_blocks_batch<sync_mode::fast>` (as a block_download_task does,
// block_tasks.cpp:225) over a real loopback socket, with the io_context on a
// dedicated thread so a re-regression is observed as a hang rather than
// hanging the test itself. build_message() supplies a valid checksum, so
// checksum validation is not what gates the payload.
// =============================================================================

// The 139-byte malicious `block` payload from the report (script_len wraps).
static data_chunk make_malicious_block_payload_net() {
    data_chunk p;
    p.insert(p.end(), 80, 0x00);   // block header
    p.push_back(0x01);             // tx_count = 1
    p.insert(p.end(), 4, 0x00);    // tx version
    p.push_back(0xFF);             // input_count varint prefix
    p.insert(p.end(), 8, 0xFF);    // input_count = 2^64 - 1
    p.insert(p.end(), 36, 0x00);   // prevout (32) + index (4)
    p.push_back(0xFF);             // script_len varint prefix
    p.push_back(0xCF);             // script_len = 0xFFFFFFFFFFFFFFCF
    p.insert(p.end(), 7, 0xFF);
    return p;
}

TEST_CASE("peer_session reports what it was stopped with", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    CHECK(session->stop_reason() == error::success);
    session->stop(error::peer_throttling);
    CHECK(session->stop_reason() == error::peer_throttling);

    // The first stop is the one that took effect.
    session->stop(error::channel_timeout);
    CHECK(session->stop_reason() == error::peer_throttling);
    ctx.poll();
}

TEST_CASE("peer_session stopped with no error reports an ordinary stop", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    session->stop(error::success);
    REQUIRE(session->stopped());
    CHECK(session->stop_reason() == error::channel_stopped);
    ctx.poll();
}

TEST_CASE("peer_session stopped with an empty code reports an ordinary stop", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    // No error, and not of Knuth's category either.
    session->stop(code{});
    REQUIRE(session->stopped());
    CHECK(session->stop_reason() == error::channel_stopped);
    ctx.poll();
}

TEST_CASE("peer_session stopped from several threads reports one reason to all", "[peer_session]") {
    for (int round = 0; round < 200; ++round) {
        ::asio::io_context ctx;
        auto settings = make_test_settings();
        auto [client, server] = make_connected_sockets(ctx);
        auto session = std::make_shared<peer_session>(std::move(server), settings);

        // Each thread stops with its own reason and reads what the session
        // reports once it is stopped: all must read the same, and never
        // success.
        std::array<code, 4> seen;
        std::array<error::error_code_t, 4> const offered{error::peer_throttling,
            error::channel_timeout, error::bad_stream, error::channel_stopped};
        // One more thread stops nothing: it waits to see the session stopped
        // and reads the reason at once, which must already be there.
        code observed;
        {
            std::vector<std::jthread> threads;
            threads.emplace_back([&] {
                while ( ! session->stopped()) {
                    std::this_thread::yield();
                }
                observed = session->stop_reason();
            });
            for (size_t i = 0; i < seen.size(); ++i) {
                threads.emplace_back([&, i] {
                    session->stop(offered[i]);
                    seen[i] = session->stop_reason();
                });
            }
        }
        for (auto const& reason : seen) {
            CHECK(reason != error::success);
            CHECK(reason == seen[0]);
        }
        CHECK(observed == seen[0]);
        ctx.poll();
    }
}

TEST_CASE("peer_session reports a stop code of another category as unknown", "[peer_session]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    // Its number is that of a Knuth code, which is what must not be reported.
    code const foreign = ::asio::error::eof;
    REQUIRE(foreign.value() != 0);
    session->stop(foreign);
    CHECK(session->stop_reason() == error::unknown);
    ctx.poll();
}

TEST_CASE("request_blocks_batch tells a peer that sent nothing from one that is slow",
          "[integration]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    // Nothing reads the socket and nothing answers: not one block arrives.
    std::optional<code> outcome;
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        std::vector<std::pair<uint32_t, hash_digest>> want{{1u, hash_digest{}}};
        auto r = co_await request_blocks_batch<sync_mode::fast>(*session, want, 1s);
        outcome = r ? code(error::success) : r.error();
    }, ::asio::detached);

    ctx.run_for(5s);
    REQUIRE(outcome);
    CHECK(*outcome == error::peer_throttling);
    session->stop();
    ctx.poll();
}

TEST_CASE("request_blocks_batch reports a peer that sent part of a batch as slow",
          "[integration]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);
    auto session = std::make_shared<peer_session>(std::move(server), settings);

    // Two blocks are asked for and one of them arrives.
    namespace chain = kth::domain::chain;
    chain::transaction const coinbase(1, 0,
        {chain::input(chain::output_point(null_hash, chain::point::null_index),
            chain::script(data_chunk{0x01, 0x01}, false), 0xffffffff)},
        {chain::output(50, chain::script(data_chunk{0x51}, false), std::nullopt)});
    chain::block const block(chain::header{1u, null_hash, null_hash, 0u, 0u, 0u}, {coinbase});
    auto const sent = chain::hash(block.header());
    REQUIRE(session->block_responses().try_send(raw_message{{}, kth::to_data_chunk(block)}));

    std::optional<code> outcome;
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        std::vector<std::pair<uint32_t, hash_digest>> want{{1u, sent}, {2u, hash_digest{0x02}}};
        auto r = co_await request_blocks_batch<sync_mode::fast>(*session, want, 1s);
        outcome = r ? code(error::success) : r.error();
    }, ::asio::detached);

    ctx.run_for(5s);
    REQUIRE(outcome);
    CHECK(*outcome == error::channel_timeout);
    session->stop();
    ctx.poll();
}

TEST_CASE("peer_session inbound block is rejected by request_blocks_batch without hanging",
          "[integration]") {
    ::asio::io_context ctx;
    auto settings = make_test_settings();
    auto [client, server] = make_connected_sockets(ctx);

    auto session = std::make_shared<peer_session>(std::move(server), settings);

    std::atomic<bool> batch_returned{false};
    std::atomic<bool> batch_errored{false};
    std::atomic<bool> block_routed{false};

    // (1) Real peer read loop: socket -> messages().
    ::asio::co_spawn(ctx, session->run(), ::asio::detached);

    // (2) Router replicating p2p_node.cpp:825-830: forward `block` command
    //     from messages() to the block_responses() channel.
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        for (;;) {
            auto received = co_await session->receive();
            if (!received) co_return;
            auto raw = std::move(*received);
            if (raw.heading.command() == domain::message::block::command) {
                block_routed.store(true, std::memory_order_release);
                auto ex = co_await ::asio::this_coro::executor;
                auto handed = co_await ::asio::experimental::make_select(
                    ::asio::experimental::send(session->block_responses(), std::move(raw))
                ).async_wait(ex, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
                (void)handed;
            }
        }
    }, ::asio::detached);

    // (3) The real node download function. The requested (height,hash) is a
    //     dummy; the malicious block is rejected during the parse regardless.
    ::asio::co_spawn(ctx, [&]() -> ::asio::awaitable<void> {
        std::vector<std::pair<uint32_t, hash_digest>> want{{1u, hash_digest{}}};
        auto r = co_await request_blocks_batch<sync_mode::fast>(*session, want, 60s);
        batch_errored.store( ! r.has_value(), std::memory_order_relaxed);
        batch_returned.store(true, std::memory_order_release);
    }, ::asio::detached);

    std::thread worker([&]{ ctx.run(); });

    auto const frame = build_message("block", make_malicious_block_payload_net(),
                                     settings.identifier);
    REQUIRE(frame.size() == 163);
    std::error_code write_ec;
    ::asio::write(client, ::asio::buffer(frame), write_ec);
    REQUIRE(!write_ec);

    auto const deadline = std::chrono::steady_clock::now() + 4s;
    while (!batch_returned.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(50ms);
    }

    bool const hung = !batch_returned.load(std::memory_order_acquire);
    if (hung) {
        worker.detach();
    } else {
        ctx.stop();
        worker.join();
    }

    REQUIRE(block_routed.load());
    REQUIRE( ! hung);
    REQUIRE(batch_errored.load(std::memory_order_relaxed));
}

#if defined(KTH_CURRENCY_BCH) && ! defined(KTH_BROWSER_NODE)
TEST_CASE("peer_session maximum payload follows the network, not the identifier", "[peer_session]") {
    kth::network::settings settings(kth::domain::config::network::scalenet);
    REQUIRE(kth::network::maximum_payload(settings) == kth::max_payload_size_scalenet);

    // A network of its own made from scalenet: another identifier and port.
    settings.identifier = 0x01020304;
    settings.inbound_port = 12345;
    REQUIRE(kth::network::maximum_payload(settings) == kth::max_payload_size_scalenet);
}
#endif
