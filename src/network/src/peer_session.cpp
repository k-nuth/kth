// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/infrastructure/utility/platform_timer.hpp>
#include <kth/network/peer_session.hpp>
#include <kth/network/peer_identity.hpp>
#if defined(KTH_WITH_SOCKS5)
#include <kth/network/socks5.hpp>
#endif
#if defined(KTH_WITH_I2P)
#include <kth/network/sam.hpp>
#endif

#include <asio/cancel_after.hpp>
#include <asio/cancel_at.hpp>
#include <asio/experimental/channel_select.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <string_view>
#include <utility>

#include <boost/unordered/unordered_flat_map.hpp>

#include <kth/domain.hpp>
#include <kth/infrastructure.hpp>

#include <asio/experimental/awaitable_operators.hpp>
#include <asio/post.hpp>

namespace kth::network {

using namespace std::chrono_literals;
using namespace ::asio::experimental::awaitable_operators;
using namespace kth::domain::message;

// The network is the one of the settings, whatever identifier and port they
// were then given: neither says which network it is.
size_t maximum_payload(settings const& settings) {
    auto const protocol = heading::maximum_payload_size(settings.protocol_maximum, settings.context);
#if defined(KTH_BROWSER_NODE)
    return std::min(protocol, settings.browser_maximum_payload);
#else
    return protocol;
#endif
}

namespace {

// Map from long client name to short name for logging
// "/Bitcoin Cash Node:28.0.1(EB32.0)/" -> "BCHN:28.0.1"
boost::unordered_flat_map<std::string_view, std::string_view> const known_clients = {
    {"Bitcoin Cash Node:", "BCHN"},
    {"Knuth:", "KTH"},
    {"Bitcoin ABC:", "ABC"},
    {"Bitcoin XT:", "XT"},
    {"BitcoinUnlimited:", "BU"},
    {"BCH Unlimited:", "BU"},
    {"BUCash:", "BU"},
};

// Summarize user agent for logging
std::string summarize_user_agent(std::string const& user_agent) {
    if (user_agent.empty()) {
        return "Unknown";
    }

    for (auto const& [search, short_name] : known_clients) {
        auto pos = user_agent.find(search);
        if (pos != std::string::npos) {
            // Extract version: starts after the search string, ends at '(' or '/' or end
            auto version_start = pos + search.size();
            auto version_end = user_agent.find_first_of("(/", version_start);
            if (version_end == std::string::npos) {
                version_end = user_agent.size();
            }
            auto version = user_agent.substr(version_start, version_end - version_start);
            return std::format("{}:{}", short_name, version);
        }
    }

    return "Other";
}

// Helper to extract authority from socket
infrastructure::config::authority extract_authority(peer_session::socket_type const& socket) {
#if defined(KTH_BROWSER_NODE)
    return infrastructure::config::authority::any();
#else
    boost_code ec;
    auto const endpoint = socket.remote_endpoint(ec);
    if (ec) {
        return infrastructure::config::authority::any();
    }
    return infrastructure::config::authority(endpoint);
#endif
}

// The address of a destination given as one. A name has none, even one that
// reads as an address once it is canonical ("192.0.2.1."): the proxy was asked
// to resolve it, and what it resolved to is not known here.
std::optional<infrastructure::config::authority> numeric_authority(
    infrastructure::config::endpoint const& destination)
{
    if ( ! is_ip_literal(destination.host())) {
        return std::nullopt;
    }
    auto const parsed = infrastructure::config::authority::parse_from(
        canonical_peer_endpoint(destination).host(), destination.port());
    if ( ! parsed) {
        return std::nullopt;
    }
    return *parsed;
}

// The identity a destination gives its peer: the address it was given as, or
// the I2P or Tor v3 address that its name is. Those names are keys, not names
// a resolver answers for, so a peer reached by one is known by it. Any other
// name gives none.
std::optional<infrastructure::config::authority> peer_authority(
    infrastructure::config::endpoint const& destination)
{
    if (auto numeric = numeric_authority(destination)) {
        return numeric;
    }
    auto const overlay = infrastructure::config::authority::parse_from(
        canonical_peer_endpoint(destination).host(), destination.port());
    if ( ! overlay || ! overlay->is_overlay()) {
        return std::nullopt;
    }
    return *overlay;
}

// The I2P or Tor v3 address a host name is, or none when it is any other name.
// A name that ends in .i2p or .onion, in any case and with trailing dots, is
// one of them or is refused: it is never sent to a resolver or dialled.
std::expected<std::optional<infrastructure::config::authority>, code> overlay_name(
    std::string const& hostname, uint16_t port)
{
    // A NUL would end the name early for a resolver, after the check below.
    if (hostname.empty() || hostname.find('\0') != std::string::npos) {
        return std::unexpected(error::illegal_value);
    }
    auto reserved = hostname;
    for (auto& c : reserved) {
        if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
    }
    while ( ! reserved.empty() && reserved.back() == '.') reserved.pop_back();
    if ( ! reserved.ends_with(".i2p") && ! reserved.ends_with(".onion")) {
        return std::nullopt;
    }
    auto const address = infrastructure::config::authority::parse_from(hostname, port);
    if ( ! address || ! address->is_overlay()) {
        return std::unexpected(error::illegal_value);
    }
    return *address;
}

} // anonymous namespace

// =============================================================================
// Construction / Destruction
// =============================================================================

peer_session::peer_session(socket_type socket, settings const& settings, bool inbound,
    std::optional<infrastructure::config::endpoint> destination)
    : socket_(std::move(socket))
    , strand_(socket_.get_executor())
    , outbound_(outbound_capacity)
    , data_outbound_(data_outbound_capacity)
#if defined(KTH_BROWSER_NODE)
    , inbound_(8)
#else
    , inbound_(100)            // Buffer up to 100 inbound messages
#endif
    , served_requests_(served_requests_capacity)
    , tip_announcements_(1)
    , fee_filter_changes_(1)
    , admissions_(1)
    , mempool_requests_(1)
    , block_responses_(20)  // Response channels for request/response patterns
    , addr_responses_(10)
    , inactivity_timer_(strand_)
    , expiration_timer_(strand_)
    , authority_(destination
        ? peer_authority(*destination).value_or(infrastructure::config::authority::any())
        : extract_authority(socket_))
    , destination_(destination ? canonical_peer_endpoint(*destination)
        : infrastructure::config::endpoint(authority_))
    , has_numeric_authority_( ! destination || numeric_authority(*destination).has_value())
    , protocol_magic_(settings.identifier)
    , maximum_payload_(maximum_payload(settings))
    , validate_checksum_(settings.validate_checksum)
    , inactivity_timeout_(std::chrono::minutes(settings.channel_inactivity_minutes))
    , expiration_timeout_(std::chrono::minutes(settings.channel_expiration_minutes))
    , version_(settings.protocol_maximum)
    , inbound_connection_(inbound)
    , heading_buffer_(heading::maximum_size())
{
    spdlog::debug("[peer_session] Constructor completed, authority: {}, inbound: {}",
        authority(), inbound_connection_);
}

peer_session::~peer_session() {
    // First, ensure stopped flag is set and operations are canceled
    stop(error::channel_stopped);

    // Now it's safe to close everything - run() has completed so no || operator
    // is active, and no operations are pending.
    boost_code ignore;
    socket_.close(ignore);

    // select_channels: close() is the wake-up (eof / broken_pipe); no cancel().
    outbound_.close();
    data_outbound_.close();
    inbound_.close();
    served_requests_.close();
    tip_announcements_.close();
    fee_filter_changes_.close();
    admissions_.close();
    mempool_requests_.close();
    block_responses_.close();
    addr_responses_.close();

}

// =============================================================================
// Lifecycle
// =============================================================================

::asio::awaitable<code> peer_session::run() {
    spdlog::debug("[peer_session] run() starting for [{}]", authority());

    if (stopped()) {
        spdlog::debug("[peer_session] run() - already stopped [{}]", authority());
        co_return error::channel_stopped;
    }

    spdlog::debug("[peer_session] run() - about to start loops for [{}]", authority());

    // 2026-01-28: Fix for ASAN heap-use-after-free in cancellation_signal::emit()
    //
    // ROOT CAUSE: When using the || operator with a multi-threaded io_context,
    // the parallel_group's internal cancellation mechanism has a race condition:
    // 1. Awaitable A completes on thread 1
    // 2. parallel_group_cancellation_handler::operator() tries to cancel awaitable B
    // 3. Awaitable B might be completing simultaneously on thread 2
    // 4. The cancellation_signal::emit() accesses memory being freed
    //
    // FIX: Bind all operations to the strand, so they are serialized. This ensures
    // the || operator's internal bookkeeping runs on a single strand, preventing
    // concurrent access to cancellation state.
    //
    // We use bind_executor to wrap each loop coroutine with the strand, ensuring
    // all operations (including cancellation) run on the strand.

    try {
        // Completion and cancellation machinery belongs to the same strand as
        // the I/O. Binding only the children leaves the outer selection on the
        // caller's potentially multithreaded executor.
        auto loops = [this]() -> ::asio::awaitable<void> {
            if (stopped()) co_return;
#if defined(KTH_WITH_WEBSOCKET)
            if (websocket_) {
                co_await (websocket_->run() || read_loop() || write_loop() ||
                    inactivity_timer() || expiration_timer());
                co_return;
            }
#endif
            co_await (read_loop() || write_loop() || inactivity_timer() || expiration_timer());
        };
        co_await ::asio::co_spawn(strand_, loops(), ::asio::use_awaitable);
    } catch (std::exception const& e) {
        spdlog::debug("[peer_session] Exception in run loop [{}]: {}", authority(), e.what());
    }

    spdlog::debug("[peer_session] run() - loops completed for [{}]", authority());
    stop(error::channel_stopped);
    co_return error::channel_stopped;
}

void peer_session::stop(code const& ec) {
    // 2026-01-28: Fix for ASAN heap-use-after-free in cancellation_signal::emit()
    //
    // ROOT CAUSE: When stop() is called from a different thread while run() is
    // executing the || operator (read_loop || write_loop || ...), closing channels
    // directly causes a race condition:
    // 1. Channel close triggers completion of pending async operations
    // 2. The || operator tries to cancel other awaitables via cancellation_signal
    // 3. But the cancellation handlers may reference already-freed memory
    //
    // FIX: Don't close channels in stop(). Only close the socket, which safely
    // causes read_loop to exit with an error. The || operator will then cancel
    // the other loops through its normal cancellation mechanism. Channels are
    // closed in the destructor when refcount reaches 0 (no pending operations).

    spdlog::debug("[peer_session] stop() checkpoint 1: entering, ec={}", ec.value());

    // The reason is published before the flag, by every caller: whoever sees
    // the session stopped then also sees what it was stopped with. The first
    // reason offered is the one kept, whichever caller goes on to do the
    // stopping below. A code that is not one of Knuth's would keep only its
    // number, which means nothing without its category, so it is kept as
    // unknown; a stop given no error, of whatever category, is an ordinary
    // stop. The number is kept as a number, so one of Knuth's codes comes
    // back exactly as it was given.
    auto const ours = ec.category() == error::make_error_code(error::success).category();
    int const reason = ! ec ? int(error::channel_stopped)
        : ours ? ec.value() : int(error::unknown);
    int running = error::success;
    stop_reason_.compare_exchange_strong(running, reason,
        std::memory_order_release, std::memory_order_relaxed);

    if (stopped_.exchange(true)) {
        spdlog::debug("[peer_session] stop() checkpoint 1b: already stopped, returning");
        return;  // Already stopped
    }

    spdlog::debug("[peer_session] stop() checkpoint 2: got lock");
    auto const auth_str = authority().to_string();
    spdlog::debug("[peer_session] stop() checkpoint 3: got authority {}", auth_str);
    auto const ec_msg = ec.message();
    spdlog::debug("[peer_session] stop() checkpoint 4: got ec message {}", ec_msg);
    spdlog::debug("[peer_session] Stopping session [{}]: {}", auth_str, ec_msg);
    spdlog::debug("[peer_session] stop() checkpoint 5: canceling timers");

    // The timers are waited on by run()'s loops, on the strand, and a timer is
    // not safe to cancel from another thread while it is being waited on —
    // stop() is called from any thread. So their cancellation goes to the
    // strand, where the waits are. Posted with a strong reference: the session
    // stays alive until it has run. From the destructor the last reference is
    // already gone: whoever ran run() held one, so nothing is waiting on these
    // timers, and there is nothing to post.
    if (auto self = weak_from_this().lock()) {
        ::asio::post(strand_, [self] {
            self->inactivity_timer_.cancel();
            self->expiration_timer_.cancel();
#if defined(KTH_WITH_WEBSOCKET)
            if (self->websocket_) self->websocket_->stop();
#endif
            // Socket cancellation is also an owner operation. The associated
            // executor does not make direct calls from another thread safe.
            boost_code ignored;
            self->socket_.shutdown(::asio::ip::tcp::socket::shutdown_both, ignored);
            self->socket_.cancel(ignored);
        });
    }
    spdlog::debug("[peer_session] stop() checkpoint 6-7: timer cancellation posted to the strand");

    // A stack-owned direct-I/O peer or the destructor has no shared owner to
    // post. Those callers must already have joined their operations; there is
    // no borrowed pointer queued past destruction.
    if (weak_from_this().expired()) {
        boost_code ignored;
        socket_.shutdown(::asio::ip::tcp::socket::shutdown_both, ignored);
        socket_.cancel(ignored);
    }

    // 2026-01-29: Close ALL channels to unblock any coroutines waiting on them.
    //
    // This fixes slow shutdown: when protocols (request_blocks, etc.)
    // are waiting on channels with long timeouts (30s for responses, 2min for ping timer),
    // closing the channels makes async_receive()/async_send() return immediately with error.
    //
    // Previously this caused ASAN heap-use-after-free, but that was fixed by making
    // run()'s || operator execute on the strand (co_spawn with strand_).
    //
    // 2026-02-02: CRITICAL FIX - call cancel() BEFORE close()!
    // close() marks the channel as closed but may not immediately complete pending operations.
    // cancel() explicitly "cancels all asynchronous operations waiting on the channel".
    // Without this, run_peer_protocols() using || operator can hang indefinitely because
    // the async_receive() doesn't complete when only close() is called.
    //
    // Channels:
    // - inbound_: Used by run_peer_protocols() waiting for messages
    // - outbound_: Used by write_loop() and send operations
    // - block_responses_, addr_responses_: Used by request protocols
    spdlog::debug("[peer_session] stop() checkpoint 11: canceling all channel operations");
    // All select_channels: close() completes a pending receive with eof and a
    // pending send with broken_pipe, from any thread.
    outbound_.close();
    data_outbound_.close();
    inbound_.close();
    served_requests_.close();
    tip_announcements_.close();
    fee_filter_changes_.close();
    admissions_.close();
    mempool_requests_.close();
    block_responses_.close();
    addr_responses_.close();

    // Closing does not discard what a channel already holds: a closed channel
    // still hands out its buffered values and only then reports closure. A
    // response nobody will ever read — one a read loop delivers after the
    // requester has gone — would otherwise
    // sit there for as long as this object lives. Emptied here, where it is
    // certain nobody is coming for it.
    drain_response_channels();

    spdlog::debug("[peer_session] stop() checkpoint 12: all channels closed, done");
}

void peer_session::drain_response_channels() {
    auto drain = [](response_channel& channel) {
        std::error_code ec;
        while (channel.try_receive(ec)) {
        }
    };
    drain(inbound_);
    drain(served_requests_);
    drain(block_responses_);
    drain(addr_responses_);
}

bool peer_session::stopped() const {
    return stopped_.load();
}

code peer_session::stop_reason() const {
    // Not yet stopped is success, whatever a stop() in progress has offered.
    if ( ! stopped()) {
        return error::success;
    }
    return code{stop_reason_.load(std::memory_order_acquire),
        error::make_error_code(error::success).category()};
}

// =============================================================================
// Messaging
// =============================================================================

::asio::awaitable<code> peer_session::send_raw(data_chunk data) {
    if (stopped()) {
        co_return error::channel_stopped;
    }
    co_return co_await enqueue(outbound_, std::move(data));
}

::asio::awaitable<code> peer_session::enqueue(outbound_channel& channel, data_chunk data) {
    auto executor = co_await ::asio::this_coro::executor;
    auto completion = co_await ::asio::experimental::make_select(
        ::asio::experimental::send(channel, std::move(data))
    ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
    auto& [ec, sent] = completion;
    (void)sent;
    co_return ec ? error::channel_stopped : error::success;
}

peer_session::served_channel& peer_session::served_requests() {
    return served_requests_;
}

peer_session::outbound_channel& peer_session::data_outbound() {
    return data_outbound_;
}

void peer_session::announce_tip(hash_digest const& tip) {
    if (tip_announcements_.try_send(hash_digest(tip))) {
        return;
    }
    // Full: replace what the service has not taken. With one producer the
    // slot can only empty in between, and then the send below succeeds.
    std::error_code ec;
    (void)tip_announcements_.try_receive(ec);
    (void)tip_announcements_.try_send(hash_digest(tip));
}

peer_session::tip_channel& peer_session::tip_announcements() {
    return tip_announcements_;
}

void peer_session::announce_fee_filter(uint64_t fee_per_kb) {
    if (fee_filter_changes_.try_send(uint64_t(fee_per_kb))) {
        return;
    }
    // Full: replace what the service has not taken, as announce_tip does.
    std::error_code ec;
    (void)fee_filter_changes_.try_receive(ec);
    (void)fee_filter_changes_.try_send(uint64_t(fee_per_kb));
}

peer_session::fee_filter_channel& peer_session::fee_filter_changes() {
    return fee_filter_changes_;
}

void peer_session::announce_admissions(tx_admissions const& admissions) {
    if (admissions_.try_send(tx_admissions(admissions))) {
        return;
    }
    // Full: replace what the service has not taken, as announce_tip does.
    std::error_code ec;
    (void)admissions_.try_receive(ec);
    (void)admissions_.try_send(tx_admissions(admissions));
}

peer_session::admission_channel& peer_session::admissions() {
    return admissions_;
}

void peer_session::request_mempool() {
    (void)mempool_requests_.try_send(std::monostate{});
}

peer_session::mempool_request_channel& peer_session::mempool_requests() {
    return mempool_requests_;
}

peer_session::inbound_channel& peer_session::messages() {
    return inbound_;
}

awaitable_expected<raw_message> peer_session::receive(std::chrono::steady_clock::time_point deadline) {
    auto executor = co_await ::asio::this_coro::executor;
    auto completion = co_await ::asio::experimental::make_select(
        ::asio::experimental::receive(inbound_),
        ::asio::experimental::after(deadline)
    ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
    auto& [ec, selected] = completion;
    if (ec) {
        // eof: stop() closed the channel; anything else is the wait itself
        // being cancelled. Neither is a message.
        co_return std::unexpected(error::channel_stopped);
    }
    if (selected.index == 1) {
        co_return std::unexpected(error::channel_timeout);
    }
    co_return std::move(*selected.value<0>());
}

peer_session::response_channel& peer_session::block_responses() {
    return block_responses_;
}

peer_session::response_channel& peer_session::addr_responses() {
    return addr_responses_;
}

// =============================================================================
// Properties
// =============================================================================

infrastructure::config::authority const& peer_session::authority() const {
    return authority_;
}

infrastructure::config::endpoint const& peer_session::destination() const {
    return destination_;
}

bool peer_session::has_numeric_authority() const {
    return has_numeric_authority_;
}

bool peer_session::has_peer_address() const {
    return has_numeric_authority_ || authority_.is_overlay();
}

std::string peer_session::authority_with_agent() const {
    if ( ! short_user_agent_.empty()) {
        return std::format("{} {}", destination_.to_string(), short_user_agent_);
    }
    return destination_.to_string();
}

uint32_t peer_session::negotiated_version() const {
    return version_.load();
}

void peer_session::set_negotiated_version(uint32_t value) {
    version_.store(value);
}

domain::message::version::const_ptr peer_session::peer_version() const {
    return peer_version_.load();
}

void peer_session::set_peer_version(domain::message::version::const_ptr value) {
    if (value) {
        short_user_agent_ = summarize_user_agent(value->user_agent());
    }
    peer_version_.store(std::move(value));
}

std::string const& peer_session::short_user_agent() const {
    return short_user_agent_;
}

uint64_t peer_session::nonce() const {
    return nonce_.load();
}

void peer_session::set_nonce(uint64_t value) {
    nonce_.store(value);
}

bool peer_session::notify() const {
    return notify_.load();
}

void peer_session::set_notify(bool value) {
    notify_.store(value);
}

bool peer_session::is_inbound() const {
    return inbound_connection_;
}

bool peer_session::is_outbound() const {
    return !inbound_connection_;
}

bool peer_session::is_full_node() const {
    auto version = peer_version();
    if (!version) {
        return false;  // Unknown, assume not full node
    }

    // BCHN: fClient = !(services & NODE_NETWORK) && !(services & NODE_NETWORK_LIMITED)
    // A full node has NODE_NETWORK or NODE_NETWORK_LIMITED
    auto const services = version->services();
    using svc = domain::message::version::service;
    return (services & svc::node_network) != 0
        || (services & svc::node_network_limited) != 0;
}

bool peer_session::is_client() const {
    return !is_full_node();
}

bool peer_session::is_one_shot() const {
    return one_shot_.load(std::memory_order_relaxed);
}

void peer_session::set_one_shot(bool value) {
    one_shot_.store(value, std::memory_order_relaxed);
}

bool peer_session::has_permission(permission_flags flag) const {
    auto const flags = permission_flags(permission_flags_.load(std::memory_order_relaxed));
    return ::kth::network::has_permission(flags, flag);
}

permission_flags peer_session::permissions() const {
    return permission_flags(permission_flags_.load(std::memory_order_relaxed));
}

void peer_session::set_permissions(permission_flags flags) {
    permission_flags_.store(uint32_t(flags), std::memory_order_relaxed);
}

void peer_session::add_permission(permission_flags flag) {
    auto current = permission_flags_.load(std::memory_order_relaxed);
    auto const new_flags = current | uint32_t(flag);
    permission_flags_.store(new_flags, std::memory_order_relaxed);
}

void peer_session::clear_permission(permission_flags flag) {
    auto current = permission_flags_.load(std::memory_order_relaxed);
    auto const new_flags = current & ~uint32_t(flag);
    permission_flags_.store(new_flags, std::memory_order_relaxed);
}

bool peer_session::is_preferred_download() const {
    // BCHN: fPreferredDownload = (!fInbound || HasPermission(PF_NOBAN))
    //                            && !fOneShot && !fClient
    return (is_outbound() || has_permission(permission_flags::noban))
        && !is_one_shot()
        && !is_client();
}

// =============================================================================
// Statistics (lock-free, benign data races acceptable)
// =============================================================================

size_t peer_session::bytes_received() const {
    return bytes_received_.load(std::memory_order_relaxed);
}

size_t peer_session::bytes_sent() const {
    return bytes_sent_.load(std::memory_order_relaxed);
}

uint32_t peer_session::ping_latency_ms() const {
    return ping_latency_ms_.load(std::memory_order_relaxed);
}

void peer_session::record_ping_sent(uint64_t nonce) {
    // Store time as nanoseconds since steady_clock epoch for lock-free access
    auto const now = std::chrono::steady_clock::now();
    auto const ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    pending_ping_time_ns_.store(ns, std::memory_order_relaxed);
    pending_ping_nonce_.store(nonce, std::memory_order_relaxed);
}

bool peer_session::record_pong_received(uint64_t nonce) {
    auto const expected_nonce = pending_ping_nonce_.load(std::memory_order_relaxed);
    if (expected_nonce == 0 || nonce != expected_nonce) {
        return false;
    }

    auto const sent_ns = pending_ping_time_ns_.load(std::memory_order_relaxed);
    auto const now = std::chrono::steady_clock::now();
    auto const now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    auto const latency_ms = uint32_t((now_ns - sent_ns) / 1'000'000);
    ping_latency_ms_.store(latency_ms, std::memory_order_relaxed);
    pending_ping_nonce_.store(0, std::memory_order_relaxed);
    return true;
}

std::chrono::steady_clock::time_point peer_session::connection_time() const {
    return connection_time_;
}

// =============================================================================
// Misbehavior Scoring
// =============================================================================

bool peer_session::misbehave(int score) {
    auto const new_score = misbehavior_score_.fetch_add(score, std::memory_order_relaxed) + score;
    return new_score >= misbehavior_ban_threshold;
}

int peer_session::misbehavior_score() const {
    return misbehavior_score_.load(std::memory_order_relaxed);
}

// =============================================================================
// BIP155 (addrv2) support
// =============================================================================

bool peer_session::wants_addrv2() const {
    return wants_addrv2_.load(std::memory_order_relaxed);
}

void peer_session::set_wants_addrv2(bool value) {
    wants_addrv2_.store(value, std::memory_order_relaxed);
}

bool peer_session::prefers_headers() const {
    return prefers_headers_.load(std::memory_order_relaxed);
}

void peer_session::set_prefers_headers(bool value) {
    prefers_headers_.store(value, std::memory_order_relaxed);
}

bool peer_session::prefers_compact_blocks() const {
    return prefers_compact_blocks_.load(std::memory_order_relaxed);
}

void peer_session::set_prefers_compact_blocks(bool value) {
    prefers_compact_blocks_.store(value, std::memory_order_relaxed);
}

// =============================================================================
// Internal Coroutines
// =============================================================================

::asio::awaitable<void> peer_session::read_loop() {
    spdlog::debug("[peer_session] read_loop() starting for [{}]", authority());
    while (!stopped()) {
        auto result = co_await read_message();

        if (!result) {
            // 2026-01-28: Debug checkpoints for segfault during header sync.
            // Symptom: crash during "Read error" logging, log truncated mid-IP address
            // e.g., "[peer_session] Read error [3.228.193." then crash
            spdlog::debug("[peer_session] read_loop checkpoint 1: read_message returned error");
            auto const err = result.error();
            spdlog::debug("[peer_session] read_loop checkpoint 2: got error code {}", err.value());
            auto const auth_str = authority().to_string();
            spdlog::debug("[peer_session] read_loop checkpoint 3: got authority {}", auth_str);
            auto const err_msg = err.message();
            spdlog::debug("[peer_session] read_loop checkpoint 4: got error message {}", err_msg);
            spdlog::debug("[peer_session] Read error [{}]: {}", auth_str, err_msg);
            spdlog::debug("[peer_session] read_loop checkpoint 5: logged error, calling stop()");
            stop(err);
            spdlog::debug("[peer_session] read_loop checkpoint 6: stop() returned, co_return");
            co_return;
        }

        // Signal activity to reset inactivity timer
        signal_activity();

        // Hand the message to the inbound channel: a suspended send that
        // waits while the channel is full and completes with broken_pipe once
        // stop() has closed it.
        auto handed = co_await ::asio::experimental::make_select(
            ::asio::experimental::send(inbound_, std::move(*result))
        ).async_wait(strand_, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto& [ec, handed_case] = handed;
        (void)handed_case;

        if (ec) {
            spdlog::debug("[peer_session] Failed to enqueue message [{}]", authority());
            stop(error::channel_stopped);
            co_return;
        }
    }
}

::asio::awaitable<void> peer_session::write_loop() {
    spdlog::debug("[peer_session] write_loop() starting for [{}]", authority());
    auto executor = co_await ::asio::this_coro::executor;
    // Control first: a biased selection takes the first ready case in order.
    ::asio::experimental::channel_select_options options;
    options.biased = true;
    while (!stopped()) {
        auto completion = co_await ::asio::experimental::make_select(
            ::asio::experimental::receive(outbound_),
            ::asio::experimental::receive(data_outbound_)
        ).async_wait(executor, options, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto& [ec, selected] = completion;
        if (ec) {
            // Closed by stop(), or the wait cancelled.
            co_return;
        }
        auto data = selected.index == 0
            ? std::move(*selected.value<0>()) : std::move(*selected.value<1>());

        // Write to socket
        auto [write_ec, bytes_written] = co_await write_exact(::asio::buffer(data));

        // Track bytes sent (before clearing data)
        bytes_sent_.fetch_add(bytes_written, std::memory_order_relaxed);

        // Explicitly release buffer memory before next iteration
        // This prevents leaks when the coroutine is cancelled while waiting on async_receive
        data.clear();
        data.shrink_to_fit();

        if (write_ec) {
            spdlog::debug("[peer_session] Write error [{}]: {}",
                authority(), write_ec.message());
            stop(error::boost_to_error_code(write_ec));
            co_return;
        }

        spdlog::trace("[peer_session] Sent {} bytes to [{}]", bytes_written, authority());
    }
}

::asio::awaitable<void> peer_session::inactivity_timer() {
    spdlog::debug("[peer_session] inactivity_timer() starting for [{}]", authority());
    while (!stopped()) {
        activity_signaled_ = false;
        inactivity_timer_.expires_after(inactivity_timeout_);

        auto [ec] = co_await inactivity_timer_.async_wait(
            ::asio::as_tuple(::asio::use_awaitable));

        if (ec == ::asio::error::operation_aborted) {
            // Timer was cancelled (reset or stop)
            continue;
        }

        if (ec) {
            co_return;
        }

        // Timer expired - check if there was activity
        if (!activity_signaled_.load()) {
            spdlog::debug("[peer_session] Inactivity timeout [{}]", authority());
            stop(error::channel_timeout);
            co_return;
        }
    }
}

::asio::awaitable<void> peer_session::expiration_timer() {
    spdlog::debug("[peer_session] expiration_timer() starting for [{}]", authority());
    expiration_timer_.expires_after(expiration_timeout_);

    auto [ec] = co_await expiration_timer_.async_wait(
        ::asio::as_tuple(::asio::use_awaitable));

    if (ec == ::asio::error::operation_aborted) {
        co_return;
    }

    spdlog::debug("[peer_session] Session expired [{}]", authority());
    stop(error::channel_timeout);
}

awaitable_expected<raw_message> peer_session::read_message(std::chrono::steady_clock::time_point deadline) {
    // With a deadline, every read is cancelled at it (asio::cancel_at, one
    // operation with its own cancellation, not a race against a timer).
    bool const timed = deadline != std::chrono::steady_clock::time_point::max();
    auto read = [&](auto buffer) -> ::asio::awaitable<std::error_code> {
#if defined(KTH_WITH_WEBSOCKET)
        // Its messages arrive decoded by the transport run() pumps; only the
        // run loop reads them, untimed (direct, timed reads are refused).
        if (websocket_) co_return (co_await websocket_->read_exact(buffer)).first;
#endif
#if defined(KTH_BROWSER_NODE)
        // asio::cancel_at arms an asio timer, which nothing in the browser
        // runtime wakes: the read races the runtime's own timer instead.
        if (timed) {
            using namespace ::asio::experimental::awaitable_operators;
            ::kth::steady_timer timer(co_await ::asio::this_coro::executor);
            timer.expires_at(deadline);
            auto raced = co_await (
                ::asio::async_read(socket_, buffer, ::asio::as_tuple(::asio::use_awaitable)) ||
                timer.async_wait(::asio::as_tuple(::asio::use_awaitable)));
            if (raced.index() == 1) {
                co_return make_error_code(error::channel_timeout);
            }
            auto [ec, n] = std::get<0>(raced);
            (void)n;
            co_return ec;
        }
#else
        if (timed) {
            auto [ec, n] = co_await ::asio::async_read(socket_, buffer,
                ::asio::cancel_at(deadline, ::asio::as_tuple(::asio::use_awaitable)));
            (void)n;
            if (ec == ::asio::error::operation_aborted && std::chrono::steady_clock::now() >= deadline) {
                co_return make_error_code(error::channel_timeout);
            }
            co_return ec;
        }
#endif
        auto [ec, n] = co_await ::asio::async_read(socket_, buffer, ::asio::as_tuple(::asio::use_awaitable));
        (void)n;
        co_return ec;
    };

    // Read heading (24 bytes)
    auto const head_ec = co_await read(::asio::buffer(heading_buffer_));

    if (head_ec) {
        if (head_ec == error::channel_timeout) co_return std::unexpected(error::channel_timeout);
        co_return std::unexpected(error::boost_to_error_code(head_ec));
    }

    // Parse heading
    byte_reader reader(heading_buffer_);
    auto head_result = heading::from_data(reader, 0);

    if (!head_result) {
        spdlog::warn("[peer_session] Failed to parse heading from [{}]", authority());
        co_return std::unexpected(error::bad_stream);
    }

    auto const& head = *head_result;

    if (head.magic() != protocol_magic_) {
        spdlog::debug("[peer_session] Invalid magic ({}) from [{}]", head.magic(), authority());
        co_return std::unexpected(error::bad_stream);
    }

    if (head.payload_size() > maximum_payload_) {
        spdlog::debug("[peer_session] Oversized payload ({} bytes) from [{}]",
            head.payload_size(), authority());
        co_return std::unexpected(error::bad_stream);
    }

    // Unknown/unnegotiated discovery frames never allocate a generic BCH-size payload.
    if ((head.command() == "sendwsaddr" && head.payload_size() != 1) ||
        (head.command() == "getwsaddr" && head.payload_size() != 10) ||
        (head.command() == "wsaddr" && head.payload_size() > 16384)) {
        co_return std::unexpected(error::bad_stream);
    }

    // Read payload
    data_chunk payload(head.payload_size());

    if (head.payload_size() > 0) {
        auto const payload_ec = co_await read(::asio::buffer(payload));

        if (payload_ec) {
            if (payload_ec == error::channel_timeout) co_return std::unexpected(error::channel_timeout);
            co_return std::unexpected(error::boost_to_error_code(payload_ec));
        }
    }

    // Validate checksum if required
    if (validate_checksum_ && head.checksum() != bitcoin_checksum(payload)) {
        spdlog::warn("[peer_session] Invalid checksum for {} from [{}]",
            head.command(), authority_with_agent());
        co_return std::unexpected(error::bad_stream);
    }

    // Track bytes received (header + payload)
    bytes_received_.fetch_add(heading::maximum_size() + head.payload_size(), std::memory_order_relaxed);

    spdlog::debug("[peer_session] Received {} from [{}] ({} bytes)",
        head.command(), authority_with_agent(), head.payload_size());

    co_return raw_message{head, std::move(payload)};
}

// =============================================================================
// Direct I/O (for handshake before run() starts)
// =============================================================================

bool peer_session::is_websocket() const {
#if defined(KTH_WITH_WEBSOCKET)
    return bool(websocket_);
#else
    return false;
#endif
}

::asio::awaitable<std::pair<std::error_code, size_t>> peer_session::write_exact(::asio::const_buffer buffer) {
#if defined(KTH_WITH_WEBSOCKET)
    if (websocket_) co_return co_await websocket_->write_exact(buffer);
#endif
    auto [ec, count] = co_await ::asio::async_write(socket_, buffer, ::asio::as_tuple(::asio::use_awaitable));
    co_return std::pair{ec, count};
}

#if defined(KTH_WITH_WEBSOCKET)
awaitable_expected<peer_session::ptr> async_accept_websocket(
    peer_session::socket_type socket, settings const& settings, websocket_server_options options) {
    auto peer = std::make_shared<peer_session>(std::move(socket), settings, true);
    peer->websocket_ = std::make_unique<websocket_transport>(peer->socket_);
    auto ec = co_await ::asio::co_spawn(peer->strand_, peer->websocket_->accept(options), ::asio::use_awaitable);
    if (ec) co_return std::unexpected(error::boost_to_error_code(ec));
    // Scores and bans apply to the client, not to the proxy it came through.
    if (auto client = peer->websocket_->forwarded_client()) {
        peer->authority_ = infrastructure::config::authority(*client, peer->authority_.port());
        peer->destination_ = infrastructure::config::endpoint(peer->authority_);
    }
    co_return peer;
}
#endif

awaitable_expected<raw_message> peer_session::read_message_direct(std::chrono::steady_clock::time_point deadline) {
    // WebSocket peers have their codec pumped by run(): they handshake over the
    // channels, concurrently with it, never with direct reads.
    if (is_websocket()) co_return std::unexpected(error::not_implemented);
    // The timed reads (asio::cancel_at) must complete on a strand, and the
    // caller may be running on the pool, so run them on the session's strand.
    co_return co_await ::asio::co_spawn(strand_,
        [this, deadline]() -> awaitable_expected<raw_message> {
            co_return co_await read_message(deadline);
        },
        ::asio::use_awaitable);
}

void peer_session::signal_activity() {
    activity_signaled_ = true;
    // Cancel and restart the inactivity timer
    inactivity_timer_.cancel();
}

// =============================================================================
// Connection helpers - replace connector/acceptor classes
// =============================================================================

awaitable_expected<peer_session::ptr> async_connect(
    ::asio::any_io_executor executor,
    std::string const& hostname,
    uint16_t port,
    settings const& settings,
    std::chrono::seconds timeout)
{
    using namespace ::asio::experimental::awaitable_operators;

#if defined(KTH_BROWSER_NODE)
    if (settings.browser_bridge_url.empty()) co_return std::unexpected(error::operation_failed);
    peer_session::socket_type socket(executor);
    kth::steady_timer timer(executor, timeout);
    auto result = co_await (
        socket.async_connect(settings.browser_bridge_url, ::asio::as_tuple(::asio::use_awaitable)) ||
        timer.async_wait(::asio::as_tuple(::asio::use_awaitable)));
    if (result.index() == 1) co_return std::unexpected(error::channel_timeout);
    auto [ec] = std::get<0>(result);
    if (ec) co_return std::unexpected(error::boost_to_error_code(ec));
    co_return std::make_shared<peer_session>(std::move(socket), settings, false);
#else
    auto const overlay = overlay_name(hostname, port);
    if ( ! overlay) {
        co_return std::unexpected(overlay.error());
    }
    // Nothing here reaches an I2P destination, and an onion one only through
    // the proxy, as a name: neither goes anywhere else.
    if (*overlay && ((*overlay)->is_i2p() || settings.proxy.empty() || port == 0)) {
        co_return std::unexpected(error::operation_failed);
    }

    if ( ! settings.proxy.empty()) {
#if ! defined(KTH_WITH_SOCKS5)
        // A proxy that cannot be used must never become a direct connection:
        // the node was asked not to show its peers which address it has.
        co_return std::unexpected(error::operation_failed);
#else
        // The proxy answers only once it has reached the destination, which
        // through Tor means building a circuit first.
        auto result = co_await async_socks5_connect(
            executor, settings.proxy, hostname, port, settings.proxy_randomize,
            std::max(timeout, socks5_minimum_deadline));
        if ( ! result) {
            co_return std::unexpected(result.error());
        }

        auto session = std::make_shared<peer_session>(
            std::move(*result), settings, false,
            infrastructure::config::endpoint(hostname, port));
        // A proxy never establishes that a hostname belongs to a whitelisted IP.
        if (session->has_numeric_authority()) {
            auto flags = settings.get_whitelist_permissions(session->authority());
            if (flags != permission_flags::none) {
                session->set_permissions(settings.apply_legacy_whitelist_permissions(flags));
            }
        }
        co_return session;
#endif
    }

    // Try to parse hostname as IP address first (skip DNS for IPs)
    std::error_code ip_parse_ec;
    auto ip_address = ::asio::ip::make_address(hostname, ip_parse_ec);

    ::asio::ip::tcp::endpoint direct_endpoint;
    bool is_ip_address = !ip_parse_ec;

    if (is_ip_address) {
        // Hostname is already an IP address, skip DNS resolution
        direct_endpoint = ::asio::ip::tcp::endpoint(ip_address, port);
        spdlog::trace("[async_connect] {} is an IP address, skipping DNS", hostname);
    } else {
        // Need DNS resolution
        auto resolver = std::make_shared<::asio::ip::tcp::resolver>(executor);

        // DNS resolution timeout (5 seconds should be plenty for DNS)
        auto dns_timer = std::make_shared<::kth::steady_timer>(executor);
        dns_timer->expires_after(std::chrono::seconds(5));

        auto start_time = std::chrono::steady_clock::now();
        spdlog::debug("[async_connect] Starting DNS resolution for {} with 5s timeout", hostname);

        // Use a channel to get the first result (DNS or timeout)
        auto result_channel = std::make_shared<concurrent_channel<
            std::variant<
                std::tuple<std::error_code, ::asio::ip::tcp::resolver::results_type>,
                std::error_code
            >
        >>(executor, 1);

        // Spawn DNS resolution
        ::asio::co_spawn(executor, [resolver, hostname, port, result_channel]() -> ::asio::awaitable<void> {
            auto [ec, endpoints] = co_await resolver->async_resolve(
                hostname, std::to_string(port), ::asio::as_tuple(::asio::use_awaitable));
            result_channel->try_send(std::error_code{},
                std::variant<std::tuple<std::error_code, ::asio::ip::tcp::resolver::results_type>, std::error_code>{
                    std::make_tuple(ec, endpoints)});
        }, ::asio::detached);

        // Spawn timer
        ::asio::co_spawn(executor, [dns_timer, result_channel]() -> ::asio::awaitable<void> {
            auto [ec] = co_await dns_timer->async_wait(::asio::as_tuple(::asio::use_awaitable));
            if (!ec) {
                result_channel->try_send(std::error_code{},
                    std::variant<std::tuple<std::error_code, ::asio::ip::tcp::resolver::results_type>, std::error_code>{
                        std::make_error_code(std::errc::timed_out)});
            }
        }, ::asio::detached);

        // Wait for first result
        auto [recv_ec, result] = co_await result_channel->async_receive(
            ::asio::as_tuple(::asio::use_awaitable));

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_time).count();

        // Cancel whichever didn't complete
        resolver->cancel();
        dns_timer->cancel();

        if (recv_ec) {
            spdlog::debug("[async_connect] DNS channel error for {}: {}", hostname, recv_ec.message());
            co_return std::unexpected(error::resolve_failed);
        }

        // Check which result we got
        if (result.index() == 1) {
            // Timeout
            spdlog::debug("[async_connect] DNS resolution for {} timed out after {}ms", hostname, elapsed);
            co_return std::unexpected(error::resolve_failed);
        }

        auto [resolve_ec, endpoints] = std::get<0>(result);
        spdlog::debug("[async_connect] DNS completed for {} in {}ms, ec={}", hostname, elapsed, resolve_ec.message());

        if (resolve_ec) {
            spdlog::debug("[async_connect] Failed to resolve {}: {}", hostname, resolve_ec.message());
            co_return std::unexpected(error::resolve_failed);
        }

        // Use first resolved endpoint
        direct_endpoint = *endpoints.begin();
    }

    // Connect with a timeout: one operation cancelled by its own timer
    // (asio::cancel_after), not a parallel group racing a timer. The timer
    // wait and the connect complete without synchronisation between them,
    // so asio requires both to run on a strand; the caller's executor is
    // usually the thread pool, so the connect gets its own strand here.
    ::asio::ip::tcp::socket socket(executor);
    ::asio::strand<::asio::any_io_executor> connect_strand(executor);
    auto const connect_ec = co_await ::asio::co_spawn(connect_strand,
        [&]() -> ::asio::awaitable<std::error_code> {
            auto [ec] = co_await socket.async_connect(direct_endpoint,
                ::asio::cancel_after(timeout, ::asio::as_tuple(::asio::use_awaitable)));
            co_return ec;
        },
        ::asio::use_awaitable);

    if (connect_ec == ::asio::error::operation_aborted) {
        spdlog::debug("[async_connect] Connection to {}:{} timed out", hostname, port);
        co_return std::unexpected(error::channel_timeout);
    }

    if (connect_ec) {
        spdlog::debug("[async_connect] Failed to connect to {}:{}: {}",
            hostname, port, connect_ec.message());
        co_return std::unexpected(error::boost_to_error_code(connect_ec));
    }

    spdlog::debug("[async_connect] Connected to {}:{}", hostname, port);
    spdlog::debug("[async_connect] Creating peer_session...");
    // Outbound connection (we connected to them)
    auto session = std::make_shared<peer_session>(std::move(socket), settings, /*inbound=*/false);
    spdlog::debug("[async_connect] peer_session created, authority: {}", session->authority());

    // Apply whitelist permissions (BCHN-style)
    auto flags = settings.get_whitelist_permissions(session->authority());
    if (flags != permission_flags::none) {
        flags = settings.apply_legacy_whitelist_permissions(flags);
        session->set_permissions(flags);
        spdlog::debug("[async_connect] Applied whitelist permissions to [{}]: {}",
            session->authority(), uint32_t(flags));
    }

    co_return session;
#endif
}

#if defined(KTH_WITH_I2P)
awaitable_expected<peer_session::ptr> async_connect(
    ::asio::any_io_executor executor,
    std::string const& hostname,
    uint16_t port,
    settings const& settings,
    std::chrono::seconds timeout,
    std::shared_ptr<sam_session> sam)
{
    // Anything but a valid I2P name takes the route above, refusals included.
    auto const overlay = overlay_name(hostname, port);
    if ( ! overlay || ! *overlay || ! (*overlay)->is_i2p()) {
        co_return co_await async_connect(executor, hostname, port, settings, timeout);
    }
    // Only the bridge reaches an I2P destination, and SAM 3.1 has no ports.
    if ( ! sam || port != 0) {
        co_return std::unexpected(error::operation_failed);
    }
    auto const peer = **overlay;
    auto stream = co_await sam->connect(peer,
        std::max<std::chrono::steady_clock::duration>(timeout, sam_minimum_deadline));
    if ( ! stream) {
        co_return std::unexpected(stream.error());
    }
    co_return std::make_shared<peer_session>(std::move(*stream), settings, false,
        infrastructure::config::endpoint(peer));
}
#endif

awaitable_expected<peer_session::ptr> async_connect(
    ::asio::any_io_executor executor,
    infrastructure::config::authority const& authority,
    settings const& settings,
    std::chrono::seconds timeout)
{
    co_return co_await async_connect(
        executor,
        authority.to_hostname(),
        authority.port(),
        settings,
        timeout);
}

awaitable_expected<peer_session::ptr> async_accept(
    ::asio::ip::tcp::acceptor& acceptor,
    settings const& settings)
{
#if defined(KTH_BROWSER_NODE)
    co_return std::unexpected(error::operation_failed);
#else
    auto [ec, socket] = co_await acceptor.async_accept(
        ::asio::as_tuple(::asio::use_awaitable));

    if (ec) {
        if (ec == ::asio::error::operation_aborted) {
            co_return std::unexpected(error::service_stopped);
        }
        spdlog::debug("[async_accept] Accept failed: {}", ec.message());
        co_return std::unexpected(error::boost_to_error_code(ec));
    }

    boost_code peer_ec;
    auto const endpoint = socket.remote_endpoint(peer_ec);
    if (!peer_ec) {
        spdlog::debug("[async_accept] Accepted connection from {}:{}",
            endpoint.address().to_string(), endpoint.port());
    }

    // Inbound connection (they connected to us)
    auto session = std::make_shared<peer_session>(std::move(socket), settings, /*inbound=*/true);

    // Apply whitelist permissions (BCHN-style)
    auto flags = settings.get_whitelist_permissions(session->authority());
    if (flags != permission_flags::none) {
        flags = settings.apply_legacy_whitelist_permissions(flags);
        session->set_permissions(flags);
        spdlog::debug("[async_accept] Applied whitelist permissions to [{}]: {}",
            session->authority(), uint32_t(flags));
    }

    co_return session;
#endif
}

awaitable_expected<::asio::ip::tcp::acceptor> async_listen(
    ::asio::any_io_executor executor,
    uint16_t port)
{
#if defined(KTH_BROWSER_NODE)
    co_return std::unexpected(error::operation_failed);
#else
    try {
        ::asio::ip::tcp::acceptor acceptor(executor);

        // Open, set options, bind, listen
        acceptor.open(::asio::ip::tcp::v6());
        acceptor.set_option(::asio::ip::tcp::acceptor::reuse_address(true));
        acceptor.set_option(::asio::ip::v6_only(false));  // Accept both IPv4 and IPv6

        acceptor.bind(::asio::ip::tcp::endpoint(::asio::ip::tcp::v6(), port));
        acceptor.listen(::asio::socket_base::max_listen_connections);

        spdlog::info("[async_listen] Listening on port {}", port);
        co_return std::move(acceptor);

    } catch (std::system_error const& e) {
        spdlog::error("[async_listen] Failed to listen on port {}: {}", port, e.what());
        co_return std::unexpected(error::boost_to_error_code(e.code()));
    }
#endif
}

} // namespace kth::network
