// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "zmq_test_client.hpp"

#include <string>
#include <vector>

#include <asio/ip/address_v4.hpp>

using namespace kth;
using namespace kth::test::zmq;
using kth::node::zmq::topic;

namespace {

node::zmq_settings all_topics(std::string const& address = "tcp://127.0.0.1:0") {
    node::zmq_settings settings;
    settings.pubhashblock = address;
    settings.pubhashtx = address;
    settings.pubrawblock = address;
    settings.pubrawtx = address;
    return settings;
}

} // namespace

// The parts that hold no socket.

TEST_CASE("zmq subscriptions match topics by prefix, once per prefix", "[zmq publisher]") {
    node::zmq::subscriptions wanted({topic::hashblock, topic::hashtx, topic::rawtx});
    auto const change = [&](std::string_view prefix, bool subscribe) {
        auto const bytes = text(prefix);
        wanted.apply({subscribe, bytes});
    };
    CHECK_FALSE(wanted.wants(topic::hashblock));

    change("hash", true);
    CHECK(wanted.wants(topic::hashblock));
    CHECK(wanted.wants(topic::hashtx));
    CHECK_FALSE(wanted.wants(topic::rawtx));

    // A prefix held twice is held once: one cancellation removes it, as a
    // libzmq PUB socket does and a libzmq SUB socket expects.
    change("hash", true);
    change("hash", false);
    CHECK_FALSE(wanted.wants(topic::hashblock));
    CHECK_FALSE(wanted.wants(topic::hashtx));

    // The whole name, and the empty prefix, which matches every topic
    // published here and nothing else.
    change("rawtx", true);
    CHECK(wanted.wants(topic::rawtx));
    CHECK_FALSE(wanted.wants(topic::hashblock));
    change("", true);
    CHECK(wanted.wants(topic::hashblock));
    CHECK_FALSE(wanted.wants(topic::rawblock));
    change("", false);
    CHECK_FALSE(wanted.wants(topic::hashblock));
    CHECK(wanted.wants(topic::rawtx));

    // A prefix longer than the topic, or of a topic not published here,
    // matches nothing and is not kept: cancelling it changes nothing.
    change("rawtxx", true);
    change("rawblock", true);
    change("rawb", true);
    CHECK_FALSE(wanted.wants(topic::rawblock));
    change("rawtxx", false);
    CHECK(wanted.wants(topic::rawtx));
    // Cancelling what was never held changes nothing either.
    change("hashtx", false);
    CHECK(wanted.wants(topic::rawtx));
    change("rawtx", false);
    CHECK_FALSE(wanted.wants(topic::rawtx));
}

TEST_CASE("zmq outbox keeps its high water mark and drops what comes after", "[zmq publisher]") {
    node::zmq::outbox queue(2);
    auto const message = [](uint8_t value) {
        return std::make_shared<data_chunk const>(data_chunk{value});
    };
    CHECK(queue.pop() == nullptr);
    CHECK(queue.push(message(1)));
    CHECK(queue.push(message(2)));
    CHECK(queue.size() == 2);
    // The third is one over: dropped, and the two held stay.
    CHECK_FALSE(queue.push(message(3)));
    CHECK(queue.dropped() == 1);
    CHECK(queue.size() == 2);
    CHECK(*queue.pop() == data_chunk{1});
    // Room for one again.
    CHECK(queue.push(message(4)));
    CHECK_FALSE(queue.push(message(5)));
    CHECK(queue.dropped() == 2);
    CHECK(*queue.pop() == data_chunk{2});
    CHECK(*queue.pop() == data_chunk{4});
    CHECK(queue.pop() == nullptr);

    node::zmq::outbox single(1);
    CHECK(single.push(message(1)));
    CHECK_FALSE(single.push(message(2)));
    CHECK(single.dropped() == 1);
}

// The publisher, on sockets.

