// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NETWORK_SAM_HPP
#define KTH_NETWORK_SAM_HPP

#if ! defined(KTH_WITH_I2P)
#error "I2P through a SAM bridge is an optional feature: build with the Conan option i2p=True."
#endif

#include <chrono>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/ip/tcp.hpp>
#include <kth/infrastructure/config/authority.hpp>
#include <kth/infrastructure/handlers.hpp>
#include <kth/infrastructure/path.hpp>
#include <kth/network/define.hpp>

namespace kth::network {

/// The least time an exchange with the SAM bridge is given, whatever deadline
/// direct connections have: building I2P tunnels can take a minute.
inline constexpr std::chrono::seconds sam_minimum_deadline{90};

/// The bridge, given as a numeric IP and a nonzero port (IPv6 in brackets).
/// A name is refused, so no resolver is ever involved.
[[nodiscard]]
KN_API std::expected<::asio::ip::tcp::endpoint, code> sam_bridge_endpoint(std::string_view bridge);

/// A stream the bridge accepted, and the I2P address of the peer that opened it.
struct sam_inbound {
    ::asio::ip::tcp::socket socket;
    infrastructure::config::authority peer;
};

/// One session with a SAM 3.1 bridge (i2pd, or the SAM application bridge of
/// Java I2P): a control socket that holds the I2P destination of the node, and
/// the streams opened under it, each on a socket of its own.
///
/// The session is made by run() and made again, with backoff, whenever the
/// bridge loses it. Everything that changes it happens on its own strand;
/// ready() and local_address() read what the strand published, from any
/// thread.
struct KN_API sam_session {
    /// `timeout` is the deadline of each exchange with the bridge that makes
    /// the session or opens an accept. A connect has its own.
    sam_session(::asio::any_io_executor executor, ::asio::ip::tcp::endpoint bridge,
        kth::path private_key_file, bool accept_incoming,
        std::chrono::steady_clock::duration timeout);
    ~sam_session();

    sam_session(sam_session const&) = delete;
    sam_session& operator=(sam_session const&) = delete;

    /// Makes the session and keeps it until stop(). Admitted once.
    [[nodiscard]]
    ::asio::awaitable<void> run();

    /// Ends the session and every exchange of it, from any thread.
    void stop();

    /// Whether the session is up.
    [[nodiscard]]
    bool ready() const;

    /// The I2P address of the node while the session is up.
    [[nodiscard]]
    std::optional<infrastructure::config::authority> local_address() const;

    /// Suspends until the session is up: error::service_stopped once stopped.
    [[nodiscard]]
    awaitable_expected<void> wait_ready();

    /// A stream to the I2P peer `peer` (port 0), within `deadline`.
    [[nodiscard]]
    awaitable_expected<::asio::ip::tcp::socket> connect(
        infrastructure::config::authority peer,
        std::chrono::steady_clock::duration deadline);

    /// The next peer that opens a stream to the node. Opening the accept with
    /// the bridge has the deadline of the session; the wait for a peer has none.
    [[nodiscard]]
    awaitable_expected<sam_inbound> accept();

private:
    struct state;
    std::shared_ptr<state> state_;
};

} // namespace kth::network

#endif // KTH_NETWORK_SAM_HPP
