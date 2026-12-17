// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_TEST_ZMQ_TEST_CLIENT_HPP
#define KTH_NODE_TEST_ZMQ_TEST_CLIENT_HPP

#include <test_helpers.hpp>

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/address_v4.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>

#include <kth/node/zmq/notifications.hpp>
#include <kth/node/zmq/publisher.hpp>

// A subscriber written for the tests: the bytes a SUB socket sends and
// reads, spelled out from ZMTP 3.0 and 3.1 (rfc.zeromq.org spec 23 and 37)
// rather than taken from the publisher's own encoder. One io_context on the
// test thread runs the publisher and these sockets; every wait runs it in
// short slices up to a deadline, so a publisher that never answers fails the
// test instead of hanging it.

namespace kth::test::zmq {

using namespace std::chrono_literals;
using tcp = ::asio::ip::tcp;

inline data_chunk text(std::string_view value) {
    return data_chunk(value.begin(), value.end());
}

inline data_chunk join(std::initializer_list<data_chunk> parts) {
    data_chunk out;
    for (auto const& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

// A peer's greeting: signature, version 3.`minor`, `mechanism` padded to 20
// octets, as-server zero and the filler.
inline data_chunk greeting(uint8_t minor = 0, std::string_view mechanism = "NULL") {
    data_chunk out(64, 0);
    out[0] = 0xff;
    out[9] = 0x7f;
    out[10] = 3;
    out[11] = minor;
    std::copy(mechanism.begin(), mechanism.end(), out.begin() + 12);
    return out;
}

// A command frame, short or long by its size.
inline data_chunk command(std::string_view name, data_chunk const& data) {
    auto const body = join({{uint8_t(name.size())}, text(name), data});
    if (body.size() <= 255) return join({{0x04, uint8_t(body.size())}, body});
    data_chunk out{0x06};
    for (int shift = 56; shift >= 0; shift -= 8) out.push_back(uint8_t(uint64_t(body.size()) >> shift));
    return join({out, body});
}

// A metadata property: its name with a 1-octet length, its value with a
// 4-octet length in network order.
inline data_chunk property(std::string_view name, data_chunk const& value) {
    auto const size = uint32_t(value.size());
    return join({{uint8_t(name.size())}, text(name),
        {uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)}, value});
}

inline data_chunk ready(std::string_view socket_type, data_chunk const& more = {}) {
    return command("READY", join({property("Socket-Type", text(socket_type)), more}));
}

// The subscription message of ZMTP 3.0: 0x01 and the prefix, or 0x00 to
// cancel it.
inline data_chunk subscription(std::string_view prefix, bool subscribe = true) {
    auto const body = join({{uint8_t(subscribe ? 1 : 0)}, text(prefix)});
    return join({{0x00, uint8_t(body.size())}, body});
}

// What a PUB socket sends after its greeting.
inline data_chunk const& pub_ready() {
    static data_chunk const bytes = join({{0x04, 25, 5}, text("READY"), {11}, text("Socket-Type"),
        {0, 0, 0, 3}, text("PUB")});
    return bytes;
}

struct operation {
    bool done = false;
    std::error_code error;
    size_t size = 0;
    data_chunk bytes;
};

struct completion {
    bool done = false;
    std::exception_ptr error;
};

struct received_frame {
    uint8_t flags = 0;
    data_chunk body;
};

struct notification {
    std::string topic;
    data_chunk body;
    uint32_t sequence = 0;
};

struct publisher_fixture {
    ::asio::io_context io;
    std::shared_ptr<node::zmq::publisher> publisher;
    std::shared_ptr<completion> completed = std::make_shared<completion>();
    std::vector<std::shared_ptr<tcp::socket>> clients;
    bool running = false;

    explicit publisher_fixture(node::zmq_settings const& settings,
        blockchain::block_chain* chain = nullptr, node::mining::doorbell* changes = nullptr) {
        auto planned = node::zmq::endpoints(settings);
        REQUIRE(planned);
        publisher = std::make_shared<node::zmq::publisher>(std::move(*planned), io.get_executor(),
            chain, changes);
        auto const bound = publisher->bind();
        REQUIRE(bound);
    }

    ~publisher_fixture() {
        publisher->stop();
        for (auto const& client : clients) {
            std::error_code ignored;
            client->close(ignored);
        }
        if (running) (void)wait_until([&] { return completed->done; });
        io.stop();
    }

    template <typename Predicate>
    bool wait_until(Predicate predicate, std::chrono::seconds limit = 5s) {
        auto const deadline = std::chrono::steady_clock::now() + limit;
        while ( ! predicate() && std::chrono::steady_clock::now() < deadline) {
            io.restart();
            io.run_for(5ms);
        }
        return predicate();
    }

    void start() {
        running = true;
        ::asio::co_spawn(io, publisher->run(),
            [state = completed, keep_alive = publisher](std::exception_ptr error) {
                state->error = error;
                state->done = true;
            });
    }

    // The port the publisher reports, never one assumed by the test.
    uint16_t port(size_t index = 0) const {
        auto const ports = publisher->ports();
        REQUIRE(index < ports.size());
        REQUIRE(ports[index] != 0);
        return ports[index];
    }

    std::shared_ptr<tcp::socket> connect(uint16_t port) {
        auto client = std::make_shared<tcp::socket>(io);
        clients.push_back(client);
        auto state = std::make_shared<operation>();
        client->async_connect({::asio::ip::address_v4::loopback(), port},
            [state](std::error_code error) {
                state->error = error;
                state->done = true;
            });
        REQUIRE(wait_until([&] { return state->done; }));
        REQUIRE_FALSE(state->error);
        return client;
    }

    void write(tcp::socket& client, byte_span bytes) {
        auto state = std::make_shared<operation>();
        state->bytes.assign(bytes.begin(), bytes.end());
        ::asio::async_write(client, ::asio::buffer(state->bytes),
            [state](std::error_code error, size_t size) {
                state->error = error;
                state->size = size;
                state->done = true;
            });
        REQUIRE(wait_until([&] { return state->done; }));
        REQUIRE_FALSE(state->error);
        REQUIRE(state->size == bytes.size());
    }

    std::shared_ptr<operation> read(tcp::socket& client, size_t size) {
        auto state = std::make_shared<operation>();
        state->bytes.resize(size);
        ::asio::async_read(client, ::asio::buffer(state->bytes),
            [state](std::error_code error, size_t count) {
                state->error = error;
                state->size = count;
                state->done = true;
            });
        REQUIRE(wait_until([&] { return state->done; }));
        return state;
    }

    // The next frame, or an error once the connection ended.
    std::expected<received_frame, std::error_code> frame(tcp::socket& client) {
        auto const flags = read(client, 1);
        if (flags->error) return std::unexpected(flags->error);
        received_frame out{flags->bytes[0], {}};
        auto const size_bytes = read(client, (out.flags & 0x02) != 0 ? 8 : 1);
        if (size_bytes->error) return std::unexpected(size_bytes->error);
        uint64_t size = 0;
        for (auto const value : size_bytes->bytes) size = (size << 8) | value;
        if (size == 0) return out;
        auto const body = read(client, size_t(size));
        if (body->error) return std::unexpected(body->error);
        out.body = std::move(body->bytes);
        return out;
    }

    // The next notification: topic and body with MORE, then the sequence
    // number, four octets little-endian, without it.
    std::expected<notification, std::error_code> next(tcp::socket& client) {
        auto const topic = frame(client);
        if ( ! topic) return std::unexpected(topic.error());
        REQUIRE(topic->flags == 0x01);
        auto body = frame(client);
        if ( ! body) return std::unexpected(body.error());
        REQUIRE(body->flags == ((body->body.size() > 255) ? 0x03 : 0x01));
        auto const sequence = frame(client);
        if ( ! sequence) return std::unexpected(sequence.error());
        REQUIRE(sequence->flags == 0x00);
        REQUIRE(sequence->body.size() == 4);
        auto const& octets = sequence->body;
        return notification{std::string(topic->body.begin(), topic->body.end()), std::move(body->body),
            uint32_t(octets[0]) | uint32_t(octets[1]) << 8 | uint32_t(octets[2]) << 16
                | uint32_t(octets[3]) << 24};
    }

    notification receive(tcp::socket& client) {
        auto message = next(client);
        REQUIRE(message);
        return std::move(*message);
    }

    // Connect and complete the handshake as a socket of `type`, with a
    // greeting of version 3.`minor`.
    std::shared_ptr<tcp::socket> handshake(uint16_t port, std::string_view type = "SUB",
        uint8_t minor = 0) {
        auto client = connect(port);
        write(*client, greeting(minor));
        auto const theirs = read(*client, 64);
        REQUIRE_FALSE(theirs->error);
        REQUIRE(theirs->bytes == join({{0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0x7f, 3, 0}, text("NULL"),
            data_chunk(48, 0)}));
        write(*client, ready(type));
        auto const answer = read(*client, pub_ready().size());
        REQUIRE_FALSE(answer->error);
        REQUIRE(answer->bytes == pub_ready());
        return client;
    }

    // A subscriber to `prefix`, once the publisher holds the subscription.
    std::shared_ptr<tcp::socket> subscribe(uint16_t port, std::string_view prefix,
        node::zmq::topic watched) {
        auto client = handshake(port);
        auto const before = publisher->subscribers(watched);
        write(*client, subscription(prefix));
        REQUIRE(wait_until([&] { return publisher->subscribers(watched) == before + 1; }));
        return client;
    }

    void require_closed(tcp::socket& client) {
        auto const result = read(client, 1);
        REQUIRE(result->size == 0);
        REQUIRE(result->error == ::asio::error::eof);
    }

    void stop() {
        publisher->stop();
        REQUIRE(wait_until([&] { return completed->done; }));
        REQUIRE_FALSE(completed->error);
    }
};

} // namespace kth::test::zmq

#endif // KTH_NODE_TEST_ZMQ_TEST_CLIENT_HPP