TEST_CASE("zmq publisher completes the handshake and sends what was subscribed", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto client = fixture.subscribe(fixture.port(), "hashblock", topic::hashblock);

    fixture.publisher->publish(topic::hashblock, data_chunk(32, 0xab));
    auto const message = fixture.receive(*client);
    CHECK(message.topic == "hashblock");
    CHECK(message.body == data_chunk(32, 0xab));
    CHECK(message.sequence == 0);
    fixture.stop();
}

TEST_CASE("zmq publisher closes a connection whose greeting it cannot serve", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();

    SECTION("another mechanism") {
        auto client = fixture.connect(fixture.port());
        fixture.write(*client, greeting(0, "CURVE"));
        REQUIRE_FALSE(fixture.read(*client, 64)->error);
        fixture.require_closed(*client);
    }
    SECTION("an older version") {
        auto client = fixture.connect(fixture.port());
        auto old = greeting();
        old[10] = 2;
        fixture.write(*client, old);
        REQUIRE_FALSE(fixture.read(*client, 64)->error);
        fixture.require_closed(*client);
    }
    SECTION("not a greeting") {
        auto client = fixture.connect(fixture.port());
        fixture.write(*client, data_chunk(64, 'G'));
        REQUIRE_FALSE(fixture.read(*client, 64)->error);
        fixture.require_closed(*client);
    }
    CHECK(fixture.wait_until([&] { return fixture.publisher->connected() == 0; }));
}

TEST_CASE("zmq publisher closes a peer that does not send READY of a subscriber", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto const begin = [&] {
        auto client = fixture.connect(fixture.port());
        fixture.write(*client, greeting());
        REQUIRE_FALSE(fixture.read(*client, 64)->error);
        REQUIRE(fixture.read(*client, pub_ready().size())->bytes == pub_ready());
        return client;
    };

    SECTION("a socket type PUB does not pair with gets ERROR first") {
        auto client = begin();
        fixture.write(*client, ready("DEALER"));
        auto const error = fixture.frame(*client);
        REQUIRE(error);
        CHECK(error->flags == 0x04);
        CHECK(error->body == join({{5}, text("ERROR"), {19}, text("invalid socket type")}));
        fixture.require_closed(*client);
    }
    SECTION("a message in place of READY") {
        auto client = begin();
        fixture.write(*client, subscription(""));
        fixture.require_closed(*client);
    }
    SECTION("another command in place of READY") {
        auto client = begin();
        // Valid subscriber metadata under another command name: only the
        // command check rejects it.
        fixture.write(*client, command("SUBSCRIBE", property("Socket-Type", text("SUB"))));
        fixture.require_closed(*client);
    }
    SECTION("READY without Socket-Type") {
        auto client = begin();
        fixture.write(*client, command("READY", property("Identity", {})));
        fixture.require_closed(*client);
    }
    SECTION("ERROR") {
        auto client = begin();
        fixture.write(*client, command("ERROR", join({{3}, text("bye")})));
        fixture.require_closed(*client);
    }
    CHECK(fixture.publisher->subscribers(topic::hashblock) == 0);
}

TEST_CASE("zmq publisher reads a READY up to its largest command", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    // READY is 6 octets, Socket-Type SUB 19 more and X-Pad's name and length
    // 10 more: the rest of the body is the pad.
    auto const padded = [](size_t body) {
        return property("X-Pad", data_chunk(body - 35, 'p'));
    };
    auto client = fixture.connect(fixture.port());
    fixture.write(*client, greeting());
    REQUIRE_FALSE(fixture.read(*client, 64)->error);
    REQUIRE(fixture.read(*client, pub_ready().size())->bytes == pub_ready());

    SECTION("a body of exactly the largest command") {
        auto const largest = ready("SUB", padded(node::zmq::publisher::max_command_size));
        REQUIRE(largest.size() == 9 + node::zmq::publisher::max_command_size);
        fixture.write(*client, largest);
        fixture.write(*client, subscription("hashtx"));
        REQUIRE(fixture.wait_until([&] { return fixture.publisher->subscribers(topic::hashtx) == 1; }));
    }
    SECTION("one octet more") {
        fixture.write(*client, ready("SUB", padded(node::zmq::publisher::max_command_size + 1)));
        fixture.require_closed(*client);
    }
}

