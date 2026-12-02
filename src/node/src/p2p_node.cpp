// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/p2p_node.hpp>

#include <kth/node/detail/block_announcements.hpp>
#include <kth/node/detail/outbound_connections.hpp>
#include <kth/node/detail/scope_action.hpp>
#include <kth/node/detail/fee_filter.hpp>
#include <kth/node/detail/header_ingest.hpp>
#if defined(KTH_WITH_BLOOM_FILTERS)
#include <kth/node/detail/bloom_filters.hpp>
#endif
#include <kth/node/detail/tx_relay.hpp>
#include <kth/node/sync/compact_blocks.hpp>
#if defined(KTH_WITH_NEUTRINO)
#include <kth/node/detail/compact_filters.hpp>
#endif
#include <kth/node/detail/tx_announcements.hpp>
#include <kth/node/detail/self_announcement.hpp>
#include <kth/node/detail/ws_discovery_task.hpp>

#include <algorithm>
#include <optional>
#include <set>

#if defined(KTH_WITH_I2P)
#include <kth/network/sam.hpp>
#endif

#include <kth/node/handlers/ping.hpp>
#include <kth/node/handlers/pong.hpp>

#include <asio/as_tuple.hpp>
#include <asio/deferred.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/use_awaitable.hpp>
#include <fmt/format.h>

