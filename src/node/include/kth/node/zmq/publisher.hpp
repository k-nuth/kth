// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_ZMQ_PUBLISHER_HPP
#define KTH_NODE_ZMQ_PUBLISHER_HPP

#include <kth/node/zmq/feature.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <string>
#include <vector>

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/strand.hpp>
#include <asio/experimental/concurrent_channel.hpp>

#include <kth/domain/chain/transaction.hpp>
#include <kth/domain/message/messages.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/node/mining/work_changes.hpp>
#include <kth/node/zmq/notifications.hpp>
#include <kth/node/zmq/zmtp.hpp>

// The ZeroMQ publisher: a ZMTP 3.0 PUB endpoint on each configured address,
// and the chain events it publishes there, as BCHN's -zmqpub<topic> options
// publish them. Like the JSON-RPC server and the Template Provider it runs on
// the node's executor, one coroutine per connection, and one strand owns every
// socket, queue and counter.

namespace kth::blockchain { struct block_chain; }

namespace kth::node::zmq {

// What one subscriber asked for, kept apart from its socket so the rules can
// be tested without one.
//
// A subscription matches the topics it is a prefix of; the empty one matches
// all. One connection subscribing to a prefix twice holds it once, and one
// cancellation removes it. That is libzmq's PUB socket, which keeps a set of
// connections for each prefix (src/generic_mtrie_impl.hpp, add and rm, at
// v4.3.5, 622fc6dd), and what a libzmq SUB socket counts on: it sends a
// cancellation only when the last of its own subscriptions to that prefix
// goes (src/xsub.cpp, xsend). ZMTP itself asks a publisher to count them
// (spec 23, "The Publish-Subscribe Pattern"); a publisher that did would keep
// sending a libzmq subscriber what it no longer wants.
//
// Only a prefix of a topic `published` here is kept. Any other matches
// nothing published here, so a subscriber cannot make the node hold more than
// those few prefixes, whatever it sends.
struct subscriptions {
    explicit subscriptions(std::vector<topic> published);

    void apply(zmtp::subscription const& value);

    [[nodiscard]]
    bool wants(topic kind) const;

private:
    std::vector<topic> published_;
    std::vector<std::string> prefixes_;
};

// The messages written to one subscriber next, at most its high water mark
// of them. Each message is shared by every subscriber it goes to, so a block
// published to many is held once.
//
// When the queue is full the new message is dropped for this subscriber, and
// counted, while the ones queued stay: what libzmq's PUB socket does when a
// subscriber reaches ZMQ_SNDHWM (doc/zmq_socket.txt, ZMQ_PUB, at v4.3.5). The
// subscriber sees the gap in the topic's sequence numbers.
struct outbox {
    using message = std::shared_ptr<data_chunk const>;

    explicit outbox(uint32_t hwm);

    // False, and counted, when the queue is full.
    bool push(message value);

    // The oldest message, or null when there is none.
    [[nodiscard]]
    message pop();

    [[nodiscard]]
    size_t size() const { return queue_.size(); }

    [[nodiscard]]
    uint64_t dropped() const { return dropped_; }

private:
    std::deque<message> queue_;
    uint32_t hwm_;
    uint64_t dropped_ = 0;
};

struct publisher {
    // The connections one address serves at once, as many as the JSON-RPC
    // server and the Template Provider serve. More wait in the listen backlog
    // until one ends.
    static constexpr size_t capacity = 64;

    // The largest command read from a subscriber. A READY carries
    // Socket-Type, and from libzmq also Identity and whatever properties a
    // user sets with ZMQ_METADATA; the commands read after it, SUBSCRIBE,
    // CANCEL and PING, are under 300 octets. A longer command ends the
    // handshake, and after it is skipped unread. A bound on what one peer can
    // make the node hold, not a ZMTP limit.
    static constexpr size_t max_command_size = 64 * 1024;

    // `chain` and `work_changes` are optional, as the JSON-RPC server's are.
    // Without them only publish() puts messages on the wire. With them the
    // publisher follows the chain: `work_changes` is its subscription to the
    // node's mining::work_changes, rung on every new tip.
    publisher(std::vector<endpoint> endpoints, ::asio::any_io_executor executor,
        blockchain::block_chain* chain = nullptr, mining::doorbell* work_changes = nullptr);
    ~publisher();