TEST_CASE("zmq publisher skips oversized frames after the handshake", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto client = fixture.handshake(fixture.port());

    // A SUBSCRIBE too long to keep, and a long message: both read past, and
    // the subscription after them is the one that counts.
    auto const longest = std::string(node::zmq::publisher::max_command_size, 'h');
    fixture.write(*client, command("SUBSCRIBE", text(longest)));
    auto const big = join({{1}, text(longest)});
    fixture.write(*client, join({{0x02, 0, 0, 0, 0, 0, 1, 0, 1}, big}));
    fixture.write(*client, subscription("rawtx"));
    REQUIRE(fixture.wait_until([&] { return fixture.publisher->subscribers(topic::rawtx) == 1; }));
    CHECK(fixture.publisher->subscribers(topic::hashblock) == 0);
    CHECK(fixture.publisher->subscribers(topic::hashtx) == 0);
}

TEST_CASE("zmq publisher closes a connection that does not finish its handshake in time", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.publisher->handshake_timeout = std::chrono::milliseconds(100);
    fixture.start();
    auto client = fixture.connect(fixture.port());
    REQUIRE_FALSE(fixture.read(*client, 64)->error);
    fixture.require_closed(*client);
    CHECK(fixture.wait_until([&] { return fixture.publisher->connected() == 0; }));

    // One that completes it in time stays, past the deadline.
    auto stays = fixture.handshake(fixture.port());
    size_t slices = 0;
    (void)fixture.wait_until([&] { return ++slices > 40; });
    CHECK(fixture.publisher->connected() == 1);
}

TEST_CASE("zmq publisher filters by prefix and stops on cancel", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto const port = fixture.port();
    auto blocks = fixture.subscribe(port, "hashb", topic::hashblock);
    auto everything = fixture.subscribe(port, "", topic::rawtx);

    fixture.publisher->publish(topic::hashtx, data_chunk{1});
    fixture.publisher->publish(topic::hashblock, data_chunk{2});
    fixture.publisher->publish(topic::rawtx, data_chunk{3});

    // Each topic numbers its own messages.
    auto const first = fixture.receive(*blocks);
    CHECK(first.topic == "hashblock");
    CHECK(first.sequence == 0);
    auto const a = fixture.receive(*everything);
    auto const b = fixture.receive(*everything);
    auto const c = fixture.receive(*everything);
    CHECK(a.topic == "hashtx");
    CHECK(a.body == data_chunk{1});
    CHECK(a.sequence == 0);
    CHECK(b.topic == "hashblock");
    CHECK(b.sequence == 0);
    CHECK(c.topic == "rawtx");
    CHECK(c.sequence == 0);

    fixture.write(*blocks, subscription("hashb", false));
    REQUIRE(fixture.wait_until([&] { return fixture.publisher->subscribers(topic::hashblock) == 1; }));
    fixture.publisher->publish(topic::hashblock, data_chunk{4});
    auto const second = fixture.receive(*everything);
    CHECK(second.topic == "hashblock");
    CHECK(second.sequence == 1);

    // Nothing was queued for the cancelled one: what it gets next is from a
    // subscription made after.
    fixture.write(*blocks, subscription("hashtx"));
    REQUIRE(fixture.wait_until([&] { return fixture.publisher->subscribers(topic::hashtx) == 2; }));
    fixture.publisher->publish(topic::hashtx, data_chunk{5});
    auto const after = fixture.receive(*blocks);
    CHECK(after.topic == "hashtx");
    CHECK(after.sequence == 1);
    fixture.stop();
}