namespace kth::node {
using namespace kth::network;

using namespace ::asio::experimental::awaitable_operators;
using namespace std::chrono_literals;

namespace {

// The address this node gives `peer` as its own, or none. A WebSocket peer is
// given none: it cannot dial a TCP endpoint.
std::optional<infrastructure::message::network_address> announced_address(
        settings const& config, peer_session const& peer) {
    auto const version = peer.peer_version();
    if (peer.is_websocket() || ! version) {
        return std::nullopt;
    }
    return detail::announced_address(config, peer.authority().to_network_address(),
        version->address_receiver(), uint32_t(zulu_time()));
}

} // namespace

// =============================================================================
// P2P Node implementation
// =============================================================================

p2p_node::p2p_node(network::settings const& settings)
    : settings_(settings)
    , pool_("network", thread_ceiling(settings.threads))  // default 4, 0 = all cores
    , manager_(pool_.get_executor())
    , peer_db_(settings.peers_file, settings.host_pool_capacity)
#if defined(KTH_WITH_I2P)
    , sam_(settings.i2psam.empty() ? nullptr : std::make_unique<sam_session>(
        pool_.get_executor(), settings.i2psam,
        settings.i2p_private_key_file.empty()
            ? settings.peers_file.parent_path() / "i2p_private_key"
            : settings.i2p_private_key_file,
        settings.i2p_accept_incoming,
        std::max(90s, std::chrono::seconds(settings.connect_timeout_seconds))))
#endif
    , top_block_({null_hash, 0})
    , new_peer_channel_(std::make_unique<concurrent_channel<peer_event>>(pool_.get_executor(), 100))
    , stop_signal_(std::make_unique<concurrent_event_channel>(pool_.get_executor(), 1))
    , peer_notification_channel_(std::make_unique<select_channel<peer_notification>>(100))
    // One slot: this is a doorbell, and a second ring while the first is
    // unanswered says nothing the first does not.
    , block_announcement_channel_(std::make_unique<concurrent_channel<blocks_announced>>(pool_.get_executor(), 1))
    , header_ingest_(std::make_unique<detail::header_ingest_channels>(pool_.get_executor()))
    , tx_relay_(std::make_unique<detail::tx_relay_channels>())
#if defined(KTH_WITH_NEUTRINO)
    , compact_filters_(std::make_unique<detail::compact_filter_channels>())
#endif
{
    ws_discovery_ = std::make_unique<detail::ws_discovery_inbox>();
    spdlog::debug("[p2p_node] p2p_node constructor - thread pool size: {}", pool_.size());
    // Register default message handlers using typed registration
    // The make_handler<> wrapper handles parsing automatically
    dispatcher_.register_handler<domain::message::ping>(handlers::ping::handle);
    dispatcher_.register_handler<domain::message::pong>(handlers::pong::handle);
    // BIP130: the peer wants new blocks announced with headers.
    dispatcher_.register_handler<domain::message::send_headers>(
        typed_message_handler_fn<domain::message::send_headers>(
            [](peer_session& peer, domain::message::send_headers const&) -> ::asio::awaitable<message_result> {
                peer.set_prefers_headers(true);
                co_return message_result::handled;
            }));
    // BIP152: the peer wants new blocks announced with a cmpctblock (high
    // bandwidth), or no longer does. Version 1 is the only one this node
    // speaks; a sendcmpct of another version leaves what was recorded.
    dispatcher_.register_handler<domain::message::send_compact>(
        typed_message_handler_fn<domain::message::send_compact>(
            [](peer_session& peer, domain::message::send_compact const& request) -> ::asio::awaitable<message_result> {
                if (request.version() == 1) {
                    peer.set_prefers_compact_blocks(request.high_bandwidth_mode());
                }
                co_return message_result::handled;
            }));
}

p2p_node::~p2p_node() {
    spdlog::debug("[p2p_node] destructor starting");
    stop();
    spdlog::debug("[p2p_node] destructor - stop() done, calling join()...");
    join();
    spdlog::debug("[p2p_node] destructor done");
}

::asio::awaitable<code> p2p_node::start() {
    if (settings_.ws_enabled) {
#if !defined(KTH_WITH_WEBSOCKET)
        spdlog::error("[p2p_node] net.ws_enabled requires a build with KTH_WITH_WEBSOCKET=ON");
        co_return error::operation_failed;
#else
        std::error_code address_error;
        (void)::asio::ip::make_address(settings_.ws_bind, address_error);
        if (address_error || settings_.ws_port == 0 || settings_.ws_max_connections == 0 ||
            settings_.ws_max_connections > 1024 || settings_.ws_handshake_seconds == 0 ||
            settings_.ws_handshake_seconds > 60 || settings_.ws_path.empty() ||
            settings_.ws_path.front() != '/' || settings_.ws_path.size() > 1024 ||
            settings_.ws_origins.empty()) {
            spdlog::error("[p2p_node] Invalid WebSocket bind, path, Origin policy, limits or timeout");
            co_return error::operation_failed;
        }
        for (auto const& proxy : settings_.ws_trusted_proxies) {
            std::error_code proxy_error;
            (void)::asio::ip::make_address(proxy, proxy_error);
            if (proxy_error) {
                spdlog::error("[p2p_node] Invalid WebSocket trusted proxy address: {}", proxy);
                co_return error::operation_failed;
            }
        }
#endif
    }
    if (settings_.ws_public_endpoints.size() > network::ws_discovery::maximum_endpoints) {
        spdlog::error("[p2p_node] Too many explicitly advertised WebSocket endpoints");
        co_return error::operation_failed;
    }
    if (settings_.ws_discovery) {
        auto now = static_cast<uint32_t>(zulu_time());
        if (settings_.ws_discovery_legacy_agent && !network::ws_discovery::advertise(settings_.user_agent)) {
            spdlog::error("[p2p_node] User agent is too long for WebSocket discovery negotiation");
            co_return error::operation_failed;
        }
        for (auto const& url : settings_.ws_public_endpoints) {
            if (!network::ws_discovery::from_url(url, now + network::ws_discovery::maximum_ttl,
                    now, settings_.ws_allow_private)) {
                spdlog::error("[p2p_node] Invalid or nonpublic WebSocket advertised endpoint: {}", url);
                co_return error::operation_failed;
            }
        }
    } else if (!settings_.ws_public_endpoints.empty()) {
        spdlog::error("[p2p_node] net.ws_public_endpoints requires net.ws_discovery=true");
        co_return error::operation_failed;
    }
    // One transition, and this object is single-use.
    //
    // A stop closes new_peer_channel_, stop_signal_ and peer_notification_channel_
    // — built once, in the constructor's init list, and never rebuilt — and
    // join() on an asio::thread_pool is terminal. A second start was nonetheless
    // ADMITTED, because the service state said "not running" after every stop, so
    // the call
    // returned success and then ran on closed channels over a pool that could
    // not serve it.
    //
    // Supporting restart would mean rebuilding the pool, the channels and the
    // tasks, not clearing flags. Until something does that, this refuses.
    // ONE atomic step. `created → running` is the only admission there is, so a
    // second start finds something other than `created` and is refused — and the
    // value it found says why.
    //
    // Nothing to serialise: the admission and the active state are the same word,
    // so a stop() racing this either wins the transition or loses it. It cannot
    // land between two of them, because there is only one.
    auto expected = lifecycle_state::fresh;
    if ( ! lifecycle_.compare_exchange_strong(expected, lifecycle_state::active,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        if (expected == lifecycle_state::stopped) {
            spdlog::error("[p2p_node] start() refused: this node was already stopped.");
        } else {
            spdlog::error("[p2p_node] start() refused: this node has already been started once. "
                "A p2p_node is single-use — its channels and thread pool do not come back.");
        }
        co_return error::operation_failed;
    }

    // Load peer database (unified storage for hosts, bans, and reputation)
    if (!peer_db_.load()) {
        spdlog::warn("[p2p_node] Failed to load peer database, starting fresh");
        // Try to import from legacy files
        auto imported_hosts = peer_db_.import_hosts_cache(settings_.hosts_file);
        auto imported_bans = peer_db_.import_banlist(settings_.banlist_file);
        if (imported_hosts > 0 || imported_bans > 0) {
            spdlog::info("[p2p_node] Imported {} hosts and {} bans from legacy files",
                imported_hosts, imported_bans);
        }
    }

    auto const [available, banned] = peer_db_.count_by_status();
    spdlog::info("[p2p_node] Loaded {} peers ({} available, {} banned)",
        peer_db_.size(), available, banned);

    // Seed if needed
    if (available < settings_.host_pool_capacity / 2) {
        co_await run_seeding();
    }

    seeded_ = true;
    co_return error::success;
}

::asio::awaitable<code> p2p_node::run() {
    spdlog::debug("[p2p_node] run() STARTING");

    if (stopped()) {
        spdlog::debug("[p2p_node] run() - already stopped");
        co_return error::service_stopped;
    }

    // WebSocket discovery resolves the names its peers announce with the
    // system's resolver, which no proxy carries. The parser refuses the pair;
    // settings built without it get here.
    if ( ! settings_.proxy.empty() && settings_.ws_discovery) {
        spdlog::error("[p2p_node] run() refused: net.ws_discovery is not allowed with net.proxy.");
        co_return error::operation_failed;
    }

    // Admitted once, like start(). A second run() would spawn every network task
    // again -- among them the status task, and two coroutines waiting on the one
    // status_timer_ means a cancellation ends whichever happens to be waiting.
    //
    // Its own flag rather than a fourth lifecycle state: nothing pairs with this
    // one. No stop reads it, and it is not published together with anything, so
    // folding it into that word would make the transition table describe two
    // unrelated things.
    if (run_admitted_.exchange(true, std::memory_order_acq_rel)) {
        spdlog::error("[p2p_node] run() refused: this node is already running.");
        co_return error::operation_failed;
    }

    // Run all network tasks in parallel using task_group on pool_ executor.
    // We use task_group instead of && operator because && runs all coroutines
    // on the caller's executor (which may be single-threaded). task_group
    // uses pool_.get_executor() which has multiple threads, allowing true
    // parallelism and proper coroutine scheduling.
    task_group network_tasks("network_tasks", pool_.get_executor());

#if defined(KTH_WITH_I2P)
    if (sam_) {
        network_tasks.spawn("i2p_session", [this]() -> ::asio::awaitable<void> {
            co_await sam_->run();
        });
        if (settings_.i2p_accept_incoming) {
            network_tasks.spawn("i2p_inbound", [this]() -> ::asio::awaitable<void> {
                co_await run_i2p_inbound();
            });
        }
    }
#endif

    spdlog::debug("[p2p_node] Spawning peer_supervisor...");
    network_tasks.spawn("peer_supervisor", [this]() -> ::asio::awaitable<void> {
        spdlog::debug("[p2p_node] peer_supervisor coroutine starting");
        co_await peer_supervisor();
        spdlog::debug("[p2p_node] peer_supervisor coroutine finished");
    });

    spdlog::debug("[p2p_node] Spawning run_inbound...");
    network_tasks.spawn("run_inbound", [this]() -> ::asio::awaitable<void> {
        spdlog::debug("[p2p_node] run_inbound coroutine starting");
        co_await run_inbound();
        spdlog::debug("[p2p_node] run_inbound coroutine finished");
    });

    spdlog::debug("[p2p_node] Spawning run_outbound...");
    network_tasks.spawn("run_outbound", [this]() -> ::asio::awaitable<void> {
        spdlog::debug("[p2p_node] run_outbound coroutine starting");
        co_await run_outbound();
        spdlog::debug("[p2p_node] run_outbound coroutine finished");
    });

    network_tasks.spawn("websocket_inbound", [this]() -> ::asio::awaitable<void> {
        co_await run_websocket_inbound();
    });

    network_tasks.spawn("websocket_discovery", [this]() -> ::asio::awaitable<void> {
        co_await ::asio::co_spawn(::asio::make_strand(pool_.get_executor()),
            run_websocket_discovery(), ::asio::use_awaitable);
    });

    // Wait for supervisor to be ready before connecting manual peers
    while (!supervisor_ready_.load(std::memory_order_acquire) && !stopped()) {
        co_await ::asio::post(pool_.get_executor(), ::asio::use_awaitable);
    }

    // One owner per configured endpoint, independent of the discovered-peer
    // target. Its session completion is a retained event, not a shared-state
    // poll or a sync-layer notification that another consumer might take.
    std::set<std::pair<std::string, uint16_t>> configured;
    for (auto const& peer : settings_.peers) {
        if ( ! configured.emplace(peer.host(), peer.port()).second) continue;
        network_tasks.spawn(fmt::format("configured_{}:{}", peer.host(), peer.port()),
            ::asio::co_spawn(::asio::make_strand(pool_.get_executor()),
                maintain_configured_peer(peer.host(), peer.port()), ::asio::use_awaitable));
    }

    spdlog::debug("[p2p_node] All tasks spawned, waiting on join...");
    // Wait for all tasks to complete (i.e., until stop() is called)
    co_await network_tasks.join();
    spdlog::debug("[p2p_node] run() ENDED - all tasks completed");

    co_return error::success;
}

void p2p_node::stop() {
    // ONE atomic step, and the value it replaces says what this stop has to do.
    auto const previous = lifecycle_.exchange(lifecycle_state::stopped, std::memory_order_acq_rel);

    if (previous == lifecycle_state::stopped) {
        return;             // someone else already did all of this
    }

    // The event form of what the exchange above just published. Before any
    // channel is closed below, so a task woken by the token reads stopped() as
    // true. std::stop_source is thread safe; a stop callback that is still
    // running when this returns holds nothing of this object.
    stop_source_.request_stop();
#if defined(KTH_WITH_I2P)
    if (sam_) sam_->stop();
#endif
    if (previous == lifecycle_state::fresh) {
        // Nothing was ever running, so there is nothing to cancel, stop or save —
        // but the claim above stands, and it is what refuses a later start.
        return;
    }

    supervisor_ready_ = false;  // Not for restart: see start(), which refuses one.

    // Before the channel cancellations below, and after the stopped state is
    // published, so a wake
    // that lands before the timer is armed is covered by the loop's own re-read.
    wake_status_task();

    // Cancel and close channels - cancel() wakes up pending async ops, close() alone does NOT!
    if (stop_signal_) {
        stop_signal_->cancel();
        stop_signal_->close();
    }

    // Close the new peer channel to wake up peer_supervisor
    if (new_peer_channel_) {
        new_peer_channel_->cancel();
        new_peer_channel_->close();
    }

    // Close the peer notification channel to wake up sync layer
    if (peer_notification_channel_) {
        peer_notification_channel_->close();
    }

    // Same for the announcement doorbell: the bridge that answers it waits on
    // this and on nothing else, so a channel left open is a task join() waits
    // for forever. The registered hashes go with it — a stopping node owes no
    // follow-up to anybody.
    if (block_announcement_channel_) {
        block_announcement_channel_->cancel();
        block_announcement_channel_->close();
    }
    {
        std::lock_guard<std::mutex> const guard(announced_blocks_mutex_);
        announced_blocks_.clear();
        announced_blocks_overflowed_ = false;
    }

    // And the header ingest's channels: its owner task waits on them, and
    // nothing submitted is owed to anybody once the node is stopping.
    if (header_ingest_) {
        header_ingest_->close();
    }

    // The transaction relay's too: its owner waits on it, and a stopping node
    // asks nobody for anything.
    if (tx_relay_) {
        tx_relay_->close();
    }
#if defined(KTH_WITH_NEUTRINO)
    // The compact filter index waits on these the same way.
    if (compact_filters_) {
        compact_filters_->close();
    }
#endif
    ws_discovery_->commands.close();

    // Stop acceptor - this causes run_inbound() to exit
    if (acceptor_) {
        std::error_code ec;
        acceptor_->close(ec);
    }

    // Stop all peers - this causes peer->run() to exit, which allows
    // peer_supervisor's peer_tasks.join() to complete
    manager_.stop_all();

    // Save peer database (unified storage)
    if (!peer_db_.save()) {
        spdlog::warn("[p2p_node] Failed to save peer database on shutdown");
    }

    // NOTE: We do NOT call pool_.stop() here!
    // With structured concurrency, all coroutines will complete naturally:
    // 1. run_inbound() exits (acceptor closed)
    // 2. run_outbound() exits (the node is stopped)
    // 3. peer_supervisor() exits after peer_tasks.join() completes
    // 4. run() returns, then join() can complete
    // Calling pool_.stop() here would abort pending work and prevent clean shutdown.
}

void p2p_node::join() {
    pool_.join();
}

// Properties
// -----------------------------------------------------------------------------

network::settings const& p2p_node::network_settings() const {
    return settings_;
}

bool p2p_node::stopped() const {
    // Anything that is not `active` counts as stopped, which is what every caller
    // and every loop condition means by it: `fresh` has not started and `stopped`
    // has finished.
    return lifecycle_.load(std::memory_order_acquire) != lifecycle_state::active;
}

std::stop_token p2p_node::stop_token() const {
    return stop_source_.get_token();
}

size_t p2p_node::connection_count() const {
    return manager_.count_snapshot();
}

threadpool& p2p_node::thread_pool() {
    return pool_;
}

message_dispatcher& p2p_node::dispatcher() {
    return dispatcher_;
}

void p2p_node::ban_peer(
    peer_session::ptr const& peer,
    std::chrono::seconds duration,
    ban_reason reason)
{
    if (peer) {
        if (peer->has_peer_address()) {
            peer_db_.ban(peer->authority(), duration, reason);
        }
        peer->stop(error::channel_stopped);
    }
}

bool p2p_node::is_banned(infrastructure::config::authority const& authority) const {
    return peer_db_.is_banned(authority);
}

// =============================================================================
// Peer Database
// =============================================================================

peer_database& p2p_node::peer_db() {
    return peer_db_;
}

peer_database const& p2p_node::peer_db() const {
    return peer_db_;
}

bool p2p_node::report_misbehavior(
    peer_session::ptr const& peer,
    int score,
    std::string_view reason)
{
    if ( ! peer) {
        return false;
    }
    if ( ! reason.empty()) {
        spdlog::debug("[p2p_node] Misbehavior from [{}]: {} (score +{})",
            peer->destination(), reason, score);
    }
    // A peer reached through the proxy by hostname has no numeric address, so it
    // gets no record: two of them would share the unspecified address's. A report
    // that would ban a numeric peer on its own disconnects it instead.
    if ( ! peer->has_peer_address()) {
        if (score < peer_session::misbehavior_ban_threshold) {
            return false;
        }
        peer->stop();
        return true;
    }
    bool banned = peer_db_.add_misbehavior(peer->authority(), score);
    if (banned) {
        // Disconnect the peer when they get banned
        peer->stop();
    }
    return banned;
}

bool p2p_node::report_misbehavior(
    infrastructure::config::authority const& authority,
    int score,
    std::string_view reason)
{
    if (!reason.empty()) {
        spdlog::debug("[p2p_node] Misbehavior from [{}]: {} (score +{})",
            authority.to_string(), reason, score);
    }

    // add_misbehavior auto-bans when threshold is reached and returns true if banned
    return peer_db_.add_misbehavior(authority, score);
}

void p2p_node::record_peer_performance(
    peer_session::ptr const& peer,
    uint32_t blocks,
    uint32_t time_ms)
{
    if ( ! peer || ! peer->has_peer_address()) {
        return;
    }
    peer_db_.record_block_download(peer->authority(), blocks, time_ms);
}

void p2p_node::record_peer_performance(
    infrastructure::config::authority const& authority,
    uint32_t blocks,
    uint32_t time_ms)
{
    peer_db_.record_block_download(authority, blocks, time_ms);
}

bool p2p_node::is_slow_peer(infrastructure::config::authority const& authority,
                             double threshold_ms) const
{
    return peer_db_.is_slow_peer(authority, threshold_ms);
}

double p2p_node::get_peer_speed(infrastructure::config::authority const& authority) const
{
    return peer_db_.get_peer_speed(authority);
}

// =============================================================================
// Message Dispatcher implementation
// =============================================================================

::asio::awaitable<bool> message_dispatcher::dispatch(peer_session& peer, raw_message const& msg) {
    auto const& command = msg.heading.command();

    spdlog::debug("[dispatcher] Dispatching '{}' from [{}]", command, peer.authority_with_agent());

    // A served request is queued for the peer's service, never answered here:
    // the read loop does not wait on the peer's data queue. Admission is
    // bounded, and a peer with that many requests pending is disconnected —
    // the request is refused by ending the connection that carries it.
    if (served_handlers_.contains(command)) {
        if (peer.served_requests().try_send(raw_message(msg))) {
            co_return true;
        }
        spdlog::debug("[dispatcher] [{}] has {} requests pending; disconnecting",
            peer.authority(), peer_session::served_requests_capacity);
        co_return false;
    }

    // Look for specific handler
    auto it = handlers_.find(command);
    if (it != handlers_.end()) {
        auto result = co_await it->second(peer, msg);
        switch (result) {
            case message_result::disconnect:
                co_return false;
            case message_result::continue_processing:
            case message_result::handled:
                co_return true;
            case message_result::not_handled:
                // Fall through to default handler
                break;
        }
    }

    // Try default handler
    if (default_handler_) {
        auto result = co_await default_handler_(peer, msg);
        co_return result != message_result::disconnect;
    }

    // No handler - just continue
    spdlog::trace("[dispatcher] Unhandled message '{}' from [{}]", command, peer.authority_with_agent());
    co_return true;
}

void message_dispatcher::set_tip_announcement_handler(tip_announcement_fn handler) {
    tip_announcement_ = std::move(handler);
}

void message_dispatcher::set_fee_filter_handler(fee_filter_fn handler) {
    fee_filter_ = std::move(handler);
}

void message_dispatcher::set_fee_filter_draw(unit_draw_fn draw) {
    fee_filter_draw_ = std::move(draw);
}

void message_dispatcher::set_tx_announcement_handler(detail::tx_announcement_sources sources) {
    tx_announcement_ = std::move(sources);
}

::asio::awaitable<void> message_dispatcher::serve(peer_session& peer) {
    using detail::fee_filter_schedule;
    auto executor = co_await ::asio::this_coro::executor;
    // Requests before announcements when both are ready: a request was the
    // peer's own, and the owed tip only grows more current while it waits.
    ::asio::experimental::channel_select_options options;
    options.biased = true;
    std::optional<hash_digest> last_announced;

    // This peer's fee filter schedule, owned here. The first is due at once;
    // without a handler none is ever due.
    fee_filter_schedule fee_filter;
    auto const fee_filter_due = [&] {
        return fee_filter_ ? fee_filter.due() : fee_filter_schedule::time_point::max();
    };
    auto const draw = [this] { return fee_filter_draw_ ? fee_filter_draw_() : detail::unit_draw(); };

    // This peer's transaction announcements, owned here: only when the node
    // announces and the peer's version asked for transactions. Owed what is
    // admitted from now on.
    using detail::tx_announcement_schedule;
    std::optional<tx_announcement_schedule> announcing;
    // The last admission the peer is not owed: those before it connected, and
    // those that passed while it asked for no transactions. A schedule starts
    // after it.
    uint64_t not_owed = 0;
    if (tx_announcement_.last) {
        not_owed = co_await tx_announcement_.last();
    }
    if (tx_announcement_.last && peer.peer_version() && peer.peer_version()->relay()) {
        announcing.emplace(peer.is_inbound(), not_owed);
    }
    auto const announcement_due = [&] {
        return announcing ? announcing->due() : tx_announcement_schedule::time_point::max();
    };
    // Outbound peers' interval is half the inbound one (BCHN).
    auto const trickle_delay = [&](bool inbound) {
        return std::chrono::duration_cast<tx_announcement_schedule::clock::duration>(detail::poisson_delay(
            inbound ? detail::inventory_broadcast_interval
                    : detail::inventory_broadcast_interval / 2, draw()));
    };
    auto const announcement_delay = [&] { return trickle_delay(announcing->inbound()); };

    // A `mempool` the read loop let through (BIP35) is answered at the peer's
    // next trickle, as BCHN answers it, whether or not the peer's version
    // asked for transactions. Requests until then are one.
    std::optional<tx_announcement_schedule::time_point> mempool_due;
    auto const mempool_answer_due = [&] {
        return mempool_due.value_or(tx_announcement_schedule::time_point::max());
    };

    while (true) {
        // One deadline for both schedules; what is due is decided on waking.
        auto completion = co_await ::asio::experimental::make_select(
            ::asio::experimental::receive(peer.served_requests()),
            ::asio::experimental::receive(peer.tip_announcements()),
            ::asio::experimental::receive(peer.fee_filter_changes()),
            ::asio::experimental::receive(peer.admissions()),
            ::asio::experimental::receive(peer.mempool_requests()),
            ::asio::experimental::after(std::min({fee_filter_due(), announcement_due(), mempool_answer_due()}))
        ).async_wait(executor, options, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto& [ec, selected] = completion;
        if (ec) {
            // eof: the session stopped and closed the queues.
            co_return;
        }
        if (selected.index == 3) {
            // A peer whose version asked for no transactions is announced them
            // from the admission after it loads or clears a filter (BIP37):
            // this one, when the filter came before it.
            auto const& admissions = *selected.value<3>();
            if ( ! announcing && tx_announcement_.last && peer.tx_inventory().relay_requested()) {
                announcing.emplace(peer.is_inbound(), not_owed);
            }
            if (announcing) {
                auto const now = tx_announcement_schedule::clock::now();
                announcing->on_admitted(admissions, now, announcement_delay());
            } else {
                not_owed = std::max(not_owed, admissions.last);
            }
            continue;
        }
        if (selected.index == 4) {
            if (tx_announcement_.pool && ! mempool_due) {
                mempool_due = tx_announcement_schedule::clock::now() + trickle_delay(peer.is_inbound());
            }
            continue;
        }
        if (selected.index == 5 && mempool_answer_due() <= tx_announcement_schedule::clock::now()) {
            mempool_due.reset();
            co_await answer_mempool(peer, announcing ? &*announcing : nullptr);
            continue;
        }
        if (selected.index == 5 && announcement_due() <= tx_announcement_schedule::clock::now()) {
            co_await announce_transactions(peer, *announcing);
            announcing->on_announced(tx_announcement_schedule::clock::now(), announcement_delay());
            continue;
        }
        if (selected.index == 1) {
            if (tip_announcement_) {
                co_await tip_announcement_(peer, *selected.value<1>(), last_announced);
            }
            continue;
        }
        if (selected.index == 2) {
            // The minimum moved: a send due later than max_change_delay may
            // come sooner, within it.
            auto const delay = std::chrono::duration_cast<fee_filter_schedule::clock::duration>(
                fee_filter_schedule::max_change_delay * draw());
            fee_filter.on_changed(*selected.value<2>(), fee_filter_schedule::clock::now(), delay);
            continue;
        }
        if (selected.index == 5) {
            if (fee_filter_due() > fee_filter_schedule::clock::now()) {
                continue;
            }
            auto const to_send = co_await fee_filter_(peer);
            auto const now = fee_filter_schedule::clock::now();
            if ( ! to_send) {
                // This peer gets none: nothing is due again.
                fee_filter.never();
                continue;
            }
            auto const interval = detail::poisson_delay(fee_filter_schedule::average_interval, draw());
            if (auto const sending = fee_filter.on_due(*to_send, now, interval)) {
                spdlog::trace("[dispatcher] Fee filter {} to [{}]", *sending, peer.authority());
                (void)co_await peer.send(domain::message::fee_filter{*sending});
            }
            continue;
        }
        auto const raw = std::move(*selected.value<0>());
        auto const it = served_handlers_.find(raw.heading.command());
        if (it == served_handlers_.end()) {
            continue;
        }
        if (co_await it->second(peer, raw) == message_result::disconnect) {
            spdlog::debug("[dispatcher] Served handler requested disconnect for [{}]", peer.authority());
            peer.stop();
            co_return;
        }
    }
}

::asio::awaitable<void> message_dispatcher::answer_mempool(peer_session& peer,
                                                          detail::tx_announcement_schedule* announcing) {
    auto const pool = co_await tx_announcement_.pool();
    std::vector<hash_digest> listed;
    detail::take_mempool(pool, peer.tx_inventory(), listed);
    // What the answer covers is not announced again: the known filter alone
    // forgets the oldest of a large pool.
    if (announcing) {
        announcing->skip_to(pool.last);
    }
    // In messages of at most max_inventory entries (BCHN MAX_INV_SZ).
    using domain::message::inventory_vector;
    for (size_t at = 0; at < listed.size(); at += max_inventory) {
        auto const end = std::min(listed.size(), at + size_t(max_inventory));
        inventory_vector::list entries;
        entries.reserve(end - at);
        for (auto i = at; i < end; ++i) {
            entries.emplace_back(inventory_vector::type_id::transaction, listed[i]);
        }
        auto inv = domain::message::inventory::create(std::move(entries));
        if ( ! inv) {
            co_return;
        }
        if (co_await peer.send(*inv) != error::success) {
            co_return;
        }
    }
    spdlog::debug("[dispatcher] Answered mempool from [{}] with {} transaction(s)",
        peer.authority(), listed.size());
}

::asio::awaitable<void> message_dispatcher::announce_transactions(peer_session& peer,
                                                                 detail::tx_announcement_schedule& schedule) {
    auto const limit = tx_announcement_.limit();
    std::vector<hash_digest> announced;
    // Batches of the order until one announcement's worth, or its end.
    while (announced.size() < limit) {
        auto const batch = co_await tx_announcement_.admitted_after(schedule.cursor(), limit);
        auto const complete = batch.entries.size() < limit;
        schedule.take(batch, complete, peer.tx_inventory(), limit, announced);
        if (complete) {
            break;
        }
    }
    if (announced.empty()) {
        co_return;
    }
    using domain::message::inventory_vector;
    inventory_vector::list entries;
    entries.reserve(announced.size());
    for (auto const& txid : announced) {
        entries.emplace_back(inventory_vector::type_id::transaction, txid);
    }
    // Never past max_inventory: an announcement is a few hundred at most.
    auto inv = domain::message::inventory::create(std::move(entries));
    if ( ! inv) {
        co_return;
    }
    spdlog::trace("[dispatcher] Announcing {} transaction(s) to [{}]", inv->inventories().size(),
        peer.authority());
    (void)co_await peer.send(*inv);
}

void message_dispatcher::register_handler(std::string_view command, message_handler_fn handler) {
    handlers_.insert_or_assign(std::string{command}, std::move(handler));
}

void message_dispatcher::set_default_handler(message_handler_fn handler) {
    default_handler_ = std::move(handler);
}

infrastructure::config::checkpoint p2p_node::top_block() const {
    return top_block_.load();
}

void p2p_node::set_top_block(infrastructure::config::checkpoint const& top) {
    top_block_.store(top);
}

void p2p_node::set_top_block(infrastructure::config::checkpoint&& top) {
    top_block_.store(std::move(top));
}

// Manual connections
// -----------------------------------------------------------------------------

awaitable_expected<peer_session::ptr> p2p_node::connect(
    std::string const& host,
    uint16_t port)
{
    co_return co_await connect(host, port, nullptr);
}

awaitable_expected<peer_session::ptr> p2p_node::connect(
    std::string const& host,
    uint16_t port,
    std::shared_ptr<peer_lifecycle_channel> lifecycle_ended)
{
    // Before handoff this attempt owns the completion. After it, the
    // supervisor closes it, including failed handshakes and exceptional exits.
    bool handed = false;
    detail::scope_action complete([&]() noexcept {
        if (lifecycle_ended && !handed) lifecycle_ended->close();
    }, true);
    if (stopped()) {
        co_return std::unexpected(error::service_stopped);
    }

    auto executor = co_await ::asio::this_coro::executor;

    // A literal IP needs no network probe to discover that another session
    // already represents it. Keep the later checks for DNS and admission races.
    std::error_code parse_ec;
    auto const literal = ::asio::ip::make_address(host, parse_ec);
    if ( ! parse_ec) {
        // Authorities store IPv4 as mapped IPv6, just like the post-dial check.
        auto const ip = infrastructure::config::authority(literal, port).asio_ip();
        if (co_await manager_.exists_by_ip(ip)) {
            co_return std::unexpected(error::address_in_use);
        }
    }

    // Use async_connect from peer_session.hpp
    auto result = co_await async_connect(
        executor,
        host,
        port,
        settings_,
        std::chrono::seconds(settings_.connect_timeout_seconds), sam());

    if (!result) {
        co_return std::unexpected(result.error());
    }

    auto peer = *result;
    // Check if already connected to this IP
    bool const duplicate = peer->has_numeric_authority()
        ? co_await manager_.exists_by_ip(peer->authority().asio_ip())
        : co_await manager_.exists_by_destination(peer->destination());
    if (duplicate) {
        spdlog::debug("[p2p_node] Already connected to {}, skipping", peer->destination());
        peer->stop();
        co_return std::unexpected(error::address_in_use);
    }

    // Check if banned before proceeding
    if (peer->has_peer_address() && peer_db_.is_banned(peer->authority())) {
        spdlog::debug("[p2p_node] Rejecting connection to banned peer {}:{}", host, port);
        peer->stop();
        co_return std::unexpected(error::address_blocked);
    }

    // Create response channel for handshake result
    auto response_channel = std::make_shared<handshake_response_channel>(executor, 1);

    // Send peer to supervisor for FULL lifecycle management (structured concurrency)
    // The supervisor will do: peer->run() && (handshake && protocols)
    // This eliminates the need for detached coroutines entirely!
    if (new_peer_channel_ && new_peer_channel_->is_open()) {
        co_await new_peer_channel_->async_send(
            std::error_code{},
            peer_event{peer, peer_direction::outbound, response_channel, lifecycle_ended},
            ::asio::use_awaitable);
        handed = true;
    } else {
        peer->stop();
        co_return std::unexpected(error::service_stopped);
    }

    // Wait for supervisor to complete handshake and send result
    auto [recv_ec, response] = co_await response_channel->async_receive(
        ::asio::as_tuple(::asio::use_awaitable));

    if (recv_ec || response.result != error::success) {
        // Handshake failed - peer is already stopped by supervisor
        auto err = recv_ec ? error::channel_stopped : response.result;
        spdlog::debug("[p2p_node] Handshake failed with {}:{} - {}",
            host, port, err.message());
        co_return std::unexpected(err);
    }

    spdlog::debug("[p2p_node] Connected to {}:{}, version {}, {}",
        host, port, peer->negotiated_version(),
        peer->peer_version()->user_agent());

    co_return peer;
}

// Host management
// -----------------------------------------------------------------------------

size_t p2p_node::address_count() const {
    auto const [available, banned] = peer_db_.count_by_status();
    return available;
}

bool p2p_node::store(address const& addr) {
    return peer_db_.store_address(addr);
}

code p2p_node::fetch_address(address& out) const {
    return peer_db_.fetch_address(out);
}

bool p2p_node::remove(address const& addr) {
    return peer_db_.remove_address(addr);
}

// Peer access
// -----------------------------------------------------------------------------

peer_manager& p2p_node::peers() {
    return manager_;
}

void p2p_node::announce_blocks(hash_list const& hashes) {
    if (hashes.empty()) {
        return;
    }

    {
        std::lock_guard<std::mutex> const guard(announced_blocks_mutex_);
        for (auto const& hash : hashes) {
            // Coalesced here, where nothing can be lost, rather than by the
            // channel. Eight peers announcing one block register it once, and
            // the test is a hash lookup because peers decide how much arrives.
            if (announced_blocks_.size() >= max_announced_blocks
                && ! announced_blocks_.contains(hash)) {
                // Refused, and said so. Dropping it silently is what would lose
                // the one announcement that mattered; recorded, it still
                // produces the single request any announcement produces.
                announced_blocks_overflowed_ = true;
                continue;
            }
            announced_blocks_.insert(hash);
        }
    }

    // Registration first, doorbell second. A consumer that drains between the
    // two already sees what was just registered, and the ring that follows is
    // merely spurious; a ring dropped for a full channel is one whose queued
    // predecessor will bring the consumer back to a set that now includes this.
    // There is no ordering in which a registered hash goes undrained.
    if ( ! block_announcement_channel_->try_send(std::error_code{}, blocks_announced{})) {
        spdlog::trace("[p2p_node] Block announcement doorbell already ringing");
    }
}

bool p2p_node::observe_block_message(peer_session::ptr const& peer, raw_message const& raw) {
    detail::tx_relay_backlog dropped;
    return observe_block_message(peer, raw, dropped);
}

bool p2p_node::observe_block_message(peer_session::ptr const& peer, raw_message const& raw,
                                     detail::tx_relay_backlog& backlog) {
    auto const& command = raw.heading.command();
    if (command == domain::message::headers::command) {
        ingest_headers(peer, raw);
        return true;
    }
    if (command == domain::message::compact_block::command) {
        // BIP152 announcement. Once the node is caught up it rebuilds the
        // block from its mempool, and the header then stays out of the
        // ingest: it would open a download of the block being rebuilt. One
        // not taken contributes its header, as during initial sync, which is
        // all its first field is needed for. These arrive because we asked
        // for them: `sendcmpct` goes out right after the handshake.
        if (compact_blocks_ == nullptr || ! offer_compact_block(peer, raw)) {
            ingest_compact_block(peer, raw);
        }
        // Observed, not consumed: a handler registered for `cmpctblock` still
        // sees it.
        return false;
    }
    if (command == domain::message::block_transactions::command) {
        // Only ever the answer to a getblocktxn a reconstruction sent.
        return compact_blocks_ != nullptr && deliver_block_transactions(peer, raw);
    }
    if (command == domain::message::inventory::command) {
        // The oldest of the announcement forms: hashes, no headers.
        // Transaction entries are not this path's business and are left alone.
        // Transaction entries go to the relay from the same parse.
        announce_from_inventory(peer, raw, backlog);
        // Observed, not consumed: a handler for `inv` still sees it.
        return false;
    }
    return false;
}

void p2p_node::ingest_headers(peer_session::ptr const& peer, raw_message const& raw) {
    auto headers = detail::headers_carried(raw.payload, peer->negotiated_version());
    if ( ! headers) {
        spdlog::debug("[p2p_node] Unparseable headers from [{}]; ignored", peer->authority());
        return;
    }
    auto const count = headers->size();
    // Empty ones too: an empty `headers` is how a peer says it has nothing past
    // our locator, and the walk needs to hear that.
    if ( ! header_ingest_->submit(peer, std::move(*headers))) {
        spdlog::debug("[p2p_node] {} header(s) from [{}] not queued; a follow-up is owed",
            count, peer->authority());
        return;
    }
    spdlog::trace("[p2p_node] {} header(s) from [{}] queued", count, peer->authority());
}

void p2p_node::ingest_compact_block(peer_session::ptr const& peer, raw_message const& raw) {
    auto header = detail::header_of_compact_block(raw.payload, peer->negotiated_version());
    if ( ! header) {
        spdlog::debug("[p2p_node] Unparseable cmpctblock from [{}]; header not taken", peer->authority());
        return;
    }
    if ( ! header_ingest_->submit(peer, domain::message::header::list{std::move(*header)})) {
        spdlog::debug("[p2p_node] cmpctblock header from [{}] not queued; a follow-up is owed",
            peer->authority());
        return;
    }
    spdlog::debug("[p2p_node] cmpctblock header from [{}] queued", peer->authority());
}

bool p2p_node::offer_compact_block(peer_session::ptr const& peer, raw_message const& raw) {
    // A byte past the end is not a cmpctblock the peer meant; it is not
    // rebuilt, and only its header is taken.
    byte_reader reader(raw.payload);
    auto parsed = domain::message::compact_block::from_data(reader, peer->negotiated_version());
    if ( ! parsed || reader.remaining_size() != 0) {
        return false;
    }
    return compact_blocks_->offer(peer, std::move(*parsed));
}

bool p2p_node::deliver_block_transactions(peer_session::ptr const& peer, raw_message const& raw) {
    byte_reader reader(raw.payload);
    auto parsed = domain::message::block_transactions::from_data(reader, peer->negotiated_version());
    if ( ! parsed || reader.remaining_size() != 0) {
        spdlog::debug("[p2p_node] Unparseable blocktxn from [{}]; ignored", peer->authority());
        return false;
    }
    if ( ! compact_blocks_->deliver(peer, std::move(*parsed))) {
        spdlog::debug("[p2p_node] blocktxn from [{}] not taken; ignored", peer->authority());
        return false;
    }
    return true;
}

void p2p_node::set_compact_block_receiver(sync::compact_block_receiver* receiver) {
    compact_blocks_ = receiver;
}

void p2p_node::set_compact_high_bandwidth(bool enabled) {
    compact_high_bandwidth_ = enabled;
}


detail::header_ingest_channels& p2p_node::header_ingest() {
    return *header_ingest_;
}

void p2p_node::announce_from_inventory(peer_session::ptr const& peer, raw_message const& raw,
                                       detail::tx_relay_backlog& backlog) {
    auto announced = detail::announced_in_inventory(raw.payload, peer->negotiated_version());

    // The peer knows these: they are not announced back to it.
    for (auto const& txid : announced.transactions) {
        peer->tx_inventory().add_known(txid);
    }

    if ( ! announced.transactions.empty() && settings_.relay_transactions) {
        auto const count = announced.transactions.size();
        // Handed over, or kept by this read loop until the relay has room.
        if ( ! backlog.submit(*tx_relay_, detail::tx_announced{peer, std::move(announced.transactions)})) {
            spdlog::debug("[p2p_node] {} transaction(s) announced by [{}] not kept: past what a "
                "peer may have pending", count, peer->authority());
        }
    }

    if (announced.blocks.empty()) {
        // Transactions, or nothing we act on. Said out loud rather than dropped
        // in silence: this path knows what it is not handling.
        spdlog::trace("[p2p_node] inv from [{}] announces no blocks", peer->authority());
        return;
    }
    spdlog::debug("[p2p_node] {} block(s) announced by inv from [{}]",
        announced.blocks.size(), peer->authority());
    announce_blocks(std::move(announced.blocks));
}

bool p2p_node::observe_transaction_message(peer_session::ptr const& peer, raw_message const& raw) {
    detail::tx_relay_backlog dropped;
    return observe_transaction_message(peer, raw, dropped);
}

bool p2p_node::observe_transaction_message(peer_session::ptr const& peer, raw_message const& raw,
                                           detail::tx_relay_backlog& backlog) {
    auto const& command = raw.heading.command();
    if (command == domain::message::transaction::command) {
        // Consumed whatever happens to it: nothing else handles a `tx`.
        if ( ! settings_.relay_transactions) {
            spdlog::trace("[p2p_node] tx from [{}] ignored: the node does not relay", peer->authority());
            return true;
        }
        byte_reader reader(raw.payload);
        auto parsed = domain::message::transaction::from_data(reader, peer->negotiated_version());
        if ( ! parsed) {
            spdlog::debug("[p2p_node] Unparseable tx from [{}]; ignored", peer->authority());
            return true;
        }
        auto tx = std::make_shared<domain::message::transaction const>(std::move(*parsed));
        peer->tx_inventory().add_known(tx->hash());
        if ( ! backlog.submit(*tx_relay_, detail::tx_received{peer->nonce(), std::move(tx), peer})) {
            // Its request stays out and fails over when it expires.
            spdlog::debug("[p2p_node] tx from [{}] not kept: past what a peer may have pending",
                peer->authority());
        }
        return true;
    }
    if (command == domain::message::fee_filter::command) {
        // BIP133: the peer's minimum fee per 1000 bytes for what it is
        // announced, kept when it is a valid amount (BCHN MoneyRange).
        // Consumed: nothing else handles a `feefilter`.
        byte_reader reader(raw.payload);
        auto const parsed = domain::message::fee_filter::from_data(reader, peer->negotiated_version());
        if ( ! parsed || parsed->minimum_fee() > max_money()) {
            spdlog::debug("[p2p_node] Invalid feefilter from [{}]; ignored", peer->authority());
            return true;
        }
        peer->tx_inventory().set_fee_filter(parsed->minimum_fee());
        spdlog::trace("[p2p_node] feefilter of {} from [{}]", parsed->minimum_fee(), peer->authority());
        return true;
    }
    if (command == domain::message::filter_load::command || command == domain::message::filter_add::command
        || command == domain::message::filter_clear::command) {
        // BIP37 and BIP111, as BCHN takes them. Consumed: nothing else handles
        // a filter message.
        // A build without the feature offers none, whatever the service bits say.
#if defined(KTH_WITH_BLOOM_FILTERS)
        using service = domain::message::version::service;
        auto const offered = (settings_.services & service::node_bloom) != 0;
#else
        auto const offered = false;
#endif
        if ( ! offered) {
            // Not offered: the service bit says so, and a peer that loads or
            // extends a filter anyway is disconnected, and scored when it is
            // new enough to read that bit. A `filterclear` still turns the
            // peer's announcements on (BCHN).
            if (command == domain::message::filter_clear::command) {
                peer->tx_inventory().clear_filter();
                return true;
            }
            if (peer->has_permission(network::permission_flags::noban)) {
                return true;
            }
            spdlog::debug("[p2p_node] {} from [{}] with bloom filters not offered; disconnecting",
                command, peer->authority());
            if (peer->negotiated_version() >= domain::message::version::level::bip111) {
                (void)report_misbehavior(peer, 100, "no-bloom-version");
            }
            peer->stop(error::channel_stopped);
            return true;
        }
#if defined(KTH_WITH_BLOOM_FILTERS)
        auto const change = detail::apply_filter_message(peer->tx_inventory(), command, raw.payload,
            peer->negotiated_version());
        if (change == detail::filter_change::refused) {
            spdlog::debug("[p2p_node] {} from [{}] breaks a bloom filter limit", command, peer->authority());
            // The reasons other Bitcoin Cash nodes give.
            auto const reason = command == domain::message::filter_add::command
                ? "invalid-filteradd" : "oversized-bloom-filter";
            if (report_misbehavior(peer, 100, reason)) {
                peer->stop(error::channel_stopped);
            }
        } else if (change != detail::filter_change::none) {
            spdlog::trace("[p2p_node] {} from [{}]", command, peer->authority());
        }
#endif
        return true;
    }
    if (command == domain::message::memory_pool::command) {
        // BIP35, as BCHN takes it: only when the node offers bloom filters or
        // the peer may query the mempool. Otherwise the peer is disconnected,
        // unless it may not be. Answered later, by the peer's service.
        // Consumed: nothing else handles a `mempool`.
        using service = domain::message::version::service;
        auto const allowed = (settings_.services & service::node_bloom) != 0
            || peer->has_permission(network::permission_flags::mempool);
        if (allowed) {
            peer->request_mempool();
            return true;
        }
        if (peer->has_permission(network::permission_flags::noban)) {
            spdlog::debug("[p2p_node] mempool from [{}] ignored: bloom filters are not offered",
                peer->authority());
            return true;
        }
        spdlog::debug("[p2p_node] mempool from [{}] with bloom filters not offered; disconnecting",
            peer->authority());
        peer->stop(error::channel_stopped);
        return true;
    }
    if (command == domain::message::not_found::command) {
        auto txids = detail::transactions_not_found(raw.payload, peer->negotiated_version());
        if ( ! txids.empty() && settings_.relay_transactions
            && ! backlog.submit(*tx_relay_, detail::tx_not_found{peer->nonce(), std::move(txids)})) {
            spdlog::debug("[p2p_node] notfound from [{}] not kept: past what a peer may have pending",
                peer->authority());
        }
        // Observed, not consumed.
        return false;
    }
    return false;
}

detail::tx_relay_channels& p2p_node::tx_relay() {
    return *tx_relay_;
}

#if defined(KTH_WITH_NEUTRINO)
detail::compact_filter_channels& p2p_node::compact_filters() {
    return *compact_filters_;
}
#endif

p2p_node::announced_blocks p2p_node::take_announced_blocks() {
    std::lock_guard<std::mutex> const guard(announced_blocks_mutex_);

    announced_blocks taken;
    taken.hashes.reserve(announced_blocks_.size());
    for (auto const& hash : announced_blocks_) {
        taken.hashes.push_back(hash);
    }
    taken.overflowed = announced_blocks_overflowed_;

    announced_blocks_.clear();
    announced_blocks_overflowed_ = false;
    return taken;
}

concurrent_channel<blocks_announced>& p2p_node::block_announcements() {
    return *block_announcement_channel_;
}

select_channel<peer_notification>& p2p_node::peer_events() {
    return *peer_notification_channel_;
}

// Internal coroutines
// -----------------------------------------------------------------------------

::asio::awaitable<void> p2p_node::run_seeding() {
    spdlog::info("[p2p_node] Starting seeding from {} seeds", settings_.seeds.size());

    if (settings_.seeds.empty()) {
        spdlog::info("[p2p_node] No seeds configured");
        co_return;
    }

    // Use pool's executor for parallel DNS resolution, not this_coro::executor
    // (which might be a single-threaded io_context from the caller)
    auto executor = pool_.get_executor();

    // Copy seeds to avoid reference issues in coroutines
    std::vector<infrastructure::config::endpoint> seeds_copy(
        settings_.seeds.begin(), settings_.seeds.end());

    // Use task_group for structured concurrency - no detached!
    task_group seed_tasks("seed_tasks", executor);

    // Track seeds completed for early exit
    auto seeds_completed = std::make_shared<std::atomic<size_t>>(0);
    auto const total_seeds = seeds_copy.size();

    // Requested when seeding has the addresses it wants. Each seed task ends
    // its session on it, so the join below does not wait for the seeds that
    // have not answered yet.
    std::stop_source enough;

    // Launch all seed connections in parallel
    for (auto const& seed : seeds_copy) {
        if (stopped()) break;

        auto task_name = fmt::format("seed_{}:{}:{}", seed.host(), seed.port(), seed_task_counter_.fetch_add(1));
        seed_tasks.spawn(task_name, [this, host = seed.host(), port = seed.port(), seeds_completed,
                enough_token = enough.get_token()]() -> ::asio::awaitable<void> {
            co_await connect_to_seed(host, port, seeds_completed, enough_token);
        });
    }

    spdlog::debug("[p2p_node] run_seeding: {} seed tasks spawned", seeds_copy.size());

    // Wait for seeds with early exit conditions
    // We use a timer loop to check for early exit while tasks run
    ::asio::steady_timer check_timer(executor);
    auto const max_wait = std::chrono::seconds(settings_.connect_timeout_seconds + 35);
    auto const start_time = std::chrono::steady_clock::now();

    while (seed_tasks.has_active_tasks() && !stopped()) {
        // Check elapsed time
        if (std::chrono::steady_clock::now() - start_time >= max_wait) {
            spdlog::debug("[p2p_node] Seeding timeout reached");
            break;
        }

        // Early exit if we have enough addresses
        if (auto const [avail, _] = peer_db_.count_by_status(); avail >= settings_.host_pool_capacity / 4) {
            spdlog::debug("[p2p_node] Collected sufficient addresses, stopping seeding early");
            enough.request_stop();
            break;
        }

        // Wait a bit before checking again
        check_timer.expires_after(1s);
        co_await check_timer.async_wait(::asio::as_tuple(::asio::use_awaitable));
    }

    // Wait for remaining tasks to complete (structured concurrency)
    co_await seed_tasks.join();

    auto const [available_after, _] = peer_db_.count_by_status();
    spdlog::info("[p2p_node] Seeding complete, {} addresses available", available_after);
}

::asio::awaitable<void> p2p_node::connect_to_seed(
    std::string seed_host,
    uint16_t seed_port,
    std::shared_ptr<std::atomic<size_t>> seeds_completed,
    std::stop_token enough)
{
    spdlog::debug("[p2p_node] connect_to_seed: starting for {}:{}", seed_host, seed_port);

    // Use pool's executor explicitly for parallel operations
    auto executor = pool_.get_executor();

    try {
        auto result = co_await async_connect(
            executor,
            seed_host,
            seed_port,
            settings_,
            std::chrono::seconds(settings_.connect_timeout_seconds), sam());

        if (!result) {
            spdlog::debug("[p2p_node] Failed to connect to seed {}:{} - {}",
                seed_host, seed_port, result.error().message());
            ++(*seeds_completed);
            co_return;
        }

        spdlog::debug("[p2p_node] connect_to_seed: connected to {}:{}", seed_host, seed_port);
        auto peer = *result;

        // Seeding already has what it wanted, or gets it while this session
        // is open: stopping the session closes its channels, which ends the
        // handshake or the wait for addresses below. Constructed after a
        // request, the callback runs at once.
        std::stop_callback const end_session_when_enough(enough, [peer] { peer->stop(); });

        // Run the seeding protocol using structured concurrency:
        // peer->run() && seeding_protocol()
        // This eliminates the need for detached coroutines!
        //
        // On the session's strand, not the pool: run() itself races its
        // loops with operator||, and a parallel group's cancellation is
        // emitted from the first completion handler without synchronisation,
        // so everything in the group has to complete on one strand.
        co_await ::asio::co_spawn(peer->get_executor(), [&]() -> ::asio::awaitable<void> {
        co_await (
            peer->run() &&
            [&]() -> ::asio::awaitable<void> {
                // Generate nonce for handshake and set on peer for identification
                uint64_t nonce = generate_nonce();
                peer->set_nonce(nonce);

                // Perform handshake (uses channels - run() is running in parallel!)
                spdlog::debug("[p2p_node] connect_to_seed: performing handshake for {}:{}", seed_host, seed_port);
                auto config = make_handshake_config(settings_, top_block_.load().height(), nonce);
                // This short-lived owner only handles TCP address seeding.
                // It does not serve endpoint discovery requests.
                config.ws_discovery = false;
                config.ws_discovery_legacy_agent = false;
                config.user_agent = settings_.user_agent;
                auto handshake_result = co_await perform_handshake(*peer, config);

                if (!handshake_result) {
                    spdlog::debug("[p2p_node] Seed handshake failed {}:{} - {}",
                        seed_host, seed_port, handshake_result.error().message());
                    peer->stop();
                    co_return;
                }

                spdlog::debug("[p2p_node] connect_to_seed: handshake complete for {}:{}", seed_host, seed_port);

                // Send getaddr request
                auto ec = co_await peer->send(domain::message::get_address{});
                if (ec != error::success) {
                    peer->stop();
                    co_return;
                }

                // Wait for addr response with timeout
                // Note: Some nodes send a small self-announcement addr (1-2 addresses)
                // after handshake, before responding to getaddr with many addresses.
                // We accumulate addresses and stop after getting enough or timeout.
                auto const deadline = std::chrono::steady_clock::now() + 30s;
                size_t total_addresses = 0;
                constexpr size_t minimum_useful_addresses = 10;

                while (!peer->stopped()) {
                    // The next message or the deadline (one selection); the
                    // session closing the channel ends the loop as well.
                    auto received = co_await peer->receive(deadline);
                    if (!received) {
                        break;
                    }
                    auto& raw = *received;

                    auto const& command = raw.heading.command();
                    if (command == domain::message::address::command ||
                        command == domain::message::addrv2::command) {

                        byte_reader reader(raw.payload);
                        infrastructure::message::network_address::list addresses;

                        if (command == domain::message::addrv2::command) {
                            // Parse as addrv2 (BIP155)
                            auto addrv2_result = domain::message::addrv2::from_data(
                                reader, peer->negotiated_version());
                            if (addrv2_result) {
                                addresses = addrv2_result->to_network_addresses();
                                spdlog::debug("[p2p_node] Seed {}:{} sent ADDRV2: {} entries, {} IPv4/IPv6",
                                    seed_host, seed_port,
                                    addrv2_result->addresses().size(), addresses.size());
                            }
                        } else if (command == domain::message::address::command) {
                            // Parse as legacy addr
                            auto addr_result = domain::message::address::from_data(
                                reader, peer->negotiated_version());
                            if (addr_result) {
                                addresses = std::move(addr_result->addresses());
                                spdlog::debug("[p2p_node] Seed {}:{} sent ADDR (legacy): {} entries",
                                    seed_host, seed_port, addresses.size());
                            }
                        } else {
                            spdlog::warn("[p2p_node] Seed {}:{} sent unknown address command: '{}'",
                                seed_host, seed_port, command);
                        }

                        if (!addresses.empty()) {
                            size_t stored = 0;
                            for (auto const& addr : addresses) {
                                if (infrastructure::config::authority(addr) != settings_.self && peer_db_.store_address(addr)) {
                                    ++stored;
                                }
                            }
                            total_addresses += stored;
                            spdlog::debug("[p2p_node] Got {} addresses from seed {}:{} (total: {})",
                                stored, seed_host, seed_port, total_addresses);

                            // If we got enough addresses, stop waiting
                            if (total_addresses >= minimum_useful_addresses) {
                                break;
                            }
                        }
                    }
                }

                spdlog::debug("[p2p_node] Seed {}:{} provided {} total addresses",
                    seed_host, seed_port, total_addresses);

                peer->stop();
            }()
        );
        }, ::asio::use_awaitable);
    } catch (std::exception const& e) {
        spdlog::debug("[p2p_node] Seed {} exception: {}", seed_host, e.what());
    }

    ++(*seeds_completed);
}

::asio::awaitable<void> p2p_node::run_outbound() {
    co_await maintain_outbound_connections();
}

network::sam_session* p2p_node::sam() const noexcept {
#if defined(KTH_WITH_I2P)
    return sam_.get();
#else
    return nullptr;
#endif
}

#if defined(KTH_WITH_I2P)
::asio::awaitable<void> p2p_node::run_i2p_inbound() {
    auto executor = co_await ::asio::this_coro::executor;
    ::asio::steady_timer retry(executor);
    while ( ! stopped()) {
        if ( ! sam_->ready() || ! supervisor_ready_.load(std::memory_order_acquire)) {
            retry.expires_after(500ms);
            co_await retry.async_wait(::asio::as_tuple(::asio::use_awaitable));
            continue;
        }
        auto result = co_await sam_->accept();
        if ( ! result) {
            if (stopped()) break;
            retry.expires_after(500ms);
            co_await retry.async_wait(::asio::as_tuple(::asio::use_awaitable));
            continue;
        }
        auto peer = std::make_shared<peer_session>(std::move(result->socket), settings_, true,
            infrastructure::config::endpoint(result->peer));
        if (peer_db_.is_banned(peer->authority()) ||
            co_await manager_.exists_by_destination(peer->destination())) {
            peer->stop();
            continue;
        }
        if (new_peer_channel_ && new_peer_channel_->is_open()) {
            co_await new_peer_channel_->async_send(std::error_code{},
                peer_event{peer, peer_direction::inbound, nullptr}, ::asio::use_awaitable);
        } else {
            peer->stop();
        }
    }
}
#endif

::asio::awaitable<void> p2p_node::run_inbound() {
    if (settings_.inbound_port == 0) {
        spdlog::info("[p2p_node] Inbound connections disabled (port 0)");
        co_return;
    }

    // A listener answers on the node's own address, which is what a proxy is
    // configured to keep from its peers.
    if ( ! settings_.proxy.empty()) {
        spdlog::info("[p2p_node] Inbound connections disabled (net.proxy is set)");
        co_return;
    }

    auto executor = co_await ::asio::this_coro::executor;

    // Use async_listen from peer_session.hpp
    auto listen_result = co_await async_listen(executor, settings_.inbound_port);
    if (!listen_result) {
        spdlog::error("[p2p_node] Failed to start listening: {}", listen_result.error().message());
        co_return;
    }

    acceptor_ = std::make_unique<::asio::ip::tcp::acceptor>(std::move(*listen_result));

    // Wait for peer_supervisor to be ready (deterministic synchronization)
    while (!supervisor_ready_.load(std::memory_order_acquire) && !stopped()) {
        co_await ::asio::post(executor, ::asio::use_awaitable);
    }

    spdlog::info("[p2p_node] Listening on port {}", settings_.inbound_port);

    // Accept loop
    while (!stopped()) {
        // Use async_accept from peer_session.hpp
        auto result = co_await async_accept(*acceptor_, settings_);

        if (!result) {
            if (result.error() == error::service_stopped) {
                break;
            }
            spdlog::debug("[p2p_node] Accept error: {}", result.error().message());
            continue;
        }

        auto peer = *result;

        // Check if banned before proceeding
        if (peer_db_.is_banned(peer->authority())) {
            spdlog::debug("[p2p_node] Rejecting inbound connection from banned peer {}",
                peer->authority());
            peer->stop();
            continue;
        }

        // Send peer to supervisor for FULL lifecycle management (structured concurrency)
        // Supervisor will do: peer->run() && (handshake && add_to_manager && protocols)
        // No response channel needed for inbound - we don't wait for handshake result
        if (new_peer_channel_ && new_peer_channel_->is_open()) {
            co_await new_peer_channel_->async_send(
                std::error_code{},
                peer_event{peer, peer_direction::inbound, nullptr},
                ::asio::use_awaitable);
        } else {
            peer->stop();
        }
    }
}

bool p2p_node::ingest_peer_addresses(raw_message const& raw, uint32_t version) {
    byte_reader reader(raw.payload);
    infrastructure::message::network_address::list addresses;
    if (raw.heading.command() == domain::message::addrv2::command) {
        auto parsed = domain::message::addrv2::from_data(reader, version);
        if ( ! parsed) return false;
        addresses = parsed->to_network_addresses();
    } else {
        auto parsed = domain::message::address::from_data(reader, version);
        if ( ! parsed) return false;
        addresses = parsed->addresses();
    }
    for (auto const& address : addresses) {
        (void)peer_db_.store_address(address);
    }
    return true;
}

::asio::awaitable<void> p2p_node::run_peer_protocols(peer_session::ptr peer, bool discovery) {
    // The read loop and the peer's service, joined: each ends the session when
    // it ends, which closes what the other waits on.
    co_await (read_peer_messages(peer, discovery) && dispatcher_.serve(*peer));
}

::asio::awaitable<void> p2p_node::read_peer_messages(peer_session::ptr peer, bool discovery_enabled) {
    spdlog::debug("[p2p_node] Starting protocols for peer [{}]", peer->authority());

    auto executor = co_await ::asio::this_coro::executor;
    namespace ws = network::ws_discovery;
    ws::session_policy discovery(discovery_enabled);
    auto now = static_cast<uint32_t>(zulu_time());
    ws::request initial{ws::all_transports, generate_nonce() | uint64_t{1}};
    if (discovery.begin_request(initial, now)) {
        auto payload = ws::encode(initial);
        if (!payload || !peer->try_send_raw(detail::ws_packet(settings_.identifier,
                ws::request_command, std::move(*payload)))) {
            peer->stop(error::channel_stopped);
            co_return;
        }
    }
    auto const ping_interval = std::chrono::seconds(settings_.channel_heartbeat_minutes * 60);
    auto const check_interval = std::chrono::seconds(5);  // Check stopped flag every 5s

    spdlog::debug("[p2p_node] Ping interval for [{}]: {}s", peer->authority(), ping_interval.count());

    auto last_ping = std::chrono::steady_clock::now();

    // This node's own address, given to the peer as the session starts and
    // again once a day: this loop's own, looked at on every turn. It is queued
    // without waiting, so a peer that is not reading cannot hold this loop, and
    // one the queue has no room for stays due and is offered again next turn.
    detail::self_announcement_schedule self_announcement;

    // What this loop handed the transaction relay and it could not take yet:
    // this loop's own, handed over again at every turn, and waited on with a
    // short retry deadline while it holds something.
    detail::tx_relay_backlog relay_backlog;

    while (!peer->stopped() && !stopped()) {
        relay_backlog.flush(*tx_relay_);
        if (auto const now = std::chrono::steady_clock::now(); self_announcement.due(now)) {
            auto const self = announced_address(settings_, *peer);
            if ( ! self || try_send_addresses_auto(*peer, {*self})) {
                self_announcement.sent(now);
            }
        }
        // The next message or a short deadline (one selection): the short
        // interval keeps the stopped flags checked promptly, ping timing is
        // tracked separately.
        auto const wait = relay_backlog.empty()
            ? std::chrono::steady_clock::duration(check_interval)
            : std::chrono::steady_clock::duration(detail::tx_relay_backlog::retry_interval);
        auto received = co_await peer->receive(std::chrono::steady_clock::now() + wait);

        if (peer->stopped() || stopped()) {
            spdlog::debug("[p2p_node:protocols] [{}] Breaking due to stopped flag", peer->authority());
            break;
        }

        if (!received && received.error() != error::channel_timeout) {
            spdlog::debug("[p2p_node:protocols] [{}] Message receive error: {}", peer->authority(), received.error().message());
            break;
        }

        if (!received) {
            // Deadline - check if we need to send a ping
            auto now = std::chrono::steady_clock::now();
            if (now - last_ping >= ping_interval) {
                auto const nonce = generate_ping_nonce();
                domain::message::ping ping_msg(nonce);

                auto ec = co_await peer->send(ping_msg);
                if (ec != error::success) {
                    spdlog::debug("[p2p_node] Failed to send ping to [{}]", peer->authority());
                    break;
                }
                peer->record_ping_sent(nonce);
                spdlog::trace("[p2p_node] Sent ping to [{}]", peer->authority());
                last_ping = now;
            }
            continue;
        }

        // Message received
        auto& raw = *received;

        auto const& command = raw.heading.command();

        if (command == ws::request_command || command == ws::response_command) {
            auto now = static_cast<uint32_t>(zulu_time());
            bool accepted = false;
            if (command == ws::request_command) {
                auto request = ws::decode_request(raw.payload);
                accepted = request && discovery.accept_request(*request, now) &&
                    ws_discovery_->commands.try_send(detail::ws_discovery_command{
                        detail::ws_query{peer, *request}});
            } else {
                auto response = ws::decode_response(raw.payload, now, settings_.ws_allow_private);
                accepted = response && discovery.accept_response(*response, now) &&
                    ws_discovery_->commands.try_send(detail::ws_discovery_command{
                        detail::ws_candidates{std::move(response->endpoints)}});
            }
            if (!accepted) {
                // Refused protocol work ends this session explicitly. It never
                // stalls control-message reads or silently loses an owed reply.
                peer->stop(error::bad_stream);
                break;
            }
            continue;
        }

        // Headers and announcements first: every `headers` is consumed here
        // and goes to the header ingest, answer or not, because the wire cannot
        // tell the two apart. `cmpctblock` and `inv` are observed and carry on.
        if (observe_block_message(peer, raw, relay_backlog)) {
            continue;
        }
        if (observe_transaction_message(peer, raw, relay_backlog)) {
            continue;
        }

        // Then by command, before the dispatcher sees it: `block` and
        // `addr`/`addrv2` go to the per-request channel a waiting request is
        // reading.
        if (command == domain::message::block::command) {
            // A suspended send into the per-request channel: it waits while
            // the channel is full (a requester is behind) and completes with
            // broken_pipe once the session has closed it. A send that fails
            // keeps its payload, which is taken back so the dispatcher below
            // still sees the message as before.
            auto handed = co_await ::asio::experimental::make_select(
                ::asio::experimental::send(peer->block_responses(), std::move(raw))
            ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            auto& [send_ec, handed_case] = handed;
            if (!send_ec) {
                continue;
            }
            raw = std::move(*handed_case.value<0>());
        } else if (command == domain::message::address::command ||
                   command == domain::message::addrv2::command) {
            // Unsolicited announcements also populate the database. A full
            // response mailbox must not stop the peer's other messages.
            (void)ingest_peer_addresses(raw, peer->negotiated_version());
            (void)peer->addr_responses().try_send(std::move(raw));
            continue;
        } else if (command == domain::message::get_address::command) {
            // Serve `getaddr`: reply with our known good peers (addrv2 when the
            // peer negotiated BIP-155, otherwise addr). Crawlers rely on this to
            // discover the network, so a silent non-answer hurts discoverability.
            // An inbound peer is a crawler as often as not, and the reply is
            // where it looks: this node's own address leads it.
            infrastructure::message::network_address::list addresses;
            auto const self = peer->is_inbound() ? announced_address(settings_, *peer) : std::nullopt;
            if (self) {
                addresses.push_back(*self);
            }
            auto const authorities = peer_db_.get_connectable(1000 - addresses.size());
            addresses.reserve(authorities.size() + addresses.size());
            for (auto const& authority : authorities) {
                bool const own = authority == settings_.self
                    || (self && authority == infrastructure::config::authority(*self));
                if (own) {
                    continue;
                }
                auto address = authority.to_network_address();
                if (auto record = peer_db_.get(authority)) {
                    address.set_services(record->services);
                    auto const active = record->last_active == peer_record::time_point{}
                        ? record->last_seen : record->last_active;
                    address.set_timestamp(uint32_t(std::chrono::duration_cast<std::chrono::seconds>(
                        active.time_since_epoch()).count()));
                }
                addresses.push_back(address);
            }
#if defined(KTH_WITH_I2P)
            if (sam_ && settings_.i2p_accept_incoming && peer->wants_addrv2()) {
                if (auto local = sam_->local_address(); local && addresses.size() < 1000) {
                    auto address = local->to_network_address();
                    address.set_timestamp(uint32_t(zulu_time()));
                    address.set_services(settings_.services);
                    addresses.push_back(address);
                }
            }
#endif
            co_await send_addresses_auto(*peer, addresses);
            continue;
        }

        // Dispatch message through handlers
        bool should_continue = co_await dispatcher_.dispatch(*peer, raw);
        if (!should_continue) {
            spdlog::debug("[p2p_node] Handler requested disconnect for [{}]", peer->authority());
            break;
        }
    }

    // Cleanup
    spdlog::debug("[p2p_node] Ending protocols for peer [{}]", peer->authority());

    spdlog::debug("[p2p_node] Calling peer->stop() for [{}]", peer->authority());
    peer->stop();
}

void p2p_node::probe_status_task(status_probe_point point) const {
    if (status_probe_) {
        status_probe_(point);
    }
}

void p2p_node::wake_status_task() noexcept {
    // Posted to the STRAND, not to the pool. The wait runs on the pool and stop()
    // runs on whatever thread asked for it, and `pool_` has several threads — so
    // posting to its executor would put the cancellation on some thread while the
    // status coroutine is resuming into expires_after() on another. Same
    // executor is not serialized execution. The strand is what makes these two
    // mutually exclusive.
    //
    // @par Why the handler cannot outlive this object
    // The only threads that can run it are the pool's, and join() waits for them;
    // callers stop() and then join() before destroying this. A handler still
    // queued when the pool drains is destroyed with it.
    try {
        ::asio::post(status_strand_, [this] {
            // Guarded rather than passed an error_code: this asio has no
            // cancel(error_code&) overload, and cancel() throws on failure —
            // an exception out of a handler leaves the pool's run loop, which
            // is the thread's whole body.
            try {
                status_timer_.cancel();
            } catch (...) {
            }
        });
    } catch (...) {
    }
}

::asio::awaitable<void> p2p_node::maintain_outbound_connections() {
    auto executor = co_await ::asio::this_coro::executor;
    ::asio::steady_timer timer(executor);

    // Wait for peer_supervisor to be ready (deterministic synchronization)
    // The && operator starts coroutines but doesn't guarantee execution order.
    while (!supervisor_ready_.load(std::memory_order_acquire) && !stopped()) {
        // Yield to allow peer_supervisor to start
        co_await ::asio::post(executor, ::asio::use_awaitable);
    }

    spdlog::debug("[p2p_node] maintain_outbound_connections started, target: {} peers", settings_.outbound_connections);

    // Maximum number of parallel connection attempts
    // Should match or exceed outbound_connections target for faster peer acquisition
    constexpr size_t max_parallel_attempts = 32;

    // Spawn independent status logging task (doesn't block on connection attempts)
    //
    // On the STRAND rather than the pool: this task and the cancellation that
    // ends it both touch status_timer_, and only a strand makes them mutually
    // exclusive. Spawning on the pool's executor would leave the coroutine free
    // to resume into expires_after() on one thread while cancel() runs on
    // another.
    ::asio::co_spawn(status_strand_, [this]() -> ::asio::awaitable<void> {
        // The timer is a member now, not a local, so a stop can end this wait
        // instead of waiting it out. This task is detached and join() waits for
        // the pool it keeps alive, so ten seconds of sleeping here is ten seconds
        // of shutdown with nothing to do.
        while (!stopped()) {
            probe_status_task(status_probe_point::before_arm);

            // Re-read, because the window between the condition above and the
            // arming below is real: a stop can land in it, and without this the
            // task arms a ten-second wait only to be woken straight out of it.
            // The wake covers that; not arming at all is cheaper and says the
            // same thing.
            if (stopped()) {
                break;
            }

            status_timer_.expires_after(10s);
            probe_status_task(status_probe_point::armed);

            auto [ec] = co_await status_timer_.async_wait(::asio::as_tuple(::asio::use_awaitable));

            if (ec == ::asio::error::operation_aborted) {
                // A stop asked for this, and it is the only reason the wait ends
                // early. Deliberately silent and deliberately not a status line:
                // there is nothing left to report on, and a logger can throw
                // during a teardown.
                probe_status_task(status_probe_point::woken);
                break;
            }
            if (ec || stopped()) {
                break;
            }

            auto const peers = co_await manager_.all();
            auto const current = detail::count_peers(peers);
            auto const target = settings_.outbound_connections;
            auto const [hosts, banned] = peer_db_.count_by_status();
            auto const pending = pending_connections_.size();
            probe_status_task(status_probe_point::reported);
            spdlog::debug("[p2p_node:status] Peers: {}/{} outbound (target), {} inbound, pending: {}, hosts: {}, banned: {}",
                current.outbound, target, current.inbound, pending, hosts, banned);
        }
    }, ::asio::detached);

    while (!stopped()) {
        // Inbound peers do not count: a node full of clients that connected
        // to it still has to open its own outbound connections.
        auto const current_count = detail::count_peers(co_await manager_.all()).outbound;
        auto const target = settings_.outbound_connections;
        auto const [host_count, ban_count] = peer_db_.count_by_status();
        auto const pending_count = pending_connections_.size();

        if (current_count < target) {
            // Need more connections
            auto const needed = target - current_count;

            spdlog::debug("[p2p_node] Connections: {}/{}, hosts: {}, banned: {}",
                current_count, target, host_count, ban_count);

            // Always try max_parallel_attempts to find working peers faster
            // Many addresses may be stale, so cast a wide net
            auto const batch_size = max_parallel_attempts;
            std::vector<domain::message::network_address> addresses;
            addresses.reserve(batch_size);

            size_t skipped_banned = 0;
            size_t skipped_connected = 0;
            size_t skipped_pending = 0;
            size_t skipped_cooldown = 0;

            auto const now_steady = std::chrono::steady_clock::now();
            outbound_retry_.forget_expired(now_steady);

            // Fetch addresses, filtering out duplicates and already-connected IPs
            for (size_t attempts = 0; attempts < batch_size * 3 && addresses.size() < batch_size && !stopped(); ++attempts) {
                domain::message::network_address addr;
                auto ec = peer_db_.fetch_address(addr, [this](auto const& address) {
#if defined(KTH_WITH_I2P)
                    if (address.is_i2p()) return sam_ && sam_->ready() && address.port() == 0;
#else
                    if (address.is_i2p()) return false;
#endif
                    if (address.is_tor_v3()) return ! settings_.proxy.empty();
                    return true;
                });
                if (ec) {
                    break;
                }

                auto const authority = infrastructure::config::authority(addr);
                if (authority == settings_.self) {
                    continue;
                }
                auto const ip = normalized_address(authority);

                // Skip an address that is being left alone (see outbound_retry),
                // before asking the manager about it.
                if (outbound_retry_.cooling(ip, std::chrono::steady_clock::now())) {
                    ++skipped_cooldown;
                    continue;
                }

                // Skip if already pending connection to this IP
                if (pending_connections_.contains(ip)) {
                    ++skipped_pending;
                    continue;
                }

                // Skip if already connected to this IP
                bool const connected = authority.is_overlay()
                    ? co_await manager_.exists_by_destination(infrastructure::config::endpoint(authority))
                    : co_await manager_.exists_by_ip(ip.get());
                if (connected) {
                    ++skipped_connected;
                    continue;
                }

                // Asked again after the suspension above, with the time read
                // again: a session of this address may have ended while this
                // waited, and its cooldown is recorded before it is removed.
                if (outbound_retry_.cooling(ip, std::chrono::steady_clock::now())) {
                    ++skipped_cooldown;
                    continue;
                }

                // Skip if banned
                if (peer_db_.is_banned(authority)) {
                    ++skipped_banned;
                    continue;
                }

                // Check for duplicate IP in current batch
                bool duplicate = false;
                for (auto const& existing : addresses) {
                    if (normalized_address(infrastructure::config::authority(existing)) == ip) {
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) {
                    continue;
                }

                addresses.push_back(addr);
            }

            if (addresses.empty()) {
                spdlog::warn("[p2p_node] No addresses available (hosts: {}, banned: {}, skipped: {} banned, {} connected, {} pending, {} cooldown)",
                    host_count, ban_count, skipped_banned, skipped_connected, skipped_pending, skipped_cooldown);

                // Re-seed if host pool is too low
                if (host_count < settings_.host_pool_capacity / 4) {
                    spdlog::info("[p2p_node] Host pool low ({}), triggering re-seed...", host_count);
                    co_await run_seeding();
                }
            } else {
                spdlog::debug("[p2p_node] Attempting {} parallel connections (need {}, have {})",
                    addresses.size(), needed, current_count);

                // Use task_group for structured concurrency - no detached!
                task_group connection_tasks("connection_tasks", executor);

                for (auto const& addr : addresses) {
                    auto const authority = infrastructure::config::authority(addr);
                    auto const ip = normalized_address(authority);

                    // Add to pending connections before spawning
                    pending_connections_.insert(ip);

                    auto task_name = fmt::format("conn_{}:{}", authority, conn_task_counter_.fetch_add(1));
                    connection_tasks.spawn(task_name, [this, addr, ip]() -> ::asio::awaitable<void> {
                        auto const authority = infrastructure::config::authority(addr);
                        spdlog::trace("[p2p_node] Attempting connection to {}", authority);

                        auto result = co_await connect(authority.to_hostname(), authority.port());

                        // Remove from pending connections when done
                        pending_connections_.erase(ip);

                        if (!result) {
                            if (result.error() == error::address_in_use) {
                                // Another live session holds this IP. Keep the
                                // candidate for when that session closes.
                                spdlog::trace("[p2p_node] Retaining occupied discovered address {}", authority);
                                co_return;
                            }
                            spdlog::trace("[p2p_node] Connection failed to {}: {}",
                                authority, result.error().message());
                            // Add to cooldown to prevent rapid reconnection
                            outbound_retry_.connect_failed(ip, std::chrono::steady_clock::now());
                            if ( ! authority.is_overlay() && peer_db_.remove_address(addr)) {
                                spdlog::trace("[p2p_node] Removed failed address {} from database", authority);
                            }
                        } else {
                            // What the session then does is what decides
                            // whether this address is dialled again soon; that
                            // is recorded where the session ends.
                            spdlog::debug("[p2p_node] Connected to {}", authority);
                        }
                    });
                }

                // Wait for ALL connection attempts to complete (structured concurrency!)
                co_await connection_tasks.join();

                // Continue loop to check if we need more connections
                continue;
            }
        }

        // Wait before next check
        // Use shorter interval when we're below target to recover faster from bans
        // Keep wait_time short to allow quick shutdown response
        auto const wait_time = (current_count < target)
            ? std::chrono::milliseconds(500)  // Fast retry when below target
            : std::chrono::seconds(5);        // Normal check when at target

        timer.expires_after(wait_time);
        auto [ec] = co_await timer.async_wait(::asio::as_tuple(::asio::use_awaitable));
        if (ec) {
            break;  // Timer cancelled (shutdown)
        }
    }
}

// =============================================================================
// Peer Supervisor (Structured Concurrency)
// =============================================================================
//
// The peer_supervisor manages all peer lifecycles using the nursery pattern.
// Instead of spawning detached coroutines for each peer, all peer tasks are
// tracked in a task_group and properly awaited on shutdown.
//
// Flow:
//   1. run_inbound() and connect() send peer_events to new_peer_channel_
//   2. peer_supervisor receives events and spawns peer tasks into task_group
//   3. On stop(), stop_signal_ is triggered
//   4. peer_supervisor stops accepting new peers and waits for all tasks to complete
//
// =============================================================================

::asio::awaitable<void> p2p_node::peer_supervisor() {
    spdlog::debug("[p2p_node] peer_supervisor started");

    task_group peer_tasks("peer_tasks", pool_.get_executor());

    // Track ALL spawned peers (including those not yet in manager)
    // This is needed for clean shutdown - manager_.stop_all() only stops
    // peers that completed handshake, but we need to stop ALL peers.
    std::vector<std::weak_ptr<peer_session>> all_spawned_peers;

    // Signal that we're ready to receive peers (deterministic synchronization)
    supervisor_ready_.store(true, std::memory_order_release);

    while (!stopped()) {
        // Wait for new peer event
        // NOTE: We don't use || with stop_signal_ because the || operator in asio
        // waits for BOTH operations to complete, not just the first one.
        // Instead, stop() closes new_peer_channel_ which causes async_receive to return error.
        auto [ec, event] = co_await new_peer_channel_->async_receive(
            ::asio::as_tuple(::asio::use_awaitable));

        if (ec) {
            // Channel closed (stop() was called) or error - exit
            spdlog::debug("[p2p_node] peer_supervisor channel closed: {}", ec.message());
            break;
        }

        auto peer = event.peer;
        auto direction = event.direction;
        auto response_channel = event.response_channel;
        auto lifecycle_ended = event.lifecycle_ended;

        // Lifecycle tasks own peers. Tracking shutdown must not retain every
        // closed session/socket forever as clients disconnect and reconnect.
        std::erase_if(all_spawned_peers, [](auto const& weak) {
            auto current = weak.lock();
            return !current || current->stopped();
        });
        all_spawned_peers.push_back(peer);

        spdlog::debug("[p2p_node] peer_supervisor received {} peer [{}]",
            direction == peer_direction::inbound ? "inbound" : "outbound",
            peer->authority());

        // Spawn FULL peer lifecycle into the task group (tracked, not detached!)
        // This runs: peer->run() && (handshake && add_to_manager && protocols)
        // The && operator ensures both branches run in parallel and we wait for both.
        // When peer disconnects, both exit and && completes.
        auto task_name = fmt::format("peer_{}_{}:{}",
            direction == peer_direction::inbound ? "in" : "out",
            peer->authority(), peer_task_counter_.fetch_add(1));
        // On the session's strand, not the pool: run() races its loops with
        // operator||, and a parallel group's cancellation is emitted from the
        // first completion handler without synchronisation, so everything in
        // the group has to complete on one strand. The channel waits of the
        // handshake and the protocols are selections and need no strand.
        peer_tasks.spawn(task_name, ::asio::co_spawn(peer->get_executor(), [this, peer, direction, response_channel, lifecycle_ended]() -> ::asio::awaitable<void> {
            peer_lifecycle_end outcome;
            detail::scope_action complete([&]() noexcept {
                if (lifecycle_ended) {
                    // Exactly one producer and one buffered record. Publication
                    // follows cleanup; close also latches failed handoffs.
                    (void)lifecycle_ended->try_send(std::move(outcome));
                    lifecycle_ended->close();
                }
            }, true);
            // Set only after this session is admitted. The two branches below
            // share its strand, and cleanup reads it only after both are joined.
            std::optional<std::chrono::steady_clock::time_point> admitted_at;
            std::optional<std::chrono::steady_clock::time_point> transport_ended_at;
            // After the lifecycle record exists, so a refused session still
            // completes it.
            bool const inbound = direction == peer_direction::inbound;
            if (inbound && inbound_count_.fetch_add(1) >= settings_.inbound_connections) {
                inbound_count_.fetch_sub(1);
                peer->stop();
                co_return;
            }
            struct inbound_slot {
                std::atomic<size_t>* count;
                ~inbound_slot() { if (count) count->fetch_sub(1); }
            } slot{inbound ? &inbound_count_ : nullptr};
            try {
                co_await (
                    [&]() -> ::asio::awaitable<void> {
                        detail::scope_action ended([&]() noexcept {
                            transport_ended_at = std::chrono::steady_clock::now();
                        }, true);
                        co_await peer->run();
                        spdlog::debug("[p2p_node] Peer [{}] run() completed", peer->authority());
                    }() &&
                    [&]() -> ::asio::awaitable<void> {
                        // Generate nonce for handshake and set on peer for identification
                        uint64_t nonce = generate_nonce();
                        peer->set_nonce(nonce);
                        auto config = make_handshake_config(settings_, top_block_.load().height(), nonce);

                        // Perform handshake (uses channels - run() is already running!)
                        auto handshake_result = co_await perform_handshake(*peer, config);

                        if (!handshake_result) {
                            spdlog::debug("[p2p_node] Handshake failed for [{}]: {}",
                                peer->authority(), handshake_result.error().message());
                            // Send failure response if caller is waiting
                            if (response_channel) {
                                response_channel->try_send(std::error_code{}, handshake_response{handshake_result.error()});
                            }
                            peer->stop();
                            spdlog::debug("[p2p_node] Peer [{}] lambda completed (handshake failed)", peer->authority());
                            co_return;
                        }

                        // Add to peer manager
                        auto add_ec = co_await manager_.add(peer, direction == peer_direction::outbound);
                        if (add_ec != error::success) {
                            spdlog::debug("[p2p_node] Failed to add peer [{}] to manager: {}",
                                peer->authority(), add_ec.message());
                            if (response_channel) {
                                response_channel->try_send(std::error_code{}, handshake_response{add_ec});
                            }
                            peer->stop();
                            spdlog::debug("[p2p_node] Peer [{}] lambda completed (add failed)", peer->authority());
                            co_return;
                        }

                        admitted_at = std::chrono::steady_clock::now();

                        // Update peer_database with version info from handshake
                        if (auto ver = peer->peer_version(); ver && peer->has_peer_address()) {
                            auto [record, result] = peer_db_.get_or_create(peer->authority());
                            using enum get_result;
                            if (result != created_not_stored) {
                                // Record is in database (was existing or just created)
                                record.user_agent = ver->user_agent();
                                record.services = ver->services();
                                record.record_success();
                                (void)peer_db_.update(record);
                            }
                            // If created_not_stored: at capacity, data is lost (acceptable)
                        }

                        // Notify sync layer of new peer (CSP pattern)
                        spdlog::debug("[p2p_node:peer_event] CONNECTED: {} (nonce={})",
                            peer->authority(), peer->nonce());
                        peer_notification_channel_->try_send(
                            peer_notification{peer, peer_event_type::connected});

                        // Send initial ping to get latency data
                        {
                            auto const ping_nonce = generate_ping_nonce();
                            domain::message::ping ping_msg(ping_nonce);
                            auto ec = co_await peer->send(ping_msg);
                            if (ec == error::success) {
                                peer->record_ping_sent(ping_nonce);
                            }
                        }

                        // Announce our capabilities right after the handshake,
                        // the way BCHN does: prefer header announcements and
                        // offer compact blocks (BIP-152 v1). Best-effort. The
                        // fee filter is the peer's service's: its first is due
                        // as the service starts. Compact blocks go only to a
                        // peer whose version knows them. Up to three peers are
                        // asked to send new blocks as a cmpctblock (high
                        // bandwidth), the rest to announce them first (low
                        // bandwidth); a slot is the peer's until its protocols
                        // end.
                        co_await peer->send(domain::message::send_headers{});
                        if (peer->negotiated_version() >= domain::message::send_compact::version_minimum) {
                            // Asked of the owner of the peers, which counts
                            // the slots and frees this one when the peer goes.
                            bool const high_bandwidth = compact_high_bandwidth_
                                && co_await manager_.take_compact_slot(peer, max_high_bandwidth_compact_peers);
                            co_await peer->send(domain::message::send_compact(high_bandwidth, 1));
                        }
#if defined(KTH_WITH_I2P)
                        if (sam_ && settings_.i2p_accept_incoming && peer->wants_addrv2()) {
                            if (auto local = sam_->local_address()) {
                                auto address = local->to_network_address();
                                address.set_timestamp(uint32_t(zulu_time()));
                                address.set_services(settings_.services);
                                infrastructure::message::network_address::list own_addresses{address};
                                co_await send_addresses_auto(*peer, own_addresses);
                            }
                        }
#endif

                        // Send success response to caller
                        if (response_channel) {
                            response_channel->try_send(std::error_code{}, handshake_response{error::success});
                        }

                        // Run protocols until peer disconnects
                        co_await run_peer_protocols(peer, handshake_result->ws_discovery);

                        spdlog::debug("[p2p_node] Peer [{}] lambda completed (protocols ended)", peer->authority());
                    }()
                );
                spdlog::debug("[p2p_node] Peer [{}] && operator completed", peer->authority());
            } catch (std::exception const& e) {
                spdlog::debug("[p2p_node] Peer [{}] task exception: {}",
                    peer->authority(), e.what());
                // Send error response if caller is still waiting
                if (response_channel) {
                    response_channel->try_send(std::error_code{}, handshake_response{error::operation_failed});
                }
            } catch (...) {
                spdlog::debug("[p2p_node] Peer [{}] task threw an unknown exception", peer->authority());
                if (response_channel) {
                    response_channel->try_send(std::error_code{}, handshake_response{error::operation_failed});
                }
            }

            // Exceptions from either branch still release only this admitted
            // session. Removal finishes before disconnect notices and before
            // the completion guard wakes a configured endpoint's retry owner.
            peer->stop();
            if (admitted_at) {
                outcome.admitted = true;
                // Handler cleanup may outlive the transport. Only the live
                // transport counts toward a successful connection's duration.
                outcome.connected_for = std::max(
                    transport_ended_at.value_or(*admitted_at) - *admitted_at,
                    std::chrono::steady_clock::duration::zero());
                // A short connection is not evidence of a protocol offence:
                // a browser may close a tab, or a transport/proxy may restart.
                // Keep an outbound retry cooldown, but never turn normal
                // session lifecycle into IP-wide misbehavior points. Actual
                // malformed/invalid protocol data keeps its existing scoring.
                auto const connection_duration = outcome.connected_for;
                // The record lives in a container, which can fail to grow. That
                // must not keep the session in the manager: the address is then
                // simply not left alone, and the teardown below goes on. The
                // record is kept by address, and a destination reached through
                // the proxy by hostname has none; an I2P or onion peer has its own.
                if (direction == peer_direction::outbound && peer->has_peer_address()) {
                    try {
                        auto const ip = normalized_address(peer->authority());
                        if (peer->stop_reason() == error::peer_throttling) {
                            // Closed by the download for serving no blocks.
                            outbound_retry_.session_unproductive(ip, std::chrono::steady_clock::now());
                        } else {
                            outbound_retry_.session_ended(ip, connection_duration,
                                std::chrono::steady_clock::now());
                        }
                        if (auto const in_a_row = outbound_retry_.short_sessions(ip); in_a_row != 0) {
                            spdlog::debug("[p2p_node] Short or unproductive outbound connection to {} ({}ms, {} in a row), "
                                "cooling down retries for {}s",
                                peer->authority(),
                                std::chrono::duration_cast<std::chrono::milliseconds>(connection_duration).count(),
                                in_a_row, detail::outbound_retry::cooldown_after(in_a_row).count());
                        }
                    } catch (std::exception const& e) {
                        spdlog::warn("[p2p_node] Could not record the retry cooldown of {}: {}",
                            peer->authority(), e.what());
                    }
                }
                // Removed only now, with the cooldown already recorded: once the
                // session is gone from the manager the outbound loop may pick
                // its address again, and must find it cooling.
                co_await manager_.remove(peer);

                // Notify sync layer of peer disconnection (CSP pattern)
                spdlog::debug("[p2p_node:peer_event] DISCONNECTED: {} (nonce={})",
                    peer->authority(), peer->nonce());
                peer_notification_channel_->try_send(
                    peer_notification{peer, peer_event_type::disconnected});
                // And the relay, so what this peer was asked passes to
                // another announcer now.
                // Waited for, not tried: this is not a read loop, and a
                // session's end the relay never hears would keep it.
                // A stopping node closes the channel, which ends it.
                if (settings_.relay_transactions) {
                    auto handed = co_await ::asio::experimental::make_select(
                        ::asio::experimental::send(tx_relay_->commands,
                            detail::tx_relay_command{detail::tx_peer_gone{peer->nonce()}})
                    ).async_wait(co_await ::asio::this_coro::executor, {}, stop_token(),
                        ::asio::as_tuple(::asio::deferred));
                    (void)handed;
                }

            }

            spdlog::debug("[p2p_node] Peer [{}] full lifecycle completed", peer->authority());
        }, ::asio::use_awaitable));
    }

    spdlog::debug("[p2p_node] peer_supervisor stopping {} spawned peers before join",
        all_spawned_peers.size());

    // Stop ALL spawned peers (including those not yet in manager)
    // This ensures peers still in handshake phase are also stopped,
    // allowing their run() to exit and peer_tasks.join() to complete.
    for (auto const& weak : all_spawned_peers) {
        if (auto peer = weak.lock()) peer->stop();
    }

    spdlog::debug("[p2p_node] peer_supervisor waiting for {} active peer tasks",
        peer_tasks.active_count());

    // Debug: identify which peers might be stuck
    for (auto const& weak : all_spawned_peers) {
        if (auto peer = weak.lock(); peer && !peer->stopped()) {
            spdlog::warn("[p2p_node] Peer [{}] still not stopped after stop() call!", peer->authority());
        }
    }

    // Log peers that are still "active" (their task hasn't completed)
    spdlog::debug("[p2p_node] Waiting for peer_tasks.join() - if this hangs, check which peer task didn't complete");

    // CRITICAL: Wait for all peer tasks to complete
    // This is the structured concurrency guarantee - no orphaned tasks!
    co_await peer_tasks.join();

    spdlog::debug("[p2p_node] peer_supervisor finished - all peer tasks completed");
}

uint64_t p2p_node::generate_nonce() {
    return pseudo_random::generate<uint64_t>();
}

// static
uint64_t p2p_node::generate_ping_nonce() {
    // peer_session tracks the in-flight ping in `pending_ping_nonce_`, using
    // zero to mean "none in flight" (see record_pong_received). A zero nonce
    // would therefore make the peer's own echo look unsolicited and drop the
    // latency sample, so never hand one out.
    //
    // Drawing over [1, max] says that directly. BCHN spells the same thing as a
    // retry loop (`while (nonce == 0) GetRandBytes(...)`) for want of a bounded
    // draw; ours rejects the same single value, just inside generate().
    return pseudo_random::generate<uint64_t>(1, max_uint64);
}

} // namespace kth::node