    publisher(publisher const&) = delete;
    publisher& operator=(publisher const&) = delete;

    // Listen on every endpoint. Called once, before run(). A node that cannot
    // does not start, as BCHN does not when it cannot bind a ZeroMQ address
    // (src/zmq/zmqpublishnotifier.cpp, CZMQAbstractPublishNotifier::Initialize,
    // at v29.2.0, 07576013).
    [[nodiscard]]
    std::expected<void, std::string> bind();

    // The port each endpoint listens on, in the order of the endpoints. The
    // one the system assigned for a port of zero.
    [[nodiscard]]
    std::vector<uint16_t> ports() const;

    // Serve subscribers, and follow the chain if given one, until stop().
    // Intended to be co_spawned after bind(). Returns once every connection
    // has ended.
    ::asio::awaitable<void> run();

    // A bounded stop message, from any thread, including before run() starts.
    void stop();

    // Send `body` as the next message of `kind` to every subscriber that
    // wants it. From any thread: it is queued on the strand that owns the
    // subscribers. Nothing is sent for a topic without an address. The chain
    // events use it; so do tests that need no chain.
    void publish(topic kind, data_chunk body);

    // How many connections done with their handshake want `kind` now, and
    // how many connections are open. Read on the strand that owns them: tests,
    // which run one thread, read them between runs of it.
    [[nodiscard]] size_t subscribers(topic kind) const;
    [[nodiscard]] size_t connected() const;
    // The tip the publisher last read from the chain, published or not: during
    // initial block download it reads each tip and publishes none. The same
    // strand rule.
    [[nodiscard]] hash_digest const& followed_tip() const { return tip_; }

    // How long a connection has to complete the ZMTP handshake: libzmq's
    // ZMQ_HANDSHAKE_IVL default (doc/zmq_setsockopt.txt, at v4.3.5). Tests
    // shorten it.
    std::chrono::steady_clock::duration handshake_timeout = std::chrono::seconds(30);

private:
    struct listener;
    struct connection;

    ::asio::awaitable<void> run_owned();
    ::asio::awaitable<void> serve(std::shared_ptr<connection> peer);
    ::asio::awaitable<bool> handshake(connection& peer);
    ::asio::awaitable<void> read_subscriptions(connection& peer);
    ::asio::awaitable<void> write_messages(connection& peer);

    // The chain events.
    ::asio::awaitable<void> follow_tip();
    ::asio::awaitable<void> follow_transactions();
    ::asio::awaitable<void> publish_tip(hash_digest const& previous, hash_digest const& tip);
    ::asio::awaitable<block_const_ptr> publish_block_transactions(hash_digest const& hash);
    void publish_transaction(domain::chain::transaction const& tx);

    void publish_owned(topic kind, byte_span body);
    // Whether a subscriber wants `kind` now. When none does, a topic's body
    // need not be built, but its sequence number still moves: skip().
    [[nodiscard]] bool wanted(topic kind) const;
    void skip(topic kind);
    [[nodiscard]] bool configured(topic kind) const;
    void close_owned();

    std::vector<endpoint> const endpoints_;
    blockchain::block_chain* const chain_;
    mining::doorbell* const work_changes_;
    ::asio::strand<::asio::any_io_executor> owner_;
    ::asio::experimental::concurrent_channel<void(std::error_code, int)> stop_requests_;

    // Owned by owner_ once run() starts.
    std::vector<std::unique_ptr<listener>> listeners_;
    std::vector<std::shared_ptr<connection>> connections_;
    // The subscription to the transactions the mempool admits, while
    // follow_transactions() runs.
    std::shared_ptr<::asio::experimental::concurrent_channel<void(std::error_code,
        transaction_const_ptr)>> transactions_;
    // BCHN's nSequence: one counter per topic, from zero, moved by every
    // message of the topic whether or not anyone receives it.
    std::array<uint32_t, topics.size()> sequence_{};
    // Closed by close_owned(): ends the chain events and the accept loops.
    mining::doorbell stopping_{1};
    bool stopped_ = false;
    // Out of initial block download, as BCHN's IsInitialBlockDownload once it
    // returns false: never back in.
    bool synchronized_ = false;
    hash_digest tip_ = null_hash;
};

} // namespace kth::node::zmq

#endif // KTH_NODE_ZMQ_PUBLISHER_HPP