TEST_CASE("zmq publisher holds a repeated subscription once", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto client = fixture.subscribe(fixture.port(), "rawblock", topic::rawblock);
    fixture.write(*client, subscription("rawblock"));
    fixture.write(*client, subscription("rawblock", false));
    REQUIRE(fixture.wait_until([&] { return fixture.publisher->subscribers(topic::rawblock) == 0; }));
}

TEST_CASE("zmq publisher takes the SUBSCRIBE and CANCEL commands of ZMTP 3.1", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto client = fixture.handshake(fixture.port(), "XSUB", 1);
    fixture.write(*client, command("SUBSCRIBE", text("raw")));
    REQUIRE(fixture.wait_until([&] { return fixture.publisher->subscribers(topic::rawtx) == 1; }));
    CHECK(fixture.publisher->subscribers(topic::rawblock) == 1);
    CHECK(fixture.publisher->subscribers(topic::hashtx) == 0);

    fixture.publisher->publish(topic::rawblock, data_chunk(300, 7));
    auto const message = fixture.receive(*client);
    CHECK(message.topic == "rawblock");
    CHECK(message.body == data_chunk(300, 7));

    fixture.write(*client, command("CANCEL", text("raw")));
    REQUIRE(fixture.wait_until([&] { return fixture.publisher->subscribers(topic::rawtx) == 0; }));
    CHECK(fixture.publisher->subscribers(topic::rawblock) == 0);
}

TEST_CASE("zmq publisher answers PING with PONG", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto client = fixture.handshake(fixture.port());
    fixture.write(*client, command("PING", join({{0x00, 0x64}, text("beat")})));
    auto const pong = fixture.frame(*client);
    REQUIRE(pong);
    CHECK(pong->flags == 0x04);
    CHECK(pong->body == join({{4}, text("PONG"), text("beat")}));
}

TEST_CASE("zmq publisher numbers a topic's messages whoever receives them", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    // No one listens to the first three, as in BCHN, whose counter moves on
    // each message sent.
    for (uint8_t i = 0; i < 3; ++i) fixture.publisher->publish(topic::hashtx, data_chunk{i});
    auto client = fixture.subscribe(fixture.port(), "hashtx", topic::hashtx);
    fixture.publisher->publish(topic::hashtx, data_chunk{9});
    auto const message = fixture.receive(*client);
    CHECK(message.body == data_chunk{9});
    CHECK(message.sequence == 3);
}

TEST_CASE("zmq publisher sends a topic only where it has an address", "[zmq publisher]") {
    node::zmq_settings settings;
    settings.pubhashblock = "tcp://127.0.0.1:0";
    settings.pubhashtx = "tcp://*:0";
    publisher_fixture fixture(settings);
    fixture.start();
    REQUIRE(fixture.publisher->ports().size() == 2);
    auto blocks = fixture.subscribe(fixture.port(0), "", topic::hashblock);
    CHECK(fixture.publisher->subscribers(topic::hashtx) == 0);
    auto txs = fixture.subscribe(fixture.port(1), "", topic::hashtx);
    CHECK(fixture.publisher->subscribers(topic::hashblock) == 1);

    // rawtx has no address: nothing goes anywhere for it.
    fixture.publisher->publish(topic::rawtx, data_chunk{1});
    fixture.publisher->publish(topic::hashtx, data_chunk{2});
    fixture.publisher->publish(topic::hashblock, data_chunk{3});
    CHECK(fixture.receive(*txs).topic == "hashtx");
    CHECK(fixture.receive(*blocks).topic == "hashblock");
}

