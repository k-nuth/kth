// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sv2/template_provider.hpp>

#include <array>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stop_token>
#include <boost/unordered/unordered_flat_set.hpp>
#include <utility>

#include <asio/as_tuple.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/ip/address.hpp>
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include <spdlog/spdlog.h>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain/chain/compact.hpp>
#include <kth/domain/machine/operation.hpp>
#include <kth/infrastructure/machine/number.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/node/detail/scope_action.hpp>
#include <kth/node/mining/block_submit.hpp>
#include <kth/node/sv2/connection.hpp>

namespace kth::node::sv2 {

namespace {

// The only protocol version defined so far (sv2-spec 3.6.1).
constexpr uint16_t protocol_version = 2;

template <typename Message>
data_chunk frame(Message const& message) {
    auto const payload = to_data_chunk(message);
    auto bytes = to_data_chunk(message_header{0, Message::message_type,
        static_cast<uint32_t>(payload.size())});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

// A payload is valid only if it is exactly one message, with no bytes left.
template <typename Message>
std::optional<Message> parse(byte_span payload) {
    byte_reader source(payload);
    auto message = Message::from_data(source);
    if ( ! message || ! source.is_exhausted()) {
        return std::nullopt;
    }
    return std::move(*message);
}

hash_digest merkle_parent(hash_digest const& left, hash_digest const& right) {
    return bitcoin_hash(build_chunk({left, right}));
}

std::vector<hash_digest> coinbase_merkle_path(std::vector<transaction_const_ptr> const& txs) {
    // The unknown coinbase occupies index zero. Its hash does not affect any
    // sibling on its branch, so a placeholder gives the same path.
    std::vector<hash_digest> hashes{null_hash};
    for (auto const& tx : txs) hashes.push_back(tx->hash());
    std::vector<hash_digest> path;
    while (hashes.size() > 1) {
        if (hashes.size() % 2 != 0) hashes.push_back(hashes.back());
        path.push_back(hashes[1]);
        auto const pairs = hashes.size() / 2;
        for (size_t i = 0; i < pairs; ++i) {
            hashes[i] = merkle_parent(hashes[2 * i], hashes[2 * i + 1]);
        }
        hashes.resize(pairs);
    }
    return path;
}

template <typename Entries>
auto find_entry(Entries& entries, uint64_t id) {
    auto const it = std::find_if(entries.begin(), entries.end(),
        [id](auto const& item) { return item.id == id; });
    return it == entries.end() ? nullptr : &*it;
}

} // namespace

void template_provider_session::set_tip(hash_digest const& previous, size_t height) {
    if (previous_ && *previous_ != previous) {
        work_current_ = false;
        stale_through_ = next_id_ - 1;
        // A block found on the replaced tip's work still competes with the
        // new tip when it would stand at the new tip's height (sv2-spec 7).
        // That is so only when the tip is one block above the one this work
        // was built on, whatever tips the chain went through in between: a
        // chain that moved further, or back and up again to the same height,
        // has left this work behind. Work from any earlier tip is dropped.
        auto held = std::exchange(templates_, {});
        if (height == tip_height_ + 1) {
            replaced_ = std::move(held);
        } else {
            replaced_.clear();
        }
    }
    previous_ = previous;
    tip_height_ = height;
}

template_provider_session::entry*
template_provider_session::find_template(uint64_t id) {
    return find_entry(templates_, id);
}

template_provider_session::entry const*
template_provider_session::find_solvable(uint64_t id) const {
    auto const* item = find_entry(templates_, id);
    return item ? item : find_entry(replaced_, id);
}

bool template_provider_session::stale(uint64_t id) const {
    return id != 0 && id <= stale_through_;
}

template_provider_session::result
template_provider_session::set_template(blockchain::mining_template value) {
    return publish(std::move(value), true);
}

template_provider_session::result
template_provider_session::set_coinbase_only_template(blockchain::mining_template value) {
    // A client that already mines this tip's coinbase-only template is owed
    // the full one only: another SetNewPrevHash would restart its work.
    if (awaits_full_template_for(value.previous_block_hash)) return {};
    auto result = publish(std::move(value), true);
    awaiting_full_ = ! result.close;
    return result;
}

template_provider_session::result
template_provider_session::update_template(blockchain::mining_template value) {
    if ( ! holds_work_for(value.previous_block_hash)) {
        return publish(std::move(value), true);
    }
    // The client mines this tip with the nBits it was sent; a solution is
    // judged with the same.
    value.bits = active_bits_;
    return publish(std::move(value), false);
}

template_provider_session::result
template_provider_session::publish(blockchain::mining_template value, bool activate) {
    if (state_ != state::ready || ! constraints_) return close();

    auto const size_reserve = coinbase_fixed_reserve
        + uint64_t{constraints_->coinbase_output_max_additional_size};
    auto const target = domain::chain::compact::from_compact(value.bits);
    auto const height = infrastructure::machine::number::from_int(
        static_cast<int64_t>(value.height));
    if (size_reserve > value.size_limit
        || constraints_->coinbase_output_max_additional_sigops > value.sigchecks_limit
        || ! target || ! height) {
        spdlog::warn("[sv2] Cannot provide a template within the client's coinbase constraints");
        return close();
    }

    new_template message;
    message.template_id = next_id_;
    message.future_template = activate;
    message.version = value.version;
    message.coinbase_tx_version = 1;
    message.coinbase_prefix = domain::machine::operation(height->data()).to_data();
    message.coinbase_tx_input_sequence = 0xffffffffu;
    message.coinbase_tx_value_remaining = value.coinbase_value;
    message.coinbase_tx_locktime = 0;
    message.merkle_path = coinbase_merkle_path(value.selection.txs);

    if (message.coinbase_prefix.size() > 8) {
        spdlog::warn("[sv2] Template coinbase prefix exceeds 8 bytes");
        return close();
    }

    // BCH blocks may exceed the frame or transaction-count limits of
    // RequestTransactionData.Success. Such work is still sent: a client that
    // mines the merkle path never asks for the transactions, and a request
    // for them is refused.
    uint64_t data_size = 8 + 2 + 2;
    for (auto const& tx : value.selection.txs) {
        domain::chain::transaction const& transaction = *tx;
        data_size += 3 + transaction.serialized_size(true);
    }
    bool const too_large = data_size > u24_max || value.selection.txs.size() > 0xffffu;

    hash_digest target_bytes{};
    auto big = target->big();
    for (auto& byte : target_bytes) {
        byte = static_cast<uint8_t>(big & 0xffu);
        big >>= 8;
    }
    auto bytes = frame(message);
    if (activate) {
        auto const activation = frame(set_new_prev_hash{message.template_id,
            value.previous_block_hash, value.current_time, value.bits, target_bytes});
        bytes.insert(bytes.end(), activation.begin(), activation.end());
        set_tip(value.previous_block_hash, value.height == 0 ? 0 : size_t(value.height) - 1);
        active_bits_ = value.bits;
    }
    templates_.push_back({next_id_++, std::move(value), std::move(message.merkle_path), too_large, false});
    if (templates_.size() > max_templates) templates_.pop_front();
    work_current_ = true;
    awaiting_full_ = false;
    return {std::move(bytes), false};
}

template_provider_session::result template_provider_session::close() {
    state_ = state::closed;
    return {{}, true};
}

template_provider_session::result template_provider_session::process(
    message_header const& header, byte_span payload) {
    if (state_ == state::closed || header.msg_length > max_payload_size
        || header.msg_length != payload.size()) {
        return close();
    }

    // SetupConnection must be the client's first message (sv2-spec 3.6.1).
    if (state_ == state::awaiting_setup) {
        if (header.extension_type != 0 || header.msg_type != setup_connection::message_type) {
            return close();
        }
        auto const setup = parse<setup_connection>(payload);
        if ( ! setup) {
            return close();
        }

        setup_connection_error error;
        if (setup->protocol != setup_connection::protocol_template_distribution) {
            error.error_code = "unsupported-protocol";
        } else if (setup->min_version > protocol_version || setup->max_version < protocol_version) {
            error.error_code = "protocol-version-mismatch";
        } else if (setup->flags != 0) {
            // No Template Distribution flags are defined (sv2-spec 7.1), so
            // every flag the client requires is one this server lacks.
            error.flags = setup->flags;
            error.error_code = "unsupported-feature-flags";
        }
        if ( ! error.error_code.empty()) {
            state_ = state::closed;
            return {frame(error), true};
        }
        state_ = state::ready;
        return {frame(setup_connection_success{protocol_version, 0}), false};
    }

    // Messages of an extension this server does not implement are discarded
    // (sv2-spec 3.2.1). Template Distribution messages never set channel_msg,
    // so on extension 0 that bit marks a malformed frame.
    if (header.extension() != 0) {
        return {};
    }
    if (header.channel_msg()) {
        return close();
    }

    // The client must send its constraints right after setup (sv2-spec 07):
    // every template sent to it depends on them.
    if ( ! constraints_ && header.msg_type != coinbase_output_constraints::message_type) {
        return close();
    }

    switch (header.msg_type) {
        case coinbase_output_constraints::message_type: {
            auto const constraints = parse<coinbase_output_constraints>(payload);
            if ( ! constraints) {
                return close();
            }
            // The same constraints again change nothing: the work this
            // client holds already leaves that room.
            if (constraints_
                    && constraints_->coinbase_output_max_additional_size
                        == constraints->coinbase_output_max_additional_size
                    && constraints_->coinbase_output_max_additional_sigops
                        == constraints->coinbase_output_max_additional_sigops) {
                return {};
            }
            constraints_ = *constraints;
            // The work sent so far leaves the room the old constraints asked for.
            work_current_ = false;
            return {{}, false, true};
        }
        case request_transaction_data::message_type: {
            auto const request = parse<request_transaction_data>(payload);
            if ( ! request) {
                return close();
            }
            auto* item = find_template(request->template_id);
            if ( ! item) {
                return {frame(request_transaction_data_error{request->template_id,
                    stale(request->template_id) ? "stale-template-id" : "template-id-not-found"}), false};
            }
            if (item->too_large) {
                // Once per template, however often a client asks for it.
                if ( ! item->refusal_logged) {
                    item->refusal_logged = true;
                    spdlog::warn("[sv2] Refusing transaction data for template {}: too large "
                        "for RequestTransactionData.Success", item->id);
                }
                return {frame(request_transaction_data_error{item->id, "template-too-large"}), false};
            }
            request_transaction_data_success reply;
            reply.template_id = item->id;
            for (auto const& tx : item->value.selection.txs) {
                domain::chain::transaction const& transaction = *tx;
                reply.transaction_list.push_back(to_data_chunk(transaction, true));
            }
            return {frame(reply), false};
        }
        case submit_solution::message_type: {
            auto const solution = parse<submit_solution>(payload);
            if ( ! solution) {
                return close();
            }
            auto const* item = find_solvable(solution->template_id);
            if ( ! item) {
                spdlog::debug("[sv2] Ignoring a solution for {} template {}",
                    stale(solution->template_id) ? "stale" : "unknown", solution->template_id);
                return {};
            }
            auto const coinbase = parse<domain::chain::transaction>(solution->coinbase_tx);
            if ( ! coinbase) {
                spdlog::debug("[sv2] Ignoring an undecodable coinbase for template {}", item->id);
                return {};
            }
            auto root = coinbase->hash();
            for (auto const& sibling : item->merkle_path) root = merkle_parent(root, sibling);
            domain::chain::header const solved(solution->version,
                item->value.previous_block_hash, root, solution->header_timestamp,
                item->value.bits, solution->header_nonce);
            result out;
            out.solution = std::make_shared<domain::message::block>(
                mining::assemble_block(solved, *coinbase, item->value.selection.txs));
            return out;
        }
        default:
            // A message only a server sends, or one the protocol does not define.
            return close();
    }
}

template_provider::template_provider(sv2_settings const& settings,
    ::asio::any_io_executor executor, blockchain::block_chain& chain,
    mining::doorbell& work_changes)
    : settings_(settings)
    , chain_(chain)
    , owner_(::asio::make_strand(executor))
    , stop_requests_(owner_, 1)
    , listening_(owner_, 1)
    , work_changes_(work_changes)
{}

::asio::awaitable<void> template_provider::serve_connection(::asio::ip::tcp::socket& socket,
    mining::doorbell& closed) {
    using namespace ::asio::experimental::awaitable_operators;

    template_provider_session session;

    enum class event_kind { frame, tip, end };
    struct event {
        event_kind kind = event_kind::end;
        message_header header;
        data_chunk payload;
    };
    // Only dispatch touches session state or writes to the socket. Producers
    // queue complete frames and tip wake-ups, so a tip cannot cancel a partial
    // read or interleave its messages with a transaction-data response.
    ::asio::experimental::channel<void(std::error_code, event)> inbox(owner_, 8);
    // Closing a channel does not wake an operation already waiting on it in
    // the pinned Asio; cancelling first does.
    auto const end_inputs = [&] {
        std::error_code ignored;
        socket.close(ignored);
        inbox.cancel();
        inbox.close();
        closed.close();
    };
    detail::scope_action cleanup(end_inputs, true);

    // Rung by dispatch once the client has sent its coinbase constraints:
    // from then on it is a client waiting for work, for as long as it likes.
    mining::doorbell set_up{1};
    auto await_setup = [&]() -> ::asio::awaitable<void> {
        using namespace ::asio::experimental;
        auto const executor = co_await ::asio::this_coro::executor;
        auto completion = co_await make_select(
            receive(closed),
            receive(set_up),
            after(std::chrono::steady_clock::now() + setup_timeout)
        ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto const& [ec, selected] = completion;
        if (selected.index == 2) {
            spdlog::debug("[sv2] Closing a connection that did not complete its setup in time");
            end_inputs();
        }
    };

    auto read_frames = [&]() -> ::asio::awaitable<void> {
        std::array<uint8_t, message_header::size> header_bytes{};
        for (;;) {
            auto [header_error, header_size] = co_await ::asio::async_read(socket,
                ::asio::buffer(header_bytes), ::asio::as_tuple(::asio::use_awaitable));
            if (header_error) break;
            auto const header = from_data_chunk<message_header>(header_bytes);
            if ( ! header || header->msg_length > template_provider_session::max_payload_size) break;

            data_chunk payload(header->msg_length);
            auto [payload_error, payload_size] = co_await ::asio::async_read(socket,
                ::asio::buffer(payload), ::asio::as_tuple(::asio::use_awaitable));
            if (payload_error) break;
            auto [error] = co_await inbox.async_send(std::error_code{},
                event{event_kind::frame, *header, std::move(payload)},
                ::asio::as_tuple(::asio::use_awaitable));
            if (error) co_return;
        }
        // EOF follows the already queued frames. A client can half-close its
        // send side and still receive the answer to its last request.
        (void)co_await inbox.async_send(std::error_code{}, event{},
            ::asio::as_tuple(::asio::use_awaitable));
    };
    auto receive_tips = [&]() -> ::asio::awaitable<void> {
        using namespace ::asio::experimental;
        auto const executor = co_await ::asio::this_coro::executor;
        // In this order: a connection that is gone ends the wait even when
        // the work changed too.
        channel_select_options options;
        options.biased = true;
        for (;;) {
            // Taken before the tip is read, so a change after that read
            // finds it.
            auto const watched = work_.watch();
            auto const view = chain_.chain_view();
            if ( ! view || ! session.has_work_for(view->tip_hash)) {
                // The mining work changes with the mempool too; only another
                // tip, or a tip this client has no template for, is passed on.
                // Read from the session, which dispatch alone changes: a tip
                // the chain left and came back to is one it has no work for.
                auto [send_error] = co_await inbox.async_send(std::error_code{},
                    event{event_kind::tip, {}, {}}, ::asio::as_tuple(::asio::use_awaitable));
                if (send_error) co_return;
            }
            auto completion = co_await make_select(
                receive(closed),
                receive(*watched)
            ).async_wait(executor, options, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            auto const& [ec, selected] = completion;
            if (selected.index == 0) co_return;
        }
    };
    auto next_template = [&]() -> ::asio::awaitable<template_provider_session::result> {
        auto const& constraints = *session.constraints();
        auto value = co_await chain_.fetch_mining_template(blockchain::coinbase_reserve{
            template_provider_session::coinbase_fixed_reserve
                + uint64_t{constraints.coinbase_output_max_additional_size},
            constraints.coinbase_output_max_additional_sigops});
        if ( ! value) {
            // A node that has a new header but not yet its block, or is in a
            // chain transition, has no template for a moment; the tip wake-up
            // sent once the block connects asks again. The client is kept: a
            // stopping node stops this provider, which ends the connection.
            spdlog::info("[sv2] No template yet ({}); waiting for the next tip",
                value.error().message());
            co_return template_provider_session::result{};
        }
        // A selection for the tip this client already has work for follows
        // the SetNewPrevHash sent for it; any other starts new work.
        co_return session.update_template(std::move(*value));
    };
    // Work on a new tip before the mempool is read: the coinbase alone, from
    // the published chain state, so its SetNewPrevHash leaves as soon as the
    // block connects. The full template comes next as a NewTemplate for the
    // same tip (sv2-spec 07). A refusal sends nothing; the full fetch after
    // it is refused for the same reason and logs it.
    auto coinbase_only_template = [&]() -> template_provider_session::result {
        auto value = chain_.coinbase_only_mining_template();
        if ( ! value) {
            return {};
        }
        return session.set_coinbase_only_template(std::move(*value));
    };
    auto write = [&](data_chunk const& response) -> ::asio::awaitable<bool> {
        if (response.empty()) co_return true;
        auto [write_error, written] = co_await ::asio::async_write(socket,
            ::asio::buffer(response), ::asio::as_tuple(::asio::use_awaitable));
        co_return ! write_error;
    };
    auto dispatch = [&]() -> ::asio::awaitable<void> {
        // Close both producers even when parsing, allocation or a chain call
        // throws. The group below joins them before any captured locals go.
        detail::scope_action finish(end_inputs, true);
        for (;;) {
            auto [error, input] = co_await inbox.async_receive(
                ::asio::as_tuple(::asio::use_awaitable));
            if (error || input.kind == event_kind::end) co_return;
            auto const view = chain_.chain_view();
            if (view) session.set_tip(view->tip_hash, view->connected_tip_height);

            template_provider_session::result result;
            if (input.kind == event_kind::tip) {
                if ( ! session.constraints() || (view && session.has_work_for(view->tip_hash))) continue;
                auto const first = coinbase_only_template();
                if ( ! co_await write(first.response) || first.close) co_return;
                result = co_await next_template();
            } else {
                result = session.process(input.header, input.payload);
                // Before anything is awaited for this client: the time a
                // template or its write takes is not the client's.
                if (session.constraints()) (void)set_up.try_send(std::monostate{});
                // The session counts the tip as one this client has no work
                // for until work for the new constraints is sent.
                if (result.constraints_changed) result = co_await next_template();
            }
            if ( ! co_await write(result.response)) co_return;
            if (result.close) co_return;
            if (result.solution) {
                // A local block, admitted through the sync pipeline as a
                // submitblock is: the answer comes once it is refused or
                // connected.
                auto const submitted = co_await chain_.submit_block(result.solution);
                spdlog::info("[sv2] Submitted block {}: {}{}", encode_hash(result.solution->hash()),
                    submitted.error ? submitted.error.message() : "accepted",
                    submitted.duplicate ? " (a duplicate)" : "");
            }
        }
    };
    co_await (read_frames() && receive_tips() && dispatch() && await_setup());
}

void template_provider::stop() {
    // Startup may have a waiter even if run() will never be entered.
    // This channel is concurrent; socket shutdown still belongs to owner_.
    listening_.close();
    (void)stop_requests_.try_send(std::error_code{}, 1);
}

::asio::awaitable<void> template_provider::run() {
    // Also wake a startup waiter if cancellation prevents run_owned starting.
    detail::scope_action close_startup([this] { listening_.close(); }, true);
    co_await ::asio::co_spawn(owner_, run_owned(), ::asio::use_awaitable);
}

::asio::awaitable<uint16_t> template_provider::wait_until_listening() {
    co_return co_await listening_.async_receive(::asio::use_awaitable);
}

::asio::awaitable<void> template_provider::run_owned() {
    using ::asio::ip::tcp;
    using namespace ::asio::experimental::awaitable_operators;

    std::error_code ec;
    auto const address = ::asio::ip::make_address(settings_.bind, ec);
    if (ec) {
        spdlog::error("[sv2] invalid bind address '{}': {}", settings_.bind, ec.message());
        (void)listening_.try_send(ec, uint16_t{});
        co_return;
    }

    tcp::endpoint const endpoint(address, settings_.port);
    tcp::acceptor acceptor(owner_);
    acceptor.open(endpoint.protocol(), ec);
    if (ec) {
        spdlog::error("[sv2] failed to open acceptor: {}", ec.message());
        (void)listening_.try_send(ec, uint16_t{});
        co_return;
    }
    acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
    acceptor.bind(endpoint, ec);
    if (ec) {
        spdlog::error("[sv2] failed to bind {}:{}: {}", settings_.bind, settings_.port,
            ec.message());
        (void)listening_.try_send(ec, uint16_t{});
        co_return;
    }
    acceptor.listen(tcp::socket::max_listen_connections, ec);
    if (ec) {
        spdlog::error("[sv2] failed to listen: {}", ec.message());
        (void)listening_.try_send(ec, uint16_t{});
        co_return;
    }

    auto const bound = acceptor.local_endpoint(ec);
    if (ec) {
        (void)listening_.try_send(ec, uint16_t{});
        co_return;
    }
    (void)listening_.try_send(std::error_code{}, bound.port());
    spdlog::info("[sv2] Template Provider listening on {}:{} (plaintext)", settings_.bind,
        bound.port());

    // All mutable listener/connection state has one owner. At most 64 children
    // are admitted, and every completion is consumed before this scope exits.
    constexpr size_t capacity = 64;
    ::asio::experimental::channel<void(std::error_code, std::exception_ptr)> ended(owner_, capacity);
    // A connection's socket with the doorbell that ends its wait for work,
    // closed by the connection itself when its inputs end.
    struct connection {
        tcp::socket socket;
        mining::doorbell closed{1};
    };
    boost::unordered_flat_set<std::shared_ptr<connection>> connections;
    // Closed to end the task that rings work_.
    mining::doorbell work_watch_ends{1};
    size_t pending = 0;
    bool stopping = false;
    ::asio::steady_timer accept_retry(owner_);
    std::exception_ptr failure;
    auto close_owned = [&] {
        stopping = true;
        work_watch_ends.close();
        std::error_code ignored;
        acceptor.close(ignored);
        try {
            accept_retry.cancel();
        } catch (...) {
            // A timer-service error must not bypass closing or joining children.
            if ( ! failure) failure = std::current_exception();
        }
        for (auto const& child : connections) {
            // Its reader then ends the connection, which closes its doorbell.
            child->socket.close(ignored);
        }
    };
    auto reap = [&]() -> ::asio::awaitable<void> {
        auto error = co_await ended.async_receive(::asio::use_awaitable);
        --pending;
        if (error && ! failure) failure = error;
    };
    auto accept_connections = [&]() -> ::asio::awaitable<void> {
        try {
            while ( ! stopping) {
                if (pending == capacity) {
                    co_await reap();
                    continue;
                }
                tcp::socket socket(owner_);
                auto [aec] = co_await acceptor.async_accept(socket,
                    ::asio::as_tuple(::asio::use_awaitable));
                if (aec) {
                    if (stopping || aec == ::asio::error::operation_aborted) break;
                    spdlog::warn("[sv2] accept failed: {}; retrying", aec.message());
                    // A resource shortage is not the end of the service. This
                    // owner-local deadline avoids a busy loop and is cancelled
                    // by the same stop event that closes the listener.
                    accept_retry.expires_after(std::chrono::milliseconds(100));
                    (void)co_await accept_retry.async_wait(::asio::as_tuple(::asio::use_awaitable));
                    continue;
                }
                if (stopping) {
                    std::error_code ignored;
                    socket.close(ignored);
                    break;
                }
                auto child = std::make_shared<connection>(std::move(socket));
                connections.insert(child);
                ++pending;
                // co_spawn's completion adapter only publishes an owned result.
                // It runs on the same strand; its captures cannot outlive the
                // drain below, even for partial frames or handler errors.
                try {
                    ::asio::co_spawn(owner_, serve_connection(child->socket, child->closed),
                        [&, child](std::exception_ptr error) {
                            std::error_code ignored;
                            child->socket.close(ignored);
                            connections.erase(child);
                            (void)ended.try_send(std::error_code{}, error);
                        });
                } catch (...) {
                    --pending;
                    connections.erase(child);
                    throw;
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        close_owned();
        stop();
        co_await ::asio::this_coro::reset_cancellation_state(::asio::disable_cancellation());
        while (pending != 0) co_await reap();
    };
    auto receive_stop = [&]() -> ::asio::awaitable<void> {
        try {
            (void)co_await stop_requests_.async_receive(::asio::use_awaitable);
        } catch (...) {
            close_owned();
            throw;
        }
        spdlog::info("[sv2] Stop received; closing listener and {} connections", connections.size());
        close_owned();
    };
    // Turns each ring of the node's work changes into a wake for every
    // connection; each reads the chain again.
    co_await (accept_connections() && receive_stop()
        && mining::ring_on_work_changes(work_changes_, work_, work_watch_ends));
    spdlog::info("[sv2] Listener stopped; all connections joined");
    if (failure) std::rethrow_exception(failure);
}

} // namespace kth::node::sv2
