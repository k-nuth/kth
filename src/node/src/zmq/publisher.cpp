// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/zmq/publisher.hpp>

#include <algorithm>
#include <exception>
#include <optional>
#include <stop_token>
#include <string_view>
#include <utility>
#include <variant>

#include <asio/as_tuple.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/ip/address.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>
#include <kth/node/detail/scope_action.hpp>

namespace kth::node::zmq {

namespace {

using ::asio::ip::tcp;

constexpr auto null_index = database::header_index::null_index;

// The octets of a frame body read at a time when it is skipped.
constexpr size_t skip_chunk = 4096;

// The accept loop waits this long after a failed accept before it tries
// again, as the Template Provider's does.
constexpr auto accept_retry = std::chrono::milliseconds(100);

// A hash as BCHN sends it: in the order it is displayed, its 32 octets
// reversed (src/zmq/zmqpublishnotifier.cpp, NotifyBlock and
// NotifyTransaction of the hash notifiers, at v29.2.0, 07576013).
data_chunk displayed(hash_digest const& hash) {
    return data_chunk(hash.rbegin(), hash.rend());
}

std::string_view text(byte_span bytes) {
    return {reinterpret_cast<char const*>(bytes.data()), bytes.size()};
}

std::string topic_names(std::vector<topic> const& kinds) {
    std::string out;
    for (auto const kind : kinds) {
        if ( ! out.empty()) out += ", ";
        out += name(kind);
    }
    return out;
}

// A frame read from a subscriber.
struct frame {
    zmtp::frame_header header;
    // Empty when skipped.
    data_chunk body;
    // The body was longer than the reader keeps, and was read and dropped.
    bool skipped = false;
};

// The next frame, its body kept when it is at most `keep` octets, or why
// there is none: the connection ended or sent what ZMTP does not allow.
::asio::awaitable<std::expected<frame, std::string_view>> read_frame(tcp::socket& socket,
    size_t keep) {
    std::array<uint8_t, 9> header_bytes{};
    auto [flags_error, flags_size] = co_await ::asio::async_read(socket,
        ::asio::buffer(header_bytes.data(), 1), ::asio::as_tuple(::asio::use_awaitable));
    if (flags_error) co_return std::unexpected(std::string_view{"the connection ended"});
    auto const size = zmtp::header_size(header_bytes[0]);
    auto [size_error, size_size] = co_await ::asio::async_read(socket,
        ::asio::buffer(header_bytes.data() + 1, size - 1), ::asio::as_tuple(::asio::use_awaitable));
    if (size_error) co_return std::unexpected(std::string_view{"the connection ended"});
    auto const header = zmtp::read_header(byte_span{header_bytes.data(), size});
    if ( ! header) co_return std::unexpected(header.error());

    frame out{*header, {}, header->size > keep};
    if ( ! out.skipped) {
        out.body.resize(size_t(header->size));
        auto [body_error, body_size] = co_await ::asio::async_read(socket,
            ::asio::buffer(out.body), ::asio::as_tuple(::asio::use_awaitable));
        if (body_error) co_return std::unexpected(std::string_view{"the connection ended"});
        co_return out;
    }
    std::array<uint8_t, skip_chunk> dropped;
    for (auto left = header->size; left != 0;) {
        auto const step = size_t(std::min(left, uint64_t(dropped.size())));
        auto [skip_error, skip_size] = co_await ::asio::async_read(socket,
            ::asio::buffer(dropped.data(), step), ::asio::as_tuple(::asio::use_awaitable));
        if (skip_error) co_return std::unexpected(std::string_view{"the connection ended"});
        left -= step;
    }
    co_return out;
}

} // namespace

// subscriptions

subscriptions::subscriptions(std::vector<topic> published)
    : published_(std::move(published))
{}

void subscriptions::apply(zmtp::subscription const& value) {
    auto const prefix = text(value.prefix);
    auto const held = std::find(prefixes_.begin(), prefixes_.end(), prefix);
    if ( ! value.subscribe) {
        if (held != prefixes_.end()) prefixes_.erase(held);
        return;
    }
    if (held != prefixes_.end()) return;
    auto const useful = std::any_of(published_.begin(), published_.end(), [&](topic kind) {
        return name(kind).starts_with(prefix);
    });
    if (useful) prefixes_.emplace_back(prefix);
}

bool subscriptions::wants(topic kind) const {
    if (std::find(published_.begin(), published_.end(), kind) == published_.end()) return false;
    auto const topic_name = name(kind);
    return std::any_of(prefixes_.begin(), prefixes_.end(), [&](std::string const& prefix) {
        return topic_name.starts_with(prefix);
    });
}

// outbox

outbox::outbox(uint32_t hwm)
    : hwm_(hwm)
{}

bool outbox::push(message value) {
    if (queue_.size() >= hwm_) {
        ++dropped_;
        return false;
    }
    queue_.push_back(std::move(value));
    return true;
}

outbox::message outbox::pop() {
    if (queue_.empty()) return nullptr;
    auto value = std::move(queue_.front());
    queue_.pop_front();
    return value;
}

// publisher

struct publisher::listener {
    listener(endpoint const& at, tcp::acceptor socket)
        : where(at), acceptor(std::move(socket))
    {}