TEST_CASE("zmq publisher drops for a subscriber that does not read, and only for it", "[zmq publisher]") {
    // One address has one high water mark, so each topic on it gets 4.
    auto settings = all_topics();
    settings.pubhashblockhwm = 4;
    settings.pubhashtxhwm = 4;
    settings.pubrawblockhwm = 4;
    settings.pubrawtxhwm = 4;
    publisher_fixture fixture(settings);
    fixture.start();
    auto stalled = fixture.subscribe(fixture.port(), "rawblock", topic::rawblock);
    auto reader = fixture.subscribe(fixture.port(), "rawblock", topic::rawblock);

    // Far more than the socket buffers of a subscriber that reads nothing
    // hold, and its 4 queued. The reader takes each message before the next
    // is published, so it never has more than one queued, and gets them all
    // while the stalled one holds its queue full.
    constexpr uint32_t count = 64;
    for (uint32_t i = 0; i < count; ++i) {
        fixture.publisher->publish(topic::rawblock, data_chunk(1024 * 1024, uint8_t(i)));
        auto const message = fixture.receive(*reader);
        REQUIRE(message.sequence == i);
        REQUIRE(message.body.front() == uint8_t(i));
    }

    // Stopped, the publisher closes the stalled one, which reads what reached
    // it: in order, with a gap.
    fixture.stop();
    std::vector<uint32_t> sequences;
    for (;;) {
        auto const message = fixture.next(*stalled);
        if ( ! message) break;
        REQUIRE(message->body.size() == 1024 * 1024);
        sequences.push_back(message->sequence);
    }
    REQUIRE_FALSE(sequences.empty());
    CHECK(sequences.front() == 0);
    CHECK(sequences.size() < count);
    CHECK(std::ranges::is_sorted(sequences));
}

TEST_CASE("zmq publisher serves 64 connections on an address at once", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto const port = fixture.port();
    std::vector<std::shared_ptr<tcp::socket>> served;
    for (size_t i = 0; i < node::zmq::publisher::capacity; ++i) {
        served.push_back(fixture.handshake(port));
    }
    REQUIRE(fixture.publisher->connected() == 64);

    // The 65th waits in the listen backlog, not greeted.
    auto waiting = fixture.connect(port);
    size_t slices = 0;
    (void)fixture.wait_until([&] { return ++slices > 20; });
    CHECK(fixture.publisher->connected() == 64);

    // One leaves, and the one waiting is served.
    std::error_code ignored;
    served.front()->close(ignored);
    auto const greeted = fixture.read(*waiting, 64);
    REQUIRE_FALSE(greeted->error);
    CHECK(greeted->bytes[10] == 3);
    CHECK(fixture.wait_until([&] { return fixture.publisher->connected() == 64; }));
}

TEST_CASE("zmq publisher stops cleanly after more connections than its capacity have come and gone", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto const port = fixture.port();

    for (size_t i = 0; i < node::zmq::publisher::capacity + 10; ++i) {
        auto client = fixture.connect(port);
        auto const greeted = fixture.read(*client, 64);
        REQUIRE_FALSE(greeted->error);
        std::error_code ignored;
        client->close(ignored);
        REQUIRE(fixture.wait_until([&] { return fixture.publisher->connected() == 0; }));
    }
    fixture.stop();
}

TEST_CASE("zmq publisher closes a subscriber that sends ERROR after the handshake", "[zmq publisher]") {
    publisher_fixture fixture(all_topics());
    fixture.start();
    auto client = fixture.handshake(fixture.port());
    fixture.write(*client, command("ERROR", join({{3}, text("bye")})));
    fixture.require_closed(*client);
    CHECK(fixture.wait_until([&] { return fixture.publisher->connected() == 0; }));
}

TEST_CASE("zmq publisher reports an address it cannot bind", "[zmq publisher]") {
    ::asio::io_context io;
    tcp::acceptor occupied(io, {::asio::ip::address_v4::loopback(), 0});
    auto const port = occupied.local_endpoint().port();
    auto const address = "tcp://127.0.0.1:" + std::to_string(port);
    node::zmq_settings settings;
    settings.pubhashblock = address;
    auto planned = node::zmq::endpoints(settings);
    REQUIRE(planned);
    node::zmq::publisher publisher(std::move(*planned), io.get_executor());
    auto const bound = publisher.bind();
    REQUIRE_FALSE(bound);
    CHECK(bound.error().starts_with("Cannot publish ZeroMQ notifications on " + address + ": "));
}
