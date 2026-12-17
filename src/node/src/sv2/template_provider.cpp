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
#include <string>
#include <boost/unordered/unordered_flat_set.hpp>
#include <utility>

#include <asio/as_tuple.hpp>
#include <asio/async_result.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/detached.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/ip/address.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include <spdlog/spdlog.h>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain/chain/compact.hpp>
#include <kth/domain/chain/output.hpp>
#include <kth/domain/machine/operation.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/machine/number.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/node/detail/scope_action.hpp>
#if defined(KTH_WITH_I2P)
#include <kth/network/sam.hpp>
#endif
#include <kth/node/mining/block_submit.hpp>
#include <kth/node/mining/work.hpp>
#include <kth/node/sv2/connection.hpp>
#include <kth/node/sv2/jd_client.hpp>
#include <kth/node/sv2/jd_settings.hpp>
#include <kth/node/sv2/mining_messages.hpp>
#include <kth/node/sv2/mining_session.hpp>

namespace kth::node::sv2 {

namespace {

// The only protocol version defined so far (sv2-spec 3.6.1).
constexpr uint16_t protocol_version = 2;

template <typename Message>
data_chunk frame(Message const& message) {
    auto const payload = to_data_chunk(message);
    auto bytes = to_data_chunk(message_header{0, Message::message_type,
        uint32_t(payload.size())});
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

bool mining_setup(message_header const& header, byte_span payload) {
    if (header.extension_type != 0 || header.msg_type != setup_connection::message_type
        || header.msg_length != payload.size()) {
        return false;
    }
    byte_reader source(payload);
    auto const message = setup_connection::from_data(source);
    return message && source.is_exhausted()
        && message->protocol == setup_connection::protocol_mining;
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

// Each frame of a response is sealed on its own (sv2-spec 4.5.3): one
// response may hold NewTemplate and SetNewPrevHash together.
std::expected<data_chunk, noise_error> seal(noise_transport& transport, byte_span frames) {
    data_chunk sealed;
    while ( ! frames.empty()) {
        auto const header = from_data_chunk<message_header>(
            frames.first(std::min(frames.size(), message_header::size)));
        if ( ! header || frames.size() - message_header::size < header->msg_length) {
            return std::unexpected(noise_error::malformed_frame);
        }
        auto const size = message_header::size + header->msg_length;
        auto bytes = transport.encrypt_frame(frames.first(size));
        if ( ! bytes) return std::unexpected(bytes.error());
        sealed.insert(sealed.end(), bytes->begin(), bytes->end());
        frames = frames.subspan(size);
    }
    return sealed;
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
    if (state_ != state::ready || ! constraints_) return close();

    auto const size_reserve = coinbase_fixed_reserve
        + uint64_t{constraints_->coinbase_output_max_additional_size};
    auto const target = domain::chain::compact::from_compact(value.bits);
    auto const height = infrastructure::machine::number::from_int(
        int64_t(value.height));
    if (size_reserve > value.size_limit
        || constraints_->coinbase_output_max_additional_sigops > value.sigchecks_limit
        || ! target || ! height) {
        spdlog::warn("[sv2] Cannot provide a template within the client's coinbase constraints");
        return close();
    }

    new_template message;
    message.template_id = next_id_;
    message.future_template = true;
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
        byte = uint8_t(big & 0xffu);
        big >>= 8;
    }
    auto bytes = frame(message);
    auto const activation = frame(set_new_prev_hash{message.template_id,
        value.previous_block_hash, value.current_time, value.bits, target_bytes});
    bytes.insert(bytes.end(), activation.begin(), activation.end());

    set_tip(value.previous_block_hash, value.height == 0 ? 0 : size_t(value.height) - 1);
    templates_.push_back({next_id_++, std::move(value), std::move(message.merkle_path), too_large, false});
    if (templates_.size() > max_templates) templates_.pop_front();
    work_current_ = true;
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

::asio::awaitable<void> steady_wait(std::chrono::steady_clock::duration duration) {
    ::asio::steady_timer timer(co_await ::asio::this_coro::executor, duration);
    (void)co_await timer.async_wait(::asio::as_tuple(::asio::use_awaitable));
}

template_provider::template_provider(sv2_settings const& settings,
    ::asio::any_io_executor executor, blockchain::block_chain& chain,
    mining::doorbell& work_changes, std::optional<noise_credentials> credentials,
    template_provider_clock clock, ::asio::any_io_executor handshakes,
    domain::config::network network, upstream_route route)
    : settings_(settings)
    , network_(network)
    , route_(std::move(route))
    , chain_(chain)
    , clock_(std::move(clock))
    , handshakes_(handshakes ? std::move(handshakes) : executor)
    , owner_(::asio::make_strand(executor))
    , stop_requests_(owner_, 1)
    , listening_(owner_, 1)
    , work_changes_(work_changes)
    , credentials_(std::move(credentials))
{}

::asio::awaitable<std::expected<noise_keys, std::string>> template_provider::noise_handshake(
    ::asio::ip::tcp::socket& socket) {
    byte_array<noise_initiator::flight_size> first{};
    auto [read_error, count] = co_await ::asio::async_read(socket, ::asio::buffer(first),
        ::asio::as_tuple(::asio::use_awaitable));
    if (read_error) {
        co_return std::unexpected("its first flight did not arrive: " + read_error.message());
    }
    // Only a certificate signed offline is refused, and every later handshake
    // for the same reason until it is renewed: said once.
    auto const refused = [this](noise_error error) {
        if ( ! certificate_refusal_logged_) {
            certificate_refusal_logged_ = true;
            spdlog::error("[sv2] Refusing every Noise handshake: the certificate in {} is {}; "
                "sign a new one and restart", settings_.certificate_file, to_string(error));
        }
        return std::unexpected("the certificate of this provider is " + std::string(to_string(error)));
    };
    auto const now = clock_.now();
    if ( ! now) co_return std::unexpected(std::string(to_string(now.error())));
    auto const certificate = credentials_->certificate_at(*now);
    if ( ! certificate) co_return refused(certificate.error());

    // A new ephemeral key and two ECDH for every handshake. They are posted to
    // handshakes_, and the flight they make is posted back to owner_: owner_,
    // which serves every connection, is free while they run. (co_spawn on the
    // pool would run them inline here: it dispatches, and owner_ is already
    // on a thread of that pool.) This frame waits for the answer, so `first`
    // outlives them, and the static key does not change once loaded.
    using computed = std::expected<noise_response, noise_error>;
    auto const& static_key = credentials_->static_key;
    auto response = co_await ::asio::async_initiate<decltype(::asio::use_awaitable),
        void(std::exception_ptr, computed)>(
        [this, &static_key, &first, shown = *certificate](auto handler) {
            ::asio::post(handshakes_, [this, &static_key, &first, shown,
                    handler = std::move(handler)]() mutable {
                std::exception_ptr thrown;
                // Not read when something is thrown: the handshake rethrows.
                computed answer = std::unexpected(noise_error::closed);
                try {
                    noise_responder responder(noise_keypair::generate(), static_key, shown);
                    answer = responder.respond(first);
                } catch (...) {
                    // Delivered, not left to end the pool's thread: the
                    // handshake rethrows it on owner_.
                    thrown = std::current_exception();
                }
                ::asio::post(owner_, [handler = std::move(handler), thrown,
                        answer = std::move(answer)]() mutable {
                    std::move(handler)(thrown, std::move(answer));
                });
            });
        }, ::asio::use_awaitable);
    if ( ! response) co_return std::unexpected(std::string(to_string(response.error())));

    // The client checks the window when the answer reaches it, so it is
    // checked again before the answer is sent: a certificate signed offline
    // that ended while the answer was computed is not sent. One the node
    // signs itself was signed for this handshake.
    if ( ! credentials_->authority) {
        auto const sending = clock_.now();
        if ( ! sending) co_return std::unexpected(std::string(to_string(sending.error())));
        if (auto const current = certificate->valid_at(*sending); ! current) {
            co_return refused(current.error());
        }
    }

    auto [write_error, written] = co_await ::asio::async_write(socket,
        ::asio::buffer(response->flight), ::asio::as_tuple(::asio::use_awaitable));
    if (write_error) {
        co_return std::unexpected("its answer could not be sent: " + write_error.message());
    }
    co_return response->keys;
}

::asio::awaitable<void> template_provider::serve_connection(::asio::ip::tcp::socket& socket,
    mining::doorbell& closed, jd_client* upstream) {
    using namespace ::asio::experimental::awaitable_operators;

    // Taken before the first await so two connections cannot share a salt.
    auto const connection_salt = next_salt_++;
    template_provider_session session;
    // Set by dispatch when the first frame is a Mining Protocol
    // SetupConnection and mining is on; the connection then never uses
    // `session`. Only dispatch changes either.
    std::optional<mining_session> miner;
    bool decided = false;
    // With Noise, set by read_frames once the handshake completes and before
    // it queues a frame. dispatch writes only in answer to a frame, so it
    // never writes before the handshake is done.
    std::optional<noise_transport> transport;

    enum class event_kind { frame, tip, work, end };
    struct event {
        event_kind kind = event_kind::end;
        message_header header;
        data_chunk payload;
    };
    // Only dispatch touches session state or writes to the socket. Producers
    // queue complete frames and tip wake-ups, so a tip cannot cancel a partial
    // read or interleave its messages with a transaction-data response.
    ::asio::experimental::channel<void(std::error_code, event)> inbox(owner_, 8);
    auto publications = upstream ? upstream->subscribe_publications() : nullptr;
    // Closing a channel does not wake an operation already waiting on it in
    // the pinned Asio; cancelling first does.
    auto const end_inputs = [&] {
        std::error_code ignored;
        socket.close(ignored);
        inbox.cancel();
        inbox.close();
        if (publications) {
            publications->cancel();
            publications->close();
        }
        closed.close();
    };
    detail::scope_action cleanup([&] {
        end_inputs();
        if (upstream) upstream->unsubscribe_publications(publications);
    }, true);

    // Rung by dispatch once the client has sent its coinbase constraints:
    // from then on it is a client waiting for work, for as long as it likes.
    // A Mining client is set up once its SetupConnection succeeded.
    mining::doorbell set_up{1};
    // Rung by dispatch once a Mining client has opened its first channel.
    mining::doorbell channel_opened{1};
    auto await_setup = [&]() -> ::asio::awaitable<void> {
        using namespace ::asio::experimental;
        auto const executor = co_await ::asio::this_coro::executor;
        auto setup_ends = [&]() -> ::asio::awaitable<void> {
            (void)co_await make_select(
                receive(closed),
                receive(set_up)
            ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        };
        // The deadline is the provider's clock, so that a test says when it
        // has passed. Whichever ends first cancels the other.
        auto const ended = co_await (setup_ends() || clock_.wait(setup_timeout));
        if (ended.index() == 1) {
            spdlog::debug("[sv2] Closing a connection that did not complete its setup in time");
            end_inputs();
            co_return;
        }
        // Until its first channel, a Mining connection only holds one of the
        // listener's slots (sv2-spec 5.3.2). Template Distribution has no
        // channels. Only that first wait is limited: a connection whose
        // channels all close later stays open.
        if ( ! miner || ! miner->awaiting_channel()) co_return;
        auto channel_ends = [&]() -> ::asio::awaitable<void> {
            (void)co_await make_select(
                receive(closed),
                receive(channel_opened)
            ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        };
        auto const opened = co_await (channel_ends()
            || clock_.wait(std::chrono::seconds(settings_.mining.open_channel_timeout_seconds)));
        if (opened.index() == 1) {
            spdlog::info("[sv2] Closing a Mining connection that opened no channel within {} seconds",
                settings_.mining.open_channel_timeout_seconds);
            end_inputs();
        }
    };

    auto read_frames = [&]() -> ::asio::awaitable<void> {
        std::array<uint8_t, message_header::size> header_bytes{};
        std::array<uint8_t, 8192> encrypted{};
        // Within the setup timeout, like the rest of the setup: a client that
        // never completes the handshake is closed by await_setup.
        if (credentials_) {
            auto keys = co_await noise_handshake(socket);
            if (keys) {
                transport.emplace(*keys, false, template_provider_session::max_payload_size);
            } else {
                spdlog::debug("[sv2] Closing a connection whose Noise handshake failed: {}",
                    keys.error());
            }
        }
        // After a failed handshake nothing is read: the end is its only input.
        while ( ! credentials_ || transport) {
            if (transport) {
                auto [read_error, size] = co_await socket.async_read_some(
                    ::asio::buffer(encrypted), ::asio::as_tuple(::asio::use_awaitable));
                if (read_error) break;
                auto received = transport->feed(byte_span(encrypted).first(size));
                // The frames that authenticated go to dispatch before a
                // failure after them is acted on. One whose header does not
                // parse closes the connection, as in plaintext: what follows
                // it is not read.
                bool unparsed = false;
                for (auto& bytes : received.frames) {
                    auto const header = from_data_chunk<message_header>(
                        byte_span(bytes).first(message_header::size));
                    if ( ! header) {
                        unparsed = true;
                        break;
                    }
                    data_chunk payload(bytes.begin() + message_header::size, bytes.end());
                    auto [error] = co_await inbox.async_send(std::error_code{},
                        event{event_kind::frame, *header, std::move(payload)},
                        ::asio::as_tuple(::asio::use_awaitable));
                    if (error) co_return;
                }
                if (unparsed) {
                    spdlog::debug("[sv2] Closing a Noise connection: a frame header that does not parse");
                    break;
                }
                if ( ! received.status) {
                    spdlog::debug("[sv2] Closing a Noise connection: {}",
                        to_string(received.status.error()));
                    break;
                }
                continue;
            }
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
            auto const current = view && (miner ? miner->has_work_for(view->tip_hash)
                : session.has_work_for(view->tip_hash));
            if ( ! current) {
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
        co_return session.set_template(std::move(*value));
    };
    // The channel hash rate sum this connection last gave the JD client. Its
    // end gives zero, so the upstream sum drops it (sv2-spec 5.3.9).
    double reported_rate = 0;
    detail::scope_action forget_rate([&] {
        if (upstream && reported_rate != 0) upstream->observe_hash_rate(connection_salt, 0);
    }, true);
    // Only open, update and close frames change it; summing at most 32
    // channels after any frame is cheap.
    auto report_rate = [&] {
        if ( ! upstream) return;
        auto const rate = miner->nominal_hash_rate();
        if (rate == reported_rate) return;
        reported_rate = rate;
        upstream->observe_hash_rate(connection_salt, rate);
    };
    auto adopt = [](mining_session::result produced) {
        template_provider_session::result out;
        out.response = std::move(produced.response);
        out.close = produced.close;
        out.solution = std::move(produced.solution);
        return out;
    };
    // Last publication generation applied on this connection. A second apply
    // of that notice, pool or solo, assigns new job ids while its template is
    // still installed, and the jobs it replaces stay valid on this tip. A
    // pooled one repeats their coinbase, so one proof of work would count on
    // two jobs. A cleared template still takes the notice. The open path
    // records the generation it binds.
    uint64_t applied_generation = 0;
    auto refresh_mining = [&]() -> ::asio::awaitable<template_provider_session::result> {
        if ( ! miner->ready()) co_return template_provider_session::result{};
        // A pool or fallback notice for this tip replaces the coinbase without
        // another template build. A notice for a different tip is ignored so a
        // slow declaration cannot overwrite work for the block the chain is on.
        if (upstream) {
            auto const notice = upstream->notice();
            auto const view = chain_.chain_view();
            bool const installed = notice
                && notice->generation == applied_generation
                && ! miner->needs_template();
            if (notice && notice->generation > 0 && view && notice->previous == view->tip_hash
                && ! installed) {
                auto produced = notice->pool ? miner->apply_pool(notice->pooled)
                                              : miner->apply(notice->solo);
                if ( ! produced.close) applied_generation = notice->generation;
                co_return adopt(std::move(produced));
            }
        }
        if ( ! miner->needs_template()) co_return template_provider_session::result{};
        // Outputs are outside the fixed coinbase reserve. One payout output is
        // what this connection will actually place in the coinbase.
        domain::chain::output const payout_output(0, *payout_, std::nullopt);
        auto const reserve = template_provider_session::coinbase_fixed_reserve
            + uint64_t{payout_output.serialized_size(true)};
        auto value = co_await chain_.fetch_mining_template(blockchain::coinbase_reserve{reserve, 0});
        if ( ! value) {
            spdlog::info("[sv2] No template yet ({}); waiting for the next tip",
                value.error().message());
            co_return template_provider_session::result{};
        }
        // The declaration may have published this tip while the fetch ran.
        if (upstream) {
            auto const notice = upstream->notice();
            if (notice && notice->generation > 0
                && notice->previous == value->previous_block_hash) {
                auto produced = notice->pool ? miner->apply_pool(notice->pooled)
                                              : miner->apply(notice->solo);
                if ( ! produced.close) applied_generation = notice->generation;
                co_return adopt(std::move(produced));
            }
        }
        co_return adopt(miner->apply(std::move(*value)));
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
            if (view) {
                if (miner) miner->note_tip(view->tip_hash);
                else session.set_tip(view->tip_hash, view->connected_tip_height);
            }

            template_provider_session::result result;
            if (input.kind == event_kind::work) {
                if ( ! miner) continue;
                result = co_await refresh_mining();
            } else if (input.kind == event_kind::tip) {
                if (miner) {
                    if ( ! miner->needs_template()) continue;
                    result = co_await refresh_mining();
                } else {
                    if ( ! session.constraints() || (view && session.has_work_for(view->tip_hash))) continue;
                    result = co_await next_template();
                }
            } else {
                if ( ! decided && payout_ && mining_setup(input.header, input.payload)) {
                    miner.emplace(connection_salt, *payout_,
                        settings_.jd.enabled ? pool_allocations_ : std::shared_ptr<uint64_t>{});
                }
                decided = true;
                if (miner) {
                    // Bind the live pool coinbase before open() allocates the
                    // channel prefix, so Open*Success carries that prefix and
                    // the first job is not preceded by SetExtranoncePrefix.
                    // Channels already open are updated by the frames this
                    // apply returns, ahead of the Open reply.
                    bool const opening = input.header.msg_type == open_standard_mining_channel::message_type
                        || input.header.msg_type == open_extended_mining_channel::message_type;
                    if (opening && miner->ready() && upstream) {
                        auto const notice = upstream->notice();
                        if (notice && notice->generation > 0 && notice->pool
                            && notice->generation != applied_generation
                            && view && notice->previous == view->tip_hash) {
                            auto bound = miner->apply_pool(notice->pooled);
                            if ( ! bound.close) applied_generation = notice->generation;
                            result.response = std::move(bound.response);
                            result.close = bound.close;
                            if (bound.solution) result.solution = std::move(bound.solution);
                        }
                    }
                    if ( ! result.close) {
                        auto produced = miner->process(input.header, input.payload);
                        // Before anything is awaited for this client, as below.
                        // The answer to its setup starts the wait for a first
                        // channel.
                        if (miner->ready()) {
                            (void)set_up.try_send(std::monostate{});
                            if ( ! miner->awaiting_channel()) {
                                (void)channel_opened.try_send(std::monostate{});
                            }
                        }
                        // The pool send is queued on the declaration strand.
                        // submit_block() below does not wait for the JDS or
                        // the pool to answer.
                        if (produced.pool && upstream) upstream->observe_share(std::move(*produced.pool));
                        report_rate();
                        result.response.insert(result.response.end(),
                            produced.response.begin(), produced.response.end());
                        result.close = produced.close;
                        if (produced.solution) result.solution = std::move(produced.solution);
                        if (produced.wants_template) {
                            auto const jobs = co_await refresh_mining();
                            result.response.insert(result.response.end(),
                                jobs.response.begin(), jobs.response.end());
                            result.close = result.close || jobs.close;
                            if (jobs.solution) result.solution = jobs.solution;
                        }
                    }
                } else {
                    result = session.process(input.header, input.payload);
                    // Before anything is awaited for this client: the time a
                    // template or its write takes is not the client's.
                    if (session.constraints()) (void)set_up.try_send(std::monostate{});
                    // The session counts the tip as one this client has no work
                    // for until work for the new constraints is sent.
                    if (result.constraints_changed) result = co_await next_template();
                }
            }
            if (result.solution) {
                // A miner that stops reading must not delay connecting a block
                // while its share acknowledgement waits for socket space. A
                // local block, admitted through the sync pipeline as a
                // submitblock is: the answer comes once it is refused or
                // connected.
                auto const submitted = co_await chain_.submit_block(result.solution);
                spdlog::info("[sv2] Submitted block {}: {}{}", encode_hash(result.solution->hash()),
                    submitted.error ? submitted.error.message() : "accepted",
                    submitted.duplicate ? " (a duplicate)" : "");
            }
            if ( ! result.response.empty()) {
                if (transport) {
                    auto sealed = seal(*transport, result.response);
                    if ( ! sealed) {
                        spdlog::debug("[sv2] Closing a Noise connection: {}",
                            to_string(sealed.error()));
                        co_return;
                    }
                    result.response = std::move(*sealed);
                }
                auto [write_error, written] = co_await ::asio::async_write(socket,
                    ::asio::buffer(result.response), ::asio::as_tuple(::asio::use_awaitable));
                if (write_error) co_return;
            }
            if (result.close) co_return;
        }
    };
    // Publications wake only this connection. Its channel is ended with the
    // other inputs, so the group also joins a quiet or stopped JD client.
    // Setup reads the current notice; subscribe before remembering it so only
    // later changes need to ask dispatch for another job.
    uint64_t seen = 0;
    if (upstream) {
        if (auto const notice = upstream->notice()) seen = notice->generation;
    }
    auto watch_publication = [&]() -> ::asio::awaitable<void> {
        if ( ! publications) co_return;
        for (;;) {
            auto [error, wake] = co_await publications->async_receive(
                ::asio::as_tuple(::asio::use_awaitable));
            if (error) co_return;
            auto const notice = upstream->notice();
            auto const generation = notice ? notice->generation : 0;
            if (generation == seen) continue;
            seen = generation;
            auto [send_error] = co_await inbox.async_send(std::error_code{},
                event{event_kind::work, {}, {}}, ::asio::as_tuple(::asio::use_awaitable));
            if (send_error) co_return;
        }
    };
    co_await (read_frames() && receive_tips() && dispatch() && await_setup()
        && watch_publication());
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

    std::string jd_error;
    if ( ! validate_jd_settings(settings_, jd_error)) {
        spdlog::error("[sv2 jd] {}", jd_error);
        (void)listening_.try_send(std::make_error_code(std::errc::invalid_argument), uint16_t{});
        co_return;
    }

    std::error_code ec;
    auto const address = ::asio::ip::make_address(settings_.bind, ec);
    if (ec) {
        spdlog::error("[sv2] invalid bind address '{}': {}", settings_.bind, ec.message());
        (void)listening_.try_send(ec, uint16_t{});
        co_return;
    }

    if (settings_.mining.enabled) {
        std::string error;
        auto const payout = mining::payout_from_address(settings_.mining.address, network_, error);
        if ( ! payout) {
            spdlog::error("[sv2] {}", error);
            (void)listening_.try_send(std::make_error_code(std::errc::invalid_argument), uint16_t{});
            co_return;
        }
        payout_ = payout->script;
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
    jd_route dial{route_.proxy, route_.proxy_randomize};
#if defined(KTH_WITH_I2P)
    // An .i2p upstream gets a session of its own, with a destination made for
    // it and kept nowhere: the pool then cannot tell which I2P peer of the
    // network this miner's node is. It accepts nothing.
    if (settings_.jd.enabled && ! route_.i2p_bridge.empty()) {
        auto const mining_at = parse_jd_endpoint(settings_.jd.mining_address);
        auto const jds_at = parse_jd_endpoint(settings_.jd.jds_address);
        auto const bridge = network::sam_bridge_endpoint(route_.i2p_bridge);
        if (bridge && ((mining_at && jd_i2p_host(mining_at->host)) || (jds_at && jd_i2p_host(jds_at->host)))) {
            dial.i2p = std::make_shared<network::sam_session>(owner_, *bridge,
                kth::path{}, false, network::sam_minimum_deadline);
            ::asio::co_spawn(owner_, [session = dial.i2p]() -> ::asio::awaitable<void> {
                co_await session->run();
            }, ::asio::detached);
        }
    }
    detail::scope_action close_i2p([&] { if (dial.i2p) dial.i2p->stop(); }, true);
#endif
    // Its strand runs on owner_, where work_ is rung, and its handshakes
    // compute on handshakes_ as the listener's do.
    std::unique_ptr<jd_client> upstream;
    if (settings_.jd.enabled) {
        upstream = std::make_unique<jd_client>(settings_, owner_, &chain_, &work_, handshakes_,
            dial);
    }
    (void)listening_.try_send(std::error_code{}, bound.port());
    spdlog::info("[sv2] {} listening on {}:{} ({})",
        settings_.mining.enabled ? "Template Provider and Mining Protocol" : "Template Provider",
        settings_.bind, bound.port(), credentials_ ? "Noise" : "plaintext");
    if (credentials_) {
        // What pool and Job Declarator configurations take (sv2-spec 4.7).
        spdlog::info("[sv2] Noise authority public key: {}",
            noise_authority_key(credentials_->authority_public_key));
        // An offline authority signs for this key; the operator renews the
        // certificate before it ends.
        if ( ! credentials_->authority) {
            spdlog::info("[sv2] Noise static public key {}, with a certificate valid until {}",
                encode_base16(credentials_->static_key.public_key()),
                credentials_->certificate.not_valid_after);
        }
    }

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
    // Closed to end the task that watches an offline certificate.
    mining::doorbell certificate_watch_ends{1};
    size_t pending = 0;
    bool stopping = false;
    ::asio::steady_timer accept_retry(owner_);
    std::exception_ptr failure;
    auto close_owned = [&] {
        stopping = true;
        if (upstream) upstream->stop();
        work_watch_ends.close();
        certificate_watch_ends.close();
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
                    ::asio::co_spawn(owner_,
                        serve_connection(child->socket, child->closed, upstream.get()),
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
    // An offline certificate is renewed by its operator, who has to sign a
    // new one and restart: warned once less than half of its window is left,
    // and told when it has ended. Online, the node signs its own. Each moment
    // is waited for on the provider's clock, at most certificate_recheck at a
    // time, then the time is read again: a system clock that jumps past a
    // moment is noticed within that, not when a wait for the old time ends.
    auto watch_certificate = [&]() -> ::asio::awaitable<void> {
        using namespace ::asio::experimental;
        if ( ! credentials_ || credentials_->authority) co_return;
        auto const certificate = credentials_->certificate;
        auto const static_key = encode_base16(credentials_->static_key.public_key());
        auto const half = certificate.valid_from + (certificate.not_valid_after - certificate.valid_from) / 2;
        auto const executor = co_await ::asio::this_coro::executor;
        auto stopped = [&]() -> ::asio::awaitable<void> {
            (void)co_await make_select(receive(certificate_watch_ends))
                .async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        };
        // False once the listener stops, or when the clock cannot be read.
        auto reached = [&](uint64_t moment) -> ::asio::awaitable<bool> {
            for (;;) {
                auto const now = clock_.now();
                if ( ! now) {
                    spdlog::error("[sv2] Cannot watch the Noise certificate in {}: {}",
                        settings_.certificate_file, to_string(now.error()));
                    co_return false;
                }
                if (*now >= moment) co_return true;
                auto const left = std::chrono::seconds(moment - *now);
                auto const waited = co_await (stopped()
                    || clock_.wait(std::min<std::chrono::seconds>(left, certificate_recheck)));
                if (waited.index() == 0) co_return false;
            }
        };
        if ( ! co_await reached(half)) co_return;
        if (auto const now = clock_.now(); now && *now <= certificate.not_valid_after) {
            spdlog::warn("[sv2] The Noise certificate in {} ends at {}, in {} seconds; sign a new "
                "one for the static public key {} and restart before then", settings_.certificate_file,
                certificate.not_valid_after, certificate.not_valid_after - *now, static_key);
        }
        if ( ! co_await reached(uint64_t{certificate.not_valid_after} + 1)) co_return;
        if ( ! certificate_refusal_logged_) {
            certificate_refusal_logged_ = true;
            spdlog::error("[sv2] The Noise certificate in {} ended at {}: every Noise handshake is "
                "refused until a new one, signed for the static public key {}, is in place and the "
                "node restarted", settings_.certificate_file, certificate.not_valid_after, static_key);
        }
    };
    auto run_upstreams = [&]() -> ::asio::awaitable<void> {
        if ( ! upstream) co_return;
        try {
            co_await upstream->run();
        } catch (std::exception const& e) {
            upstream->stop();
            spdlog::warn("[sv2 jd] Upstream stopped: {}; continuing solo mining", e.what());
        }
    };
    // Turns each ring of the node's work changes into a wake for every
    // connection and the JD client; each reads the chain again.
    co_await (accept_connections() && receive_stop()
        && mining::ring_on_work_changes(work_changes_, work_, work_watch_ends)
        && watch_certificate() && run_upstreams());
    // A connection that ends posts its last hash rate to the client. Those
    // posts are queued by now; let them run before `upstream` is destroyed.
    if (upstream) {
        co_await ::asio::this_coro::reset_cancellation_state(::asio::disable_cancellation());
        co_await upstream->drain();
    }
    spdlog::info("[sv2] Listener stopped; all connections joined");
    if (failure) std::rethrow_exception(failure);
}

} // namespace kth::node::sv2