    endpoint const& where;
    tcp::acceptor acceptor;
    uint16_t port = 0;
    // Its connections being served, at most capacity.
    size_t open = 0;
    // Rung when one of its connections ends, for an accept loop waiting for
    // room.
    mining::doorbell room{1};
};

struct publisher::connection {
    connection(tcp::socket value, listener& from)
        : socket(std::move(value)), on(from), wanted(from.where.topics), queue(from.where.hwm)
    {}

    tcp::socket socket;
    listener& on;
    subscriptions wanted;
    outbox queue;
    // The PONG owed, sent before the next message. One at most: a PING
    // read before it is sent replaces it, as in libzmq.
    std::optional<data_chunk> pong;
    // Its handshake is done: from now on messages are queued for it.
    bool ready = false;
    bool drop_logged = false;
    // Rung when there is something to write.
    mining::doorbell wake{1};
    // Rung when the handshake is done.
    mining::doorbell greeted{1};
    // Closed when the connection ends: ends its writer and its deadline.
    mining::doorbell closed{1};
};

publisher::publisher(std::vector<endpoint> endpoints, ::asio::any_io_executor executor,
    blockchain::block_chain* chain, mining::doorbell* work_changes)
    : endpoints_(std::move(endpoints))
    , chain_(chain)
    , work_changes_(work_changes)
    , owner_(::asio::make_strand(executor))
    , stop_requests_(owner_, 1)
{}

publisher::~publisher() = default;

std::expected<void, std::string> publisher::bind() {
    for (auto const& where : endpoints_) {
        std::error_code ec;
        auto const address = ::asio::ip::make_address(where.host, ec);
        tcp::endpoint const local(address, where.port);
        auto& on = *listeners_.emplace_back(std::make_unique<listener>(where, tcp::acceptor(owner_)));
        if ( ! ec) on.acceptor.open(local.protocol(), ec);
        if ( ! ec) on.acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
        if ( ! ec) on.acceptor.bind(local, ec);
        if ( ! ec) on.acceptor.listen(tcp::socket::max_listen_connections, ec);
        tcp::endpoint bound;
        if ( ! ec) bound = on.acceptor.local_endpoint(ec);
        if (ec) {
            listeners_.clear();
            return std::unexpected(fmt::format("Cannot publish ZeroMQ notifications on {}: {}",
                where.address, ec.message()));
        }
        on.port = bound.port();
        spdlog::info("[zmq] Publishing {} on {} (port {})", topic_names(where.topics),
            where.address, on.port);
    }
    return {};
}

std::vector<uint16_t> publisher::ports() const {
    std::vector<uint16_t> out;
    for (auto const& on : listeners_) out.push_back(on->port);
    return out;
}

void publisher::stop() {
    (void)stop_requests_.try_send(std::error_code{}, 1);
}

void publisher::publish(topic kind, data_chunk body) {
    ::asio::post(owner_, [this, kind, body = std::move(body)] {
        if ( ! stopped_) publish_owned(kind, body);
    });
}

::asio::awaitable<void> publisher::run() {
    co_await ::asio::co_spawn(owner_, run_owned(), ::asio::use_awaitable);
}

bool publisher::configured(topic kind) const {
    return std::any_of(endpoints_.begin(), endpoints_.end(), [kind](endpoint const& where) {
        return std::find(where.topics.begin(), where.topics.end(), kind) != where.topics.end();
    });
}

bool publisher::wanted(topic kind) const {
    return subscribers(kind) != 0;
}

size_t publisher::subscribers(topic kind) const {
    return size_t(std::count_if(connections_.begin(), connections_.end(),
        [kind](std::shared_ptr<connection> const& peer) {
            return peer->ready && peer->wanted.wants(kind);
        }));
}

size_t publisher::connected() const {
    return connections_.size();
}

void publisher::skip(topic kind) {
    if (configured(kind)) ++sequence_[size_t(kind)];
}

void publisher::publish_owned(topic kind, byte_span body) {
    if ( ! configured(kind)) return;
    auto& sequence = sequence_[size_t(kind)];
    outbox::message message;
    for (auto const& peer : connections_) {
        if ( ! peer->ready || ! peer->wanted.wants(kind)) continue;
        if ( ! message) {
            message = std::make_shared<data_chunk const>(zmtp::message(name(kind), body, sequence));
        }
        if (peer->queue.push(message)) {
            (void)peer->wake.try_send(std::monostate{});
        } else if ( ! peer->drop_logged) {
            peer->drop_logged = true;
            spdlog::warn("[zmq] A subscriber on {} is not reading; dropping its messages "
                "beyond the {} queued", peer->on.where.address, peer->on.where.hwm);
        }
    }
    // BCHN moves it once the message is sent, whoever receives it.
    ++sequence;
}

void publisher::close_owned() {
    if (stopped_) return;
    stopped_ = true;
    stopping_.close();
    // Closing a channel does not wake an operation already waiting on it in
    // the pinned Asio; cancelling first does.
    if (transactions_) transactions_->cancel();
    std::error_code ignored;
    for (auto const& on : listeners_) on->acceptor.close(ignored);
    // Each reader then ends its connection.
    for (auto const& peer : connections_) peer->socket.close(ignored);
}

::asio::awaitable<void> publisher::run_owned() {
    using namespace ::asio::experimental;
    using namespace ::asio::experimental::awaitable_operators;

    // Signalled once every spawned accept loop and connection has ended after
    // stopped_ is set.
    channel<void(std::error_code)> drained(owner_, 1);
    size_t pending = 0;
    std::exception_ptr failure;
    auto finish_child = [&](std::exception_ptr error) {
        if (error && ! failure) failure = error;
        if (--pending == 0 && stopped_) {
            (void)drained.try_send(std::error_code{});
        }
    };

    auto admit = [&](listener& on, tcp::socket socket) {
        auto peer = std::make_shared<connection>(std::move(socket), on);
        connections_.push_back(peer);
        ++on.open;
        ++pending;
        try {
            ::asio::co_spawn(owner_, serve(peer), [&, peer](std::exception_ptr error) {
                std::error_code ignored;
                peer->socket.close(ignored);
                std::erase(connections_, peer);
                --peer->on.open;
                (void)peer->on.room.try_send(std::monostate{});
                if (peer->queue.dropped() != 0) {
                    spdlog::info("[zmq] A subscriber on {} left; {} messages were dropped for it",
                        peer->on.where.address, peer->queue.dropped());
                }
                finish_child(error);
            });
        } catch (...) {
            --pending;
            --on.open;
            std::erase(connections_, peer);
            throw;
        }
    };

    auto accept_on = [&](listener& on) -> ::asio::awaitable<void> {
        auto const executor = co_await ::asio::this_coro::executor;
        // In this order: a stop ends the wait even when there is room too.
        channel_select_options options;
        options.biased = true;
        while ( ! stopped_) {
            if (on.open == capacity) {
                auto completion = co_await make_select(
                    receive(stopping_),
                    receive(on.room)
                ).async_wait(executor, options, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
                auto const& [ec, selected] = completion;
                if (selected.index == 0) co_return;
                continue;
            }
            tcp::socket socket(owner_);
            auto [error] = co_await on.acceptor.async_accept(socket,
                ::asio::as_tuple(::asio::use_awaitable));
            if (error) {
                if (stopped_ || error == ::asio::error::operation_aborted) co_return;
                spdlog::warn("[zmq] Accepting a subscriber on {} failed: {}; retrying",
                    on.where.address, error.message());
                (void)co_await make_select(
                    receive(stopping_),
                    after(std::chrono::steady_clock::now() + accept_retry)
                ).async_wait(executor, options, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
                continue;
            }
            std::error_code ignored;
            if (stopped_) {
                socket.close(ignored);
                co_return;
            }
            // Bitcoin Core sets ZMQ_TCP_KEEPALIVE on its sockets
            // (src/zmq/zmqpublishnotifier.cpp, at v28.0): a subscriber gone
            // without closing its connection is found, and its queue freed.
            socket.set_option(tcp::socket::keep_alive(true), ignored);
            admit(on, std::move(socket));
        }
    };
    for (auto& on : listeners_) {
        ++pending;
        try {
            ::asio::co_spawn(owner_, accept_on(*on), [&](std::exception_ptr error) {
                // A listener that broke stops the publisher, which reports it.
                if (error) stop();
                finish_child(error);
            });
        } catch (...) {
            --pending;
            if ( ! failure) failure = std::current_exception();
            stop();
        }
    }

    auto receive_stop = [&]() -> ::asio::awaitable<void> {
        (void)co_await stop_requests_.async_receive(::asio::as_tuple(::asio::use_awaitable));
        spdlog::info("[zmq] Stop received; closing {} subscriber connections", connections_.size());
        close_owned();
    };
    try {
        co_await (receive_stop() && follow_tip() && follow_transactions());
    } catch (...) {
        if ( ! failure) failure = std::current_exception();
    }
    close_owned();
    co_await ::asio::this_coro::reset_cancellation_state(::asio::disable_cancellation());
    if (pending != 0) {
        (void)co_await drained.async_receive(::asio::as_tuple(::asio::use_awaitable));
    }
    spdlog::info("[zmq] Publisher stopped; all connections joined");
    if (failure) std::rethrow_exception(failure);
}

::asio::awaitable<void> publisher::serve(std::shared_ptr<connection> peer) {
    using namespace ::asio::experimental::awaitable_operators;
    auto& self = *peer;
    auto const end = [&self] {
        self.ready = false;
        std::error_code ignored;
        self.socket.close(ignored);
        self.closed.close();
    };
    auto session = [&]() -> ::asio::awaitable<void> {
        detail::scope_action finish(end, true);
        if ( ! co_await handshake(self)) co_return;
        self.ready = true;
        (void)self.greeted.try_send(std::monostate{});
        co_await read_subscriptions(self);
    };
    auto writer = [&]() -> ::asio::awaitable<void> {
        detail::scope_action finish(end, true);
        co_await write_messages(self);
    };
    auto deadline = [&]() -> ::asio::awaitable<void> {
        using namespace ::asio::experimental;
        auto const executor = co_await ::asio::this_coro::executor;
        auto completion = co_await make_select(
            receive(self.closed),
            receive(self.greeted),
            after(std::chrono::steady_clock::now() + handshake_timeout)
        ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto const& [ec, selected] = completion;
        if (selected.index == 2) {
            spdlog::debug("[zmq] Closing a connection on {} that did not complete its "
                "handshake in time", self.on.where.address);
            end();
        }
    };
    co_await (session() && writer() && deadline());
}

::asio::awaitable<bool> publisher::handshake(connection& peer) {
    auto const address = std::string_view{peer.on.where.address};
    auto const greeting = zmtp::greeting();
    auto [greeting_error, greeting_size] = co_await ::asio::async_write(peer.socket,
        ::asio::buffer(greeting), ::asio::as_tuple(::asio::use_awaitable));
    if (greeting_error) co_return false;

    std::array<uint8_t, zmtp::greeting_size> theirs{};
    auto [read_error, read_size] = co_await ::asio::async_read(peer.socket,
        ::asio::buffer(theirs), ::asio::as_tuple(::asio::use_awaitable));
    if (read_error) co_return false;
    if (auto const checked = zmtp::check_greeting(theirs); ! checked) {
        spdlog::debug("[zmq] Closing a connection on {}: it sent {}", address, checked.error());
        co_return false;
    }

    auto const ready = zmtp::ready("PUB");
    auto [ready_error, ready_size] = co_await ::asio::async_write(peer.socket,
        ::asio::buffer(ready), ::asio::as_tuple(::asio::use_awaitable));
    if (ready_error) co_return false;

    // The NULL mechanism's handshake is one READY each way (spec 23, "The
    // NULL Security Mechanism"). A peer that cannot go on sends ERROR.
    auto const received = co_await read_frame(peer.socket, max_command_size);
    if ( ! received) {
        spdlog::debug("[zmq] Closing a connection on {}: {}", address, received.error());
        co_return false;
    }
    if ( ! received->header.command() || received->skipped) {
        spdlog::debug("[zmq] Closing a connection on {}: it did not send READY", address);
        co_return false;
    }
    auto const command = zmtp::read_command(received->body);
    if ( ! command || command->name != "READY") {
        spdlog::debug("[zmq] Closing a connection on {}: it did not send READY", address);
        co_return false;
    }
    auto const type = zmtp::socket_type(command->data);
    if ( ! type) {
        spdlog::debug("[zmq] Closing a connection on {}: its READY has {}", address, type.error());
        co_return false;
    }
    if ( ! zmtp::subscriber(*type)) {
        // A socket type PUB does not pair with: send ERROR, then close.
        spdlog::debug("[zmq] Closing a connection on {}: a {} socket, not SUB or XSUB",
            address, *type);
        auto const refusal = zmtp::error("invalid socket type");
        (void)co_await ::asio::async_write(peer.socket, ::asio::buffer(refusal),
            ::asio::as_tuple(::asio::use_awaitable));
        co_return false;
    }
    co_return true;
}

::asio::awaitable<void> publisher::read_subscriptions(connection& peer) {
    for (;;) {
        auto const received = co_await read_frame(peer.socket, max_command_size);
        if ( ! received) {
            spdlog::debug("[zmq] A subscriber on {} left: {}", peer.on.where.address,
                received.error());
            co_return;
        }
        if (received->skipped) continue;
        if ( ! received->header.command()) {
            // Every message frame is read for a subscription, as libzmq
            // reads them (src/xpub.cpp, xread_activated).
            if (auto const change = zmtp::from_message(received->body)) {
                peer.wanted.apply(*change);
            }
            continue;
        }
        auto const command = zmtp::read_command(received->body);
        if ( ! command) {
            spdlog::debug("[zmq] Closing a connection on {}: {}", peer.on.where.address,
                command.error());
            co_return;
        }
        if (command->name == "ERROR") {
            spdlog::debug("[zmq] A subscriber on {} sent ERROR", peer.on.where.address);
            co_return;
        }
        if (auto pong = zmtp::pong(*command)) {
            peer.pong = std::move(*pong);
            (void)peer.wake.try_send(std::monostate{});
            continue;
        }
        if (auto const change = zmtp::from_command(*command)) {
            peer.wanted.apply(*change);
        }
        // Any other command is ignored.
    }
}

::asio::awaitable<void> publisher::write_messages(connection& peer) {
    using namespace ::asio::experimental;
    auto const executor = co_await ::asio::this_coro::executor;
    // In this order: a connection that ended stops the writer even when
    // there is something to write.
    channel_select_options options;
    options.biased = true;
    for (;;) {
        for (;;) {
            std::error_code failed;
            if (peer.pong) {
                auto const pong = std::move(*peer.pong);
                peer.pong.reset();
                auto [error, size] = co_await ::asio::async_write(peer.socket,
                    ::asio::buffer(pong), ::asio::as_tuple(::asio::use_awaitable));
                failed = error;
            } else if (auto const next = peer.queue.pop()) {
                auto [error, size] = co_await ::asio::async_write(peer.socket,
                    ::asio::buffer(*next), ::asio::as_tuple(::asio::use_awaitable));
                failed = error;
            } else {
                break;
            }
            if (failed) co_return;
        }
        auto completion = co_await make_select(
            receive(peer.closed),
            receive(peer.wake)
        ).async_wait(executor, options, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto const& [ec, selected] = completion;
        if (ec || selected.index == 0) co_return;
    }
}

// The chain events.

::asio::awaitable<void> publisher::follow_tip() {
    using namespace ::asio::experimental;
    if (chain_ == nullptr || work_changes_ == nullptr) co_return;
    auto const executor = co_await ::asio::this_coro::executor;
    // In this order: a stop ends it even when the work changed too.
    channel_select_options options;
    options.biased = true;
    auto const first = chain_->chain_view();
    tip_ = first ? first->tip_hash : null_hash;
    for (;;) {
        auto completion = co_await make_select(
            receive(stopping_),
            receive(*work_changes_)
        ).async_wait(executor, options, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto const& [ec, selected] = completion;
        if (ec || selected.index == 0) co_return;
        // The work changes with the mempool too; only a new tip is an event.
        auto const view = chain_->chain_view();
        if ( ! view || view->tip_hash == tip_) continue;
        // BCHN publishes no tip during initial block download
        // (src/zmq/zmqnotificationinterface.cpp, UpdatedBlockTip, at v29.2.0,
        // 07576013), and leaves it for good, as here.
        if ( ! synchronized_) {
            synchronized_ = chain_->synchronization(*view,
                chain_->headers().active_tip_height()).synchronized();
        }
        auto const previous = std::exchange(tip_, view->tip_hash);
        if (synchronized_) co_await publish_tip(previous, view->tip_hash);
    }
}

::asio::awaitable<void> publisher::publish_tip(hash_digest const& previous,
    hash_digest const& tip) {
    // The order of BCHN's validation interface: each block left, from the
    // old tip down, then each block joined, from the fork up, each with its
    // transactions (BlockDisconnected and BlockConnected), then the new tip
    // (UpdatedBlockTip).
    block_const_ptr tip_block;
    if (configured(topic::hashtx) || configured(topic::rawtx)) {
        auto const& headers = chain_->headers();
        auto const from = headers.find(previous);
        auto const to = headers.find(tip);
        auto const fork = from == null_index || to == null_index ? null_index
            : headers.find_fork(from, to);
        if (fork != null_index) {
            for (auto at = from; at != fork && at != null_index; at = headers.get_parent_index(at)) {
                (void)co_await publish_block_transactions(headers.get_hash(at));
                if (stopped_) co_return;
            }
            std::vector<hash_digest> joined;
            for (auto at = to; at != fork && at != null_index; at = headers.get_parent_index(at)) {
                joined.push_back(headers.get_hash(at));
            }
            for (auto it = joined.rbegin(); it != joined.rend(); ++it) {
                tip_block = co_await publish_block_transactions(*it);
                if (stopped_) co_return;
            }
        }
    }

    publish_owned(topic::hashblock, displayed(tip));
    if ( ! configured(topic::rawblock)) co_return;
    if ( ! wanted(topic::rawblock)) {
        skip(topic::rawblock);
        co_return;
    }
    if ( ! tip_block || tip_block->hash() != tip) {
        auto const fetched = co_await chain_->fetch_block(tip);
        if (stopped_) co_return;
        if ( ! fetched) {
            // BCHN stops publishing rawblock when it cannot read a block. The
            // message is skipped here instead, and its sequence number with
            // it, which tells a subscriber one is missing.
            spdlog::warn("[zmq] Cannot read block {} for rawblock: {}", encode_hash(tip),
                fetched.error().message());
            skip(topic::rawblock);
            co_return;
        }
        tip_block = fetched->first;
    }
    domain::chain::block const& block = *tip_block;
    publish_owned(topic::rawblock, to_data_chunk(block));
}

::asio::awaitable<block_const_ptr> publisher::publish_block_transactions(hash_digest const& hash) {
    auto const fetched = co_await chain_->fetch_block(hash);
    if (stopped_) co_return nullptr;
    if ( ! fetched) {
        spdlog::warn("[zmq] Cannot read block {} to publish its transactions: {}",
            encode_hash(hash), fetched.error().message());
        co_return nullptr;
    }
    for (auto const& tx : fetched->first->transactions()) {
        publish_transaction(tx);
    }
    co_return fetched->first;
}

void publisher::publish_transaction(domain::chain::transaction const& tx) {
    publish_owned(topic::hashtx, displayed(tx.hash()));
    if ( ! configured(topic::rawtx)) return;
    if ( ! wanted(topic::rawtx)) {
        skip(topic::rawtx);
        return;
    }
    publish_owned(topic::rawtx, to_data_chunk(tx, true));
}

::asio::awaitable<void> publisher::follow_transactions() {
    if (chain_ == nullptr || ( ! configured(topic::hashtx) && ! configured(topic::rawtx))) {
        co_return;
    }
    if (stopped_) co_return;
    // Each transaction the mempool admits (BCHN's TransactionAddedToMempool).
    transactions_ = chain_->subscribe_transaction();
    if ( ! transactions_) co_return;
    detail::scope_action unsubscribe([this] () noexcept {
        chain_->unsubscribe_transaction(transactions_);
    }, true);
    for (;;) {
        auto [ec, tx] = co_await transactions_->async_receive(
            ::asio::as_tuple(::asio::use_awaitable));
        if (ec || stopped_) co_return;
        domain::chain::transaction const& value = *tx;
        publish_transaction(value);
    }
}

} // namespace kth::node::zmq
