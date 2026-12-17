// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sv2/jd_connection.hpp>

#include <array>
#include <chrono>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include <asio/as_tuple.hpp>
#include <asio/async_result.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/connect.hpp>
#include <asio/detached.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include <kth/infrastructure/config/authority.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/node/detail/scope_action.hpp>
#if defined(KTH_WITH_I2P)
#include <kth/network/sam.hpp>
#endif
#if defined(KTH_WITH_SOCKS5)
#include <kth/network/socks5.hpp>
#endif
#include <kth/node/sv2/framing.hpp>
#include <kth/node/sv2/jd_settings.hpp>
#include <kth/node/sv2/noise.hpp>
#include <kth/node/sv2/noise_credentials.hpp>

namespace kth::node::sv2 {

namespace {

// Runs `work` on `handshakes` and resumes on `owner` with what it returned, so
// the strand stays free while a key is generated or an ECDH computed, as the
// Template Provider's handshakes are. What `work` throws is rethrown on
// `owner`. The caller waits for the answer, so `work` outlives it.
template <typename Work>
::asio::awaitable<std::invoke_result_t<Work&>> off_strand(::asio::any_io_executor handshakes,
    ::asio::strand<::asio::any_io_executor> owner, Work work) {
    using value_type = std::invoke_result_t<Work&>;
    auto computed = co_await ::asio::async_initiate<decltype(::asio::use_awaitable),
        void(std::exception_ptr, std::optional<value_type>)>(
        [&work, handshakes, owner](auto handler) {
            ::asio::post(handshakes, [&work, owner, handler = std::move(handler)]() mutable {
                std::exception_ptr thrown;
                std::optional<value_type> value;
                try {
                    value.emplace(work());
                } catch (...) {
                    thrown = std::current_exception();
                }
                ::asio::post(owner, [handler = std::move(handler), thrown,
                        value = std::move(value)]() mutable {
                    std::move(handler)(thrown, std::move(value));
                });
            });
        }, ::asio::use_awaitable);
    co_return std::move(*computed);
}

size_t wire_size(data_chunk const& frame) {
    auto const payload = frame.size() - message_header::size;
    auto const chunks = (payload + noise_transport::max_chunk_size - 1)
        / noise_transport::max_chunk_size;
    return noise_transport::encrypted_header_size + payload + 16 * chunks;
}

} // namespace

jd_connection::jd_connection(::asio::any_io_executor executor, std::string host,
    uint16_t port, hash_digest authority, std::chrono::milliseconds timeout,
    ::asio::any_io_executor handshakes, jd_route route)
    : owner_(::asio::make_strand(executor))
    , handshakes_(handshakes ? std::move(handshakes) : std::move(executor))
    , host_(std::move(host))
    , port_(port)
    , authority_(authority)
    , timeout_(timeout)
    , route_(std::move(route))
    , outgoing_(owner_, max_queued_frames)
    , stopping_(owner_, 1)
{}

bool jd_connection::send(data_chunk frame) {
    if ( ! accepting_) return false;
    auto const refuse = [this] {
        accepting_ = false;
        (void)stopping_.try_send(std::error_code{}, 2);
        return false;
    };
    if (frame.size() < message_header::size
        || frame.size() > message_header::size + max_send_payload_size) return refuse();
    byte_reader source(byte_span(frame).first(message_header::size));
    auto const header = message_header::from_data(source);
    if ( ! header || header->msg_length != frame.size() - message_header::size) return refuse();
    if ( ! outgoing_.try_send(std::error_code{}, std::move(frame))) return refuse();
    return true;
}

void jd_connection::stop() {
    accepting_ = false;
    (void)stopping_.try_send(std::error_code{}, 1);
}

bool jd_connection::authentication_failed() const {
    return authentication_failed_;
}

::asio::awaitable<std::string> jd_connection::run(
    std::function<bool()> ready, std::function<bool(data_chunk)> received) {
    if (started_.exchange(true)) co_return "upstream connection already started";
    try {
        co_return co_await ::asio::co_spawn(owner_,
            run_owned(std::move(ready), std::move(received)), ::asio::use_awaitable);
    } catch (std::exception const& e) {
        stop();
        co_return std::string("upstream exception: ") + e.what();
    }
}

::asio::awaitable<std::string> jd_connection::run_owned(
    std::function<bool()> ready, std::function<bool(data_chunk)> received) {
    using namespace ::asio::experimental::awaitable_operators;
    using ::asio::ip::tcp;

    tcp::resolver resolver(owner_);
    tcp::socket socket(owner_);
    std::string reason;
    auto close = [&](std::string value) {
        if (reason.empty()) reason = std::move(value);
        accepting_ = false;
        std::error_code ignored;
        resolver.cancel();
        socket.close(ignored);
        outgoing_.cancel();
        outgoing_.close();
        stopping_.cancel();
        stopping_.close();
    };
    detail::scope_action cleanup([&] { close("upstream stopped"); }, true);
    // An I2P stream has no port; every other upstream has one.
    if (host_.empty() || host_.size() > 255 || (port_ == 0) != jd_i2p_host(host_)
        || timeout_.count() <= 0 || timeout_ > std::chrono::minutes(10)) {
        co_return "invalid upstream connection settings";
    }

    std::optional<noise_transport> transport;
    auto exchange = [&]() -> ::asio::awaitable<bool> {
        if (jd_i2p_host(host_)) {
#if defined(KTH_WITH_I2P)
            if ( ! route_.i2p) {
                reason = "an .i2p upstream needs net.i2psam";
                co_return false;
            }
            auto const peer = infrastructure::config::authority::parse_from(host_, port_);
            if ( ! peer || ! peer->is_i2p()) {
                reason = "invalid upstream connection settings";
                co_return false;
            }
            // The session builds its tunnels after the node starts. Its wait
            // ends only when it is up or stopped, so it runs on its own, and
            // this connection takes its answer only within the startup
            // deadline below.
            auto const up = std::make_shared<::asio::experimental::channel<
                void(std::error_code, bool)>>(owner_, 1);
            ::asio::co_spawn(owner_, [session = route_.i2p, up]() -> ::asio::awaitable<void> {
                auto const waited = co_await session->wait_ready();
                (void)up->try_send(std::error_code{}, waited.has_value());
            }, ::asio::detached);
            auto [wait_error, session_up] = co_await up->async_receive(
                ::asio::as_tuple(::asio::use_awaitable));
            if (wait_error || ! session_up) {
                reason = "upstream stopped";
                co_return false;
            }
            auto stream = co_await route_.i2p->connect(*peer, route_.i2p_dial_timeout);
            if ( ! stream) {
                reason = "upstream connection through I2P failed";
                co_return false;
            }
            socket = std::move(*stream);
#else
            // Only a SAM session reaches an I2P destination, and a build
            // without the feature has none: the parser refuses net.i2psam.
            reason = "an .i2p upstream needs net.i2psam";
            co_return false;
#endif
        } else if ( ! route_.proxy.empty()) {
#if defined(KTH_WITH_SOCKS5)
            // The proxy resolves the name. A local lookup would tell a DNS
            // server which pool this node mines for.
            auto proxied = co_await network::async_socks5_connect(owner_, route_.proxy,
                host_, port_, route_.proxy_randomize, route_.proxy_dial_timeout);
            if ( ! proxied) {
                reason = "upstream connection through the proxy failed";
                co_return false;
            }
            socket = std::move(*proxied);
#else
            // A build without the proxy client never goes around the proxy
            // it was given: the parser refuses net.proxy in such a build.
            reason = "upstream connection through the proxy failed";
            co_return false;
#endif
        } else if (jd_onion_host(host_)) {
            reason = "an .onion upstream needs net.proxy";
            co_return false;
        } else {
            auto [resolve_error, endpoints] = co_await resolver.async_resolve(host_,
                std::to_string(port_), ::asio::as_tuple(::asio::use_awaitable));
            if (resolve_error) {
                reason = "upstream address resolution failed";
                co_return false;
            }
            auto [connect_error, endpoint] = co_await ::asio::async_connect(socket, endpoints,
                ::asio::as_tuple(::asio::use_awaitable));
            if (connect_error) {
                reason = "upstream connection failed";
                co_return false;
            }
        }

        auto const ephemeral = co_await off_strand(handshakes_, owner_,
            [] { return noise_keypair::generate(); });
        auto [write_error, written] = co_await ::asio::async_write(socket,
            ::asio::buffer(ephemeral.ellswift()), ::asio::as_tuple(::asio::use_awaitable));
        if (write_error) {
            reason = "upstream handshake write failed";
            co_return false;
        }
        std::array<uint8_t, noise_responder::flight_size> response{};
        auto [read_error, size] = co_await ::asio::async_read(socket,
            ::asio::buffer(response), ::asio::as_tuple(::asio::use_awaitable));
        if (read_error) {
            reason = "upstream handshake ended early";
            co_return false;
        }
        // The first flight is only this ephemeral encoding. Constructing the
        // transcript after the response checks validity at authentication time,
        // rather than accepting a certificate that expired during a slow read.
        auto const now = noise_clock();
        if ( ! now) {
            reason = "clock outside certificate timestamp range";
            co_return false;
        }
        auto const keys = co_await off_strand(handshakes_, owner_,
            [&]() -> std::expected<noise_keys, noise_error> {
                noise_initiator initiator(ephemeral, authority_, *now);
                auto const first = initiator.start();
                if ( ! first) return std::unexpected(first.error());
                return initiator.finish(response);
            });
        if ( ! keys) {
            // Only an answer that was read and failed its checks says anything
            // about who answered. A server that stays silent or closes early
            // has shown nothing: a pool that is restarting or overloaded does
            // that, and so does any slow link.
            authentication_failed_ = true;
            reason = "upstream Noise authentication failed";
            co_return false;
        }
        transport.emplace(*keys, true, max_payload_size);
        co_return true;
    };
    // A stream through Tor or I2P gets its dial allowance first; a direct
    // connection keeps the one deadline it had.
    auto const dial_allowance = jd_i2p_host(host_) ? route_.i2p_dial_timeout
        : ! route_.proxy.empty() ? route_.proxy_dial_timeout : std::chrono::milliseconds(0);
    ::asio::steady_timer deadline(owner_);
    deadline.expires_after(timeout_ + dial_allowance);
    auto startup_timeout = [&]() -> ::asio::awaitable<void> {
        auto [error] = co_await deadline.async_wait(::asio::as_tuple(::asio::use_awaitable));
        if ( ! error) {
            resolver.cancel();
            std::error_code ignored;
            socket.close(ignored);
        }
    };
    auto startup_stop = [&]() -> ::asio::awaitable<int> {
        auto [error, request] = co_await stopping_.async_receive(
            ::asio::as_tuple(::asio::use_awaitable));
        if ( ! error) {
            resolver.cancel();
            std::error_code ignored;
            socket.close(ignored);
        }
        co_return request;
    };
    auto const start = co_await (exchange() || startup_timeout() || startup_stop());
    if (start.index() == 1) co_return "upstream connection or handshake timed out";
    if (start.index() == 2) {
        auto const request = std::get<2>(start);
        co_return request == 2 ? "upstream output queue refused a frame" : "upstream stopped";
    }
    if ( ! std::get<0>(start)) co_return reason;
    if ( ! ready()) co_return "upstream setup refused";

    auto read_frames = [&]() -> ::asio::awaitable<void> {
        detail::scope_action finish([&] { close("upstream read ended"); }, true);
        std::array<uint8_t, 8192> encrypted{};
        ::asio::steady_timer assembly(owner_);
        size_t partial = 0;
        for (;;) {
            std::error_code read_error;
            size_t size = 0;
            if (partial == 0) {
                // A healthy upstream may be quiet between jobs. The protocol
                // owner bounds outstanding requests; only a started frame has
                // an assembly deadline here, so silence cannot extend one.
                std::tie(read_error, size) = co_await socket.async_read_some(
                    ::asio::buffer(encrypted), ::asio::as_tuple(::asio::use_awaitable));
                assembly.expires_after(timeout_);
            } else {
                auto const read = co_await (socket.async_read_some(
                    ::asio::buffer(encrypted), ::asio::as_tuple(::asio::use_awaitable))
                    || assembly.async_wait(::asio::as_tuple(::asio::use_awaitable)));
                if (read.index() != 0) {
                    close("upstream frame assembly timed out");
                    co_return;
                }
                std::tie(read_error, size) = std::get<0>(read);
            }
            if (read_error) {
                close("upstream connection dropped");
                co_return;
            }
            partial += size;
            auto fed = transport->feed(byte_span(encrypted).first(size));
            // The frames that authenticated are handled before a failure
            // after them is acted on.
            for (auto& frame : fed.frames) {
                partial -= wire_size(frame);
                if ( ! received(std::move(frame))) {
                    close("upstream protocol response refused");
                    co_return;
                }
            }
            if ( ! fed.status) {
                authentication_failed_ = true;
                close("upstream encrypted frame refused");
                co_return;
            }
            // Any remaining bytes start the frame after the last completed
            // one, and arrived in this read. Partial reads never reset it.
            if ( ! fed.frames.empty() && partial != 0) assembly.expires_after(timeout_);
        }
    };
    auto write_frames = [&]() -> ::asio::awaitable<void> {
        detail::scope_action finish([&] { close("upstream write ended"); }, true);
        for (;;) {
            auto [error, frame] = co_await outgoing_.async_receive(
                ::asio::as_tuple(::asio::use_awaitable));
            if (error) co_return;
            auto const encrypted = transport->encrypt_frame(frame);
            if ( ! encrypted) {
                close("upstream outgoing frame refused");
                co_return;
            }
            ::asio::steady_timer writing(owner_);
            // A frame may be as large as the U24 maximum. Allow one more second
            // per MiB on top of the deadline so a slow link is not cut off
            // while it is still moving a large ProvideMissingTransactions reply.
            writing.expires_after(timeout_ + std::chrono::seconds(encrypted->size() >> 20));
            auto const result = co_await (::asio::async_write(socket,
                ::asio::buffer(*encrypted), ::asio::as_tuple(::asio::use_awaitable))
                || writing.async_wait(::asio::as_tuple(::asio::use_awaitable)));
            if (result.index() != 0) {
                close("upstream write timed out");
                co_return;
            }
            auto const [write_error, written] = std::get<0>(result);
            if (write_error) {
                close("upstream write failed");
                co_return;
            }
        }
    };
    auto receive_stop = [&]() -> ::asio::awaitable<void> {
        auto [error, request] = co_await stopping_.async_receive(
            ::asio::as_tuple(::asio::use_awaitable));
        close(request == 2 ? "upstream output queue refused a frame" : "upstream stopped");
    };
    co_await (read_frames() && write_frames() && receive_stop());
    co_return reason;
}

} // namespace kth::node::sv2
