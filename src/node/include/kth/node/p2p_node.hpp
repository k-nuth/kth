// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NETWORK_P2P_NODE_HPP
#define KTH_NETWORK_P2P_NODE_HPP

#include <atomic>
#include <stop_token>
#include <chrono>
#include <functional>
#include <mutex>

#include <boost/unordered/unordered_flat_set.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/unordered/concurrent_flat_map.hpp>
#include <boost/unordered/concurrent_flat_set.hpp>
#include <boost/unordered/unordered_flat_map.hpp>

#include <kth/domain.hpp>
#include <kth/infrastructure.hpp>

#include <kth/network/define.hpp>
#include <kth/network/normalized_address.hpp>
#if defined(KTH_WITH_I2P)
#include <kth/network/sam.hpp>
#endif
#include <kth/network/peer_database.hpp>
#include <kth/network/peer_manager.hpp>
#include <kth/network/peer_session.hpp>
#include <kth/network/protocols_coro.hpp>
#include <kth/network/settings.hpp>

#include <kth/node/detail/outbound_retry.hpp>
#include <kth/node/detail/tx_announcements.hpp>

#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <asio/thread_pool.hpp>

namespace kth::node::detail { struct p2p_node_test_seam; }
namespace kth::node::detail { struct ws_discovery_inbox; }

namespace kth::node::sync {
struct compact_block_receiver;
} // namespace kth::node::sync

namespace kth::node {
using namespace kth::network;

using kth::awaitable_expected;

// =============================================================================
// Message Handler Interface
// =============================================================================

/// Result of processing a message
enum class message_result {
    continue_processing,  // Keep processing messages
    disconnect,           // Disconnect the peer
    handled,              // Message was handled, continue
    not_handled           // Message was not handled by this handler
};

/// Handler for incoming raw messages
/// Return message_result to indicate what to do next
using message_handler_fn = std::function<::asio::awaitable<message_result>(
    peer_session& peer,
    raw_message const& msg
)>;

/// Handler for typed (already parsed) messages
/// Template parameter Message is the domain message type (e.g., domain::message::ping)
template <typename Message>
using typed_message_handler_fn = std::function<::asio::awaitable<message_result>(
    peer_session& peer,
    Message const& msg
)>;

/// Creates a raw message handler from a typed handler
/// Handles parsing boilerplate: byte_reader creation, from_data call, error handling
template <typename Message>
message_handler_fn make_handler(typed_message_handler_fn<Message> typed_handler) {
    return [typed_handler = std::move(typed_handler)](
        peer_session& peer,
        raw_message const& raw
    ) -> ::asio::awaitable<message_result> {
        byte_reader reader(raw.payload);
        auto result = Message::from_data(reader, peer.negotiated_version());

        if (!result) {
            spdlog::debug("[handler] Failed to parse {} from [{}]",
                Message::command, peer.authority());
            co_return message_result::continue_processing;
        }

        co_return co_await typed_handler(peer, *result);
    };
}

/// Overload for function pointers
template <typename Message>
message_handler_fn make_handler(
    ::asio::awaitable<message_result>(*handler)(peer_session&, Message const&)
) {
    return make_handler<Message>(typed_message_handler_fn<Message>(handler));
}

/// Dispatcher that routes messages to appropriate handlers
/// This is the mutable part - handlers can be added/removed
class KN_API message_dispatcher {
public:
    /// Process a message through registered handlers
    /// Returns true to continue, false to disconnect
    ::asio::awaitable<bool> dispatch(peer_session& peer, raw_message const& msg);

    /// Register a raw handler for a specific command
    void register_handler(std::string_view command, message_handler_fn handler);

    /// Register a typed handler for a specific message type
    /// The message type must have a static 'command' string member
    template <typename Message>
    void register_handler(typed_message_handler_fn<Message> handler) {
        handlers_.insert_or_assign(std::string{Message::command}, make_handler<Message>(std::move(handler)));
    }

    /// Register a typed handler from a function pointer
    template <typename Message>
    void register_handler(::asio::awaitable<message_result>(*handler)(peer_session&, Message const&)) {
        handlers_.insert_or_assign(std::string{Message::command}, make_handler<Message>(handler));
    }

    /// Register a default handler for unhandled messages
    void set_default_handler(message_handler_fn handler);

    /// Register a handler that runs in the peer's service instead of in its
    /// read loop: dispatch() hands the message to the peer's bounded
    /// served_requests() queue and returns, and serve() runs the handler.
    /// For requests whose answer waits on the peer's data queue.
    template <typename Message>
    void register_served_handler(typed_message_handler_fn<Message> handler) {
        served_handlers_.insert_or_assign(std::string{Message::command}, make_handler<Message>(std::move(handler)));
    }

    /// Announces a tip to one peer. `last_announced` is what this peer's
    /// service last announced to it; the handler updates it.
    using tip_announcement_fn = std::function<::asio::awaitable<void>(
        peer_session&, hash_digest const& tip, std::optional<hash_digest>& last_announced)>;

    /// Set the handler for the tips owed to each peer (peer_session::announce_tip).
    void set_tip_announcement_handler(tip_announcement_fn handler);

    /// The fee filter (BIP133) to send `peer` now, or nothing when it gets
    /// none (it predates BIP133, or the node does not relay transactions).
    using fee_filter_fn = std::function<::asio::awaitable<std::optional<uint64_t>>(peer_session&)>;

    /// Set it. Without one, no peer is sent a fee filter.
    void set_fee_filter_handler(fee_filter_fn handler);

    /// A draw in [0, 1), for the fee filter schedule's random delays.
    using unit_draw_fn = std::function<double()>;

    /// Set it. Uniformly random when unset; controls set their own. The
    /// announcements' delays draw from it too.
    void set_fee_filter_draw(unit_draw_fn draw);

    /// Set where each peer's service reads the transactions it announces
    /// (detail/tx_announcements.hpp). Without it, none are announced.
    void set_tx_announcement_handler(detail::tx_announcement_sources sources);

    /// The peer's service: runs the served handlers on the requests dispatch()
    /// handed over, in arrival order, announces the tip owed to the peer, and
    /// sends it the fee filter on its schedule (detail/fee_filter.hpp) and
    /// the admitted transactions it is owed on theirs
    /// (detail/tx_announcements.hpp), until the session closes its queues. A
    /// handler asking to disconnect stops the session.
    ::asio::awaitable<void> serve(peer_session& peer);

private:
    ::asio::awaitable<void> answer_mempool(peer_session& peer,
                                           detail::tx_announcement_schedule* announcing);
    ::asio::awaitable<void> announce_transactions(peer_session& peer,
                                                  detail::tx_announcement_schedule& schedule);

    boost::unordered_flat_map<std::string, message_handler_fn> handlers_;
    boost::unordered_flat_map<std::string, message_handler_fn> served_handlers_;
    tip_announcement_fn tip_announcement_;
    fee_filter_fn fee_filter_;
    unit_draw_fn fee_filter_draw_;
    detail::tx_announcement_sources tx_announcement_;
    message_handler_fn default_handler_;
};

// =============================================================================
// Connection result (combines peer_session with handshake info)
// =============================================================================

struct connection_result {
    peer_session::ptr session;
    handshake_result handshake;
};

// =============================================================================
// Peer event (for peer_supervisor channel)
// =============================================================================

enum class peer_direction {
    inbound,
    outbound
};

/// Result of handshake sent back to connect() caller
struct handshake_response {
    code result;  // error::success or error code
};

/// Channel type for handshake response (one-shot)
using handshake_response_channel = concurrent_channel<handshake_response>;

struct peer_lifecycle_end {
    bool admitted = false;
    std::chrono::steady_clock::duration connected_for{};
};

using peer_lifecycle_channel = select_channel<peer_lifecycle_end>;

struct peer_event {
    peer_session::ptr peer;
    peer_direction direction;
    // Optional response channel for connect() to wait on handshake result
    // If nullptr, no response is expected (e.g., for seeding connections)
    std::shared_ptr<handshake_response_channel> response_channel;
    // Closed only after the supervisor has joined the full session lifecycle.
    // A configured endpoint's owner waits here before attempting a replacement.
    std::shared_ptr<peer_lifecycle_channel> lifecycle_ended = nullptr;
};

/// Type of peer lifecycle event for sync layer notification
enum class peer_event_type { connected, disconnected };

/// Notification sent to sync layer when peer connects or disconnects
struct peer_notification {
    peer_session::ptr peer;
    peer_event_type event;
};

namespace detail {
struct header_ingest_channels;
struct tx_relay_channels;
class tx_relay_backlog;
#if defined(KTH_WITH_NEUTRINO)
struct compact_filter_channels;
#endif
} // namespace detail

/// Woken when at least one block has been announced. Carries nothing: the
/// announcement itself is registered on the node before this is sent, so a wake
/// that is dropped because one is already queued costs nothing — whoever
/// answers the queued one drains everything registered by then.
struct blocks_announced {};

// =============================================================================
// P2P Node (main networking class)
// =============================================================================

class KN_API p2p_node {
public:
    using ptr = std::shared_ptr<p2p_node>;
    using address = domain::message::network_address;

    explicit p2p_node(network::settings const& settings);
    ~p2p_node();

    // Lifecycle
    // -------------------------------------------------------------------------

    /// Start the node (load hosts, seed if needed).
    ///
    /// @par Single-use, and single-use from the ADMISSION
    /// A p2p_node can be started ONCE. A second call returns
    /// `error::operation_failed`, including after a clean stop, and including
    /// when the first call went on to fail: what is consumed is the admission,
    /// not the success. An object whose start failed is finished, not ready to
    /// try again.
    ///
    /// This is an observable change. The previous behaviour admitted a second
    /// start whenever the service state said "not running", which it did after
    /// every stop, and then ran it over channels that stop() had closed and a
    /// thread pool that join() had ended. It returned success and did nothing;
    /// the refusal says so instead.
    ///
    /// Restarting would mean rebuilding the pool, the channels and the tasks.
    /// Until something does that, construct a new node.
    ::asio::awaitable<code> start();

    /// Run the node (start accepting connections and connecting to peers).
    ///
    /// Admitted once, like start(). A second call returns
    /// `error::operation_failed` rather than spawning the network tasks again --
    /// among them the status task, which would then be a second coroutine waiting
    /// on the one status_timer_, so a cancellation would end whichever of them
    /// happened to be waiting.
    ::asio::awaitable<code> run();

    /// Stop the node
    void stop();

    /// Block until all work is complete
    void join();

    // Properties
    // -------------------------------------------------------------------------

    [[nodiscard]]
    network::settings const& network_settings() const;

    [[nodiscard]]
    bool stopped() const;

    /// A token that is stopped by stop(). What stopped() reports by polling,
    /// this reports as an event: a selection armed with it completes with
    /// operation_aborted the moment the node is stopped, from any thread. The
    /// sync layer waits on it instead of re-reading stopped() on a timer.
    [[nodiscard]]
    std::stop_token stop_token() const;

    [[nodiscard]]
    size_t connection_count() const;

    [[nodiscard]]
    infrastructure::config::checkpoint top_block() const;

    void set_top_block(infrastructure::config::checkpoint const& top);
    void set_top_block(infrastructure::config::checkpoint&& top);

    /// Register a message handler injected by the node. This is how chain-backed
    /// replies (e.g. the BIP-35 `mempool` -> inv) are served: the node owns the
    /// bridge to the blockchain and supplies the handler, so p2p_node itself
    /// stays chain-agnostic (the network layer must not know about the chain).
    template <typename Message>
    void register_message_handler(typed_message_handler_fn<Message> handler) {
        dispatcher_.register_handler<Message>(std::move(handler));
    }

    /// Register a node handler that runs in each peer's service, off its read
    /// loop (see message_dispatcher::register_served_handler).
    template <typename Message>
    void register_served_message_handler(typed_message_handler_fn<Message> handler) {
        dispatcher_.register_served_handler<Message>(std::move(handler));
    }

    /// Set the node's handler for the tips owed to each peer.
    void set_tip_announcement_handler(message_dispatcher::tip_announcement_fn handler) {
        dispatcher_.set_tip_announcement_handler(std::move(handler));
    }

    /// Set the node's handler for the fee filter each peer is sent.
    void set_fee_filter_handler(message_dispatcher::fee_filter_fn handler) {
        dispatcher_.set_fee_filter_handler(std::move(handler));
    }

    /// Set where each peer's service reads the transactions it announces.
    void set_tx_announcement_handler(detail::tx_announcement_sources sources) {
        dispatcher_.set_tx_announcement_handler(std::move(sources));
    }

    /// The node's compact block receiver (BIP152), set before run() and
    /// outliving it. The read loop offers it each cmpctblock and blocktxn,
    /// without waiting. Without one a cmpctblock contributes its header
    /// alone, and a blocktxn is not taken.
    void set_compact_block_receiver(sync::compact_block_receiver* receiver);

    /// Peers asked at once to send new blocks as a cmpctblock before they
    /// announce them (BIP152 high bandwidth, sendcmpct(1, 1)), as BIP152
    /// recommends and BCHN does. The others are asked for low bandwidth.
    static constexpr size_t max_high_bandwidth_compact_peers = 3;

    /// node.compact_blocks_high_bandwidth. Off, every peer is asked for low
    /// bandwidth (sendcmpct(0, 1)). Set before run().
    void set_compact_high_bandwidth(bool enabled);

    // Manual connections
    // -------------------------------------------------------------------------

    /// Connect to a specific peer and perform handshake
    awaitable_expected<peer_session::ptr> connect(
        std::string const& host,
        uint16_t port);

    // Host management
    // -------------------------------------------------------------------------

    [[nodiscard]]
    size_t address_count() const;

    bool store(address const& addr);
    code fetch_address(address& out) const;
    bool remove(address const& addr);

    // Broadcasting
    // -------------------------------------------------------------------------

    /// Broadcast a message to all connected peers
    template <typename Message>
    ::asio::awaitable<size_t> broadcast(Message const& message) {
        co_return co_await manager_.broadcast(message);
    }

    // Peer access
    // -------------------------------------------------------------------------

    /// Get the peer manager (for advanced use)
    [[nodiscard]]
    peer_manager& peers();

    /// Get the channel that receives peer lifecycle events (CSP pattern)
    /// Use this to subscribe to peer connection/disconnection events.
    [[nodiscard]]
    /// Connected / disconnected peers, a select_channel: the consumer waits
    /// on it with stop_token() (no timer race), producers use try_send.
    select_channel<peer_notification>& peer_events();

    // -------------------------------------------------------------------------
    // Block headers and announcements
    // -------------------------------------------------------------------------
    //
    // Every block header that arrives — in a `headers`, or opening a
    // `cmpctblock` — goes to one ingest, whether or not anything asked for it:
    // the wire cannot tell an answer from an announcement, so neither is
    // treated as an answer. An `inv` carries no header, only hashes, and those
    // are registered as announcements instead, under a mutex, because they
    // arrive on several peer strands at once. Its channel is only a doorbell.
    // The exception is a `cmpctblock` the node takes to rebuild its block
    // (set_compact_block_receiver): its header comes in with the block.

    /// What the read loop does with `headers`, `cmpctblock`, `blocktxn` and
    /// `inv` before anything else sees them. Answers whether the message was
    /// consumed: `headers` is, and a `blocktxn` the reconstruction waiting for
    /// it took; the others carry on to the dispatcher. Any other command is
    /// left alone.
    [[nodiscard]]
    bool observe_block_message(peer_session::ptr const& peer, raw_message const& raw);

    /// The same, keeping in `backlog` the transaction entries the relay could
    /// not take: the read loop's own, handed over again at its next turn.
    /// Without one (above), what the relay refuses is dropped.
    [[nodiscard]]
    bool observe_block_message(peer_session::ptr const& peer, raw_message const& raw,
                               detail::tx_relay_backlog& backlog);

    /// What the read loop does next with `tx` and `notfound`: hands them to the
    /// transaction relay when the node relays transactions, never waiting.
    /// Answers whether the message was consumed: `tx` is, whatever becomes of
    /// it; `notfound` carries on. A `feefilter` is consumed and kept in the
    /// peer's tx_inventory, as is every transaction the peer sends or
    /// announces, as known to it. Any other command is left alone. The
    /// transaction entries of an `inv` go to the relay from
    /// observe_block_message, which reads the `inv` once for both.
    [[nodiscard]]
    bool observe_transaction_message(peer_session::ptr const& peer, raw_message const& raw);

    [[nodiscard]]
    bool observe_transaction_message(peer_session::ptr const& peer, raw_message const& raw,
                                     detail::tx_relay_backlog& backlog);

    /// The channels into the header ingest: what the read loops submit to, and
    /// what the sync layer's ingest task owns and drains. Closed by stop().
    [[nodiscard]]
    detail::header_ingest_channels& header_ingest();

    /// The channel into the transaction relay: the transaction entries of each
    /// `inv` and `notfound`, every `tx`, and the sessions that end, submitted
    /// by the read loops when the node relays transactions
    /// (network.relay_transactions). Owned and drained by the relay task.
    /// Closed by stop().
    [[nodiscard]]
    detail::tx_relay_channels& tx_relay();

#if defined(KTH_WITH_NEUTRINO)
    /// What the peers' services ask of the compact filter index, and the ring
    /// of each connected tip (detail/compact_filters.hpp). Owned and drained by
    /// the index when the node serves compact filters. Closed by stop().
    [[nodiscard]]
    detail::compact_filter_channels& compact_filters();
#endif

    /// What was announced since the last take. `overflowed` says the registry
    /// refused hashes for want of room, so the list is not the whole story and
    /// something unaccounted for may be missing — a consumer that cannot verify
    /// must assume it is.
    struct announced_blocks {
        hash_list hashes;
        bool overflowed{false};
    };

    /// Register announced block hashes and ring the doorbell.
    void announce_blocks(hash_list const& hashes);

    /// Take everything registered since the last call.
    [[nodiscard]]
    announced_blocks take_announced_blocks();

    /// The doorbell. Woken by announce_blocks(), never carries the hashes.
    [[nodiscard]]
    concurrent_channel<blocks_announced>& block_announcements();

    /// Get the thread pool
    [[nodiscard]]
    threadpool& thread_pool();

    // Message handling
    // -------------------------------------------------------------------------

    /// Get the message dispatcher for registering handlers
    [[nodiscard]]
    message_dispatcher& dispatcher();

    // Ban management
    // -------------------------------------------------------------------------

    /// Ban a peer (convenience method)
    void ban_peer(
        peer_session::ptr const& peer,
        std::chrono::seconds duration = std::chrono::hours{24},
        ban_reason reason = ban_reason::node_misbehaving);

    /// Check if an address is banned
    [[nodiscard]]
    bool is_banned(infrastructure::config::authority const& authority) const;

    /// Check if a peer is slow based on download performance
    /// @param authority The peer's address
    /// @param threshold_ms Threshold in ms/block (default 500ms)
    [[nodiscard]]
    bool is_slow_peer(infrastructure::config::authority const& authority,
                      double threshold_ms = 500.0) const;

    /// Get peer's average download speed (ms per block), 0.0 if unknown
    [[nodiscard]]
    double get_peer_speed(infrastructure::config::authority const& authority) const;

    // Peer database (unified peer storage with reputation and ban management)
    // -------------------------------------------------------------------------

    /// Get the peer database
    [[nodiscard]]
    peer_database& peer_db();

    [[nodiscard]]
    peer_database const& peer_db() const;

    /// Report misbehavior from a peer, returns true if peer should be banned
    /// @param peer The peer that misbehaved
    /// @param score Misbehavior score to add (default thresholds: 10=minor, 50=major, 100=ban)
    /// @param reason Human-readable reason for logging
    /// @return true if peer exceeded ban threshold and was banned
    bool report_misbehavior(
        peer_session::ptr const& peer,
        int score,
        std::string_view reason = {});

    /// Report misbehavior by authority
    bool report_misbehavior(
        infrastructure::config::authority const& authority,
        int score,
        std::string_view reason = {});

    /// Record block download performance for a peer
    void record_peer_performance(
        peer_session::ptr const& peer,
        uint32_t blocks,
        uint32_t time_ms);

    /// Record block download performance by authority
    void record_peer_performance(
        infrastructure::config::authority const& authority,
        uint32_t blocks,
        uint32_t time_ms);

private:
    // Internal coroutines
    ::asio::awaitable<void> run_seeding();
    ::asio::awaitable<void> run_outbound();
    ::asio::awaitable<void> run_inbound();
#if defined(KTH_WITH_I2P)
    ::asio::awaitable<void> run_i2p_inbound();
#endif
    ::asio::awaitable<void> run_peer_protocols(peer_session::ptr peer, bool discovery);
    ::asio::awaitable<void> read_peer_messages(peer_session::ptr peer, bool discovery);
    ::asio::awaitable<void> maintain_outbound_connections();
    ::asio::awaitable<void> maintain_configured_peer(std::string host, uint16_t port);
    ::asio::awaitable<bool> wait_configured_retry(std::chrono::seconds delay);
    awaitable_expected<peer_session::ptr> connect(
        std::string const& host, uint16_t port,
        std::shared_ptr<peer_lifecycle_channel> lifecycle_ended);

    // Whether this node can dial `address`: an I2P peer only through a SAM
    // session that is up, and an onion peer only through the proxy. The peer
    // database keeps the others, and they are not picked to connect to.
    [[nodiscard]]
    bool reachable(infrastructure::config::authority const& address) const;

    // The I2P address this node gives its I2P peers as its own: none without
    // a session that is up, or with net.i2p_accept_incoming off.
    [[nodiscard]]
    std::optional<infrastructure::config::authority> i2p_self() const;

    // Peer supervisor - manages all peer lifecycles (structured concurrency)
    ::asio::awaitable<void> peer_supervisor();

    // Helper for seeding - takes params by value to avoid lambda capture issues
    ::asio::awaitable<void> connect_to_seed(
        std::string seed_host,
        uint16_t seed_port,
        std::shared_ptr<std::atomic<size_t>> seeds_completed,
        std::stop_token enough);

    uint64_t generate_nonce();

    /// Draw a ping nonce. Never zero -- zero is peer_session's "no ping in
    /// flight" sentinel.
    static
    uint64_t generate_ping_nonce();

    network::settings const& settings_;
    threadpool pool_;
    peer_manager manager_;
    peer_database peer_db_;  // Unified peer storage (hosts, bans, and reputation)
#if defined(KTH_WITH_I2P)
    // The SAM session I2P peers are dialled and accepted through: none without
    // net.i2psam, or with a bridge that is not a numeric IP and port, which
    // start() refuses. Dials share it while they run.
    std::shared_ptr<network::sam_session> sam_;
#endif

    // Track IPs currently being connected to (for deduplication)
    // Prevents multiple simultaneous connection attempts to the same IP, and
    // to the same I2P or onion address
    boost::concurrent_flat_set<network::normalized_address, network::salted_address_hasher> pending_connections_;

    // Addresses left alone for a while: the ones that could not be reached,
    // and the ones whose sessions keep ending at once.
    detail::outbound_retry outbound_retry_;

    // Acceptor for inbound connections
    std::unique_ptr<::asio::ip::tcp::acceptor> acceptor_;

    /// Native WS listener owns its acceptor on its own execution context.
    ::asio::awaitable<void> run_websocket_inbound();
    ::asio::awaitable<void> run_websocket_discovery();
    std::unique_ptr<detail::ws_discovery_inbox> ws_discovery_;

    /// The whole lifecycle, in one atomic word.
    ///
    /// @par Why one value and not several flags
    /// The admission and the active state used to be two atomics — `start()` took
    /// an admission and then published the active state as a separate step — and
    /// two atomics are not one transition: a `stop()` landing between them read
    /// the INITIAL "stopped", concluded there was nothing to stop, and returned,
    /// leaving a node running after the stop that was meant to end it had already
    /// come back.
    ///
    /// A mutex around both steps would fix that by serialising it. One value
    /// removes it instead: there is nothing to serialise when the admission and
    /// the state ARE the same word. start() is one compare-exchange and stop() is
    /// one exchange, and neither needs to say what it holds across what.
    ///
    /// @par The transitions, all of them
    /// `fresh → active` is the only admission, so a start is admitted once and
    /// the compare-exchange says so. Anything `→ stopped` is a stop, and the value
    /// it replaces says what that stop has to do: `active` means there is work,
    /// `fresh` means nothing was ever running but the claim still counts — a stop
    /// that arrives before a start refuses that start rather than being forgotten
    /// — and `stopped` means someone got there first.
    ///
    /// Nothing goes back. `stopped → active` would be a restart, and restarting
    /// would mean rebuilding the pool and the channels, not changing this value.
    ///
    /// @par `active`, not `running`
    /// It is published BEFORE the database load and the seeding finish, so it
    /// says "the lifecycle has been consumed and not stopped", not "the start
    /// succeeded". A stop arriving during that work still finds `active` and
    /// tears down, which is the point.
    ///
    /// @par What this does NOT do
    /// It makes the lifecycle DECISION one step. It does not serialize the rest
    /// of start()'s work against a teardown running beside it — that concurrency
    /// predates this and is not what this change addresses. What it closes is a
    /// stop being lost in the transition itself.
    enum class lifecycle_state : uint8_t { fresh, active, stopped };
    std::atomic<lifecycle_state> lifecycle_{lifecycle_state::fresh};

    /// Requested by stop(), once, whatever state it found; see stop_token().
    std::stop_source stop_source_;

    /// Whether run() has already spawned the network tasks.
    ///
    /// Monotonic and never cleared, not even when run() returns: the whole object
    /// is single-use, so a node that has run has run.
    ///
    /// @par When it is consumed
    /// Only by a call that gets past the stopped check, which is to say only by a
    /// call on an active node. A run() on a node that was never started answers
    /// `service_stopped` and spends nothing, so the legitimate run() that follows
    /// its start is still admitted.
    ///
    /// @par Deliberately NOT a fourth lifecycle state
    /// That word exists because an admission and an active state had to be
    /// published together. This one is published against nothing: no stop reads
    /// it, and no decision pairs with it. Folding it in would make the transition
    /// table describe two unrelated things.
    ///
    /// @par What it does not do
    /// It stops the tasks from being spawned twice. It does not address a first
    /// run() racing a stop(), which predates this.
    std::atomic<bool> run_admitted_{false};

    /// Serializes everything that touches status_timer_.
    ///
    /// A strand, not the pool's executor. `pool_` is an asio::thread_pool with
    /// several threads, so posting to its executor says nothing about ordering:
    /// the status coroutine can be resuming into expires_after() on one thread
    /// while a cancellation runs on another. Same executor is not serialized
    /// execution, and a clean TSan run would not make it one.
    ///
    /// Declared after pool_ so it is destroyed before the executor it wraps.
    ::asio::strand<::asio::thread_pool::executor_type> status_strand_{
        ::asio::make_strand(pool_.get_executor())};

    /// What the status task waits on, held here so a stop can reach it.
    ///
    /// It used to be a local of that task's coroutine, which is why stopping this
    /// node could take ten seconds with nothing left to do: the wait was only
    /// re-evaluated when the timer expired on its own, the task is detached, and
    /// join() waits for the pool it keeps alive.
    ///
    /// Built on the strand above, and touched only from it.
    ::asio::steady_timer status_timer_{status_strand_};

    /// Ask the status task to look again, now.
    ///
    /// Posted rather than cancelled in place: the wait runs on the pool and stop()
    /// runs on whatever thread asked, and a timer is not safe to cancel from
    /// another thread while it is being waited on.
    ///
    /// A cancellation that arrives before the timer is armed is not lost: stop()
    /// publishes the stopped state first, and the loop re-reads it -- through
    /// stopped() -- before arming.
    ///
    /// @par Why no generation stamp
    /// A wake cannot arrive for a run that is not the current one, because there
    /// is no second run: start() admits ONCE and refuses every call after it,
    /// including after a clean stop. A second admission is structurally
    /// forbidden, so a wake cannot belong to a run other than the current one and
    /// needs no generation stamp to say so.
    ///
    /// The refusal is not decoration. Restarting would mean rebuilding the pool
    /// and the channels — stop() closes new_peer_channel_, stop_signal_ and
    /// peer_notification_channel_, which are built once in the constructor's init
    /// list, and join() on an asio::thread_pool is terminal — so a second run
    /// that was merely admitted would do nothing and say it worked.
    void wake_status_task() noexcept;

    /// Where the status task can be watched. Nothing here is reachable from
    /// outside: the task is detached, logs at info and reports to no one, so
    /// whether a stop cut its wait short or the wait simply expired is
    /// indistinguishable without this.
    enum class status_probe_point { before_arm, armed, woken, reported };

    /// Empty in every build but a control's. Installed only through
    /// detail/p2p_node_test_seam.hpp, which is not installed.
    std::function<void(status_probe_point)> status_probe_;

    void probe_status_task(status_probe_point point) const;

    friend struct detail::p2p_node_test_seam;

    std::atomic<bool> seeded_{false};
    std::atomic<bool> supervisor_ready_{false};  // Signals that peer_supervisor is ready
    std::atomic<int> seed_task_counter_{0};  // For unique seed task names in logging
    std::atomic<int> conn_task_counter_{0};  // For unique connection task names in logging
    std::atomic<int> peer_task_counter_{0};  // For unique peer task names in logging
    kth::atomic<infrastructure::config::checkpoint> top_block_;

    // Message dispatcher for routing messages to handlers
    message_dispatcher dispatcher_;

    // Channels for structured concurrency (peer_supervisor pattern)
    // New peers are sent here by run_inbound/run_outbound, processed by peer_supervisor
    std::unique_ptr<concurrent_channel<peer_event>> new_peer_channel_;

    // Signal to stop the peer_supervisor gracefully
    std::unique_ptr<concurrent_event_channel> stop_signal_;

    // Channel for notifying sync layer of peer lifecycle events (CSP pattern)
    // Peers are sent here on connection (after handshake) and disconnection
    std::unique_ptr<select_channel<peer_notification>> peer_notification_channel_;
    std::unique_ptr<concurrent_channel<blocks_announced>> block_announcement_channel_;

    std::unique_ptr<detail::header_ingest_channels> header_ingest_;
    std::unique_ptr<detail::tx_relay_channels> tx_relay_;
#if defined(KTH_WITH_NEUTRINO)
    std::unique_ptr<detail::compact_filter_channels> compact_filters_;
#endif

    /// Each form a header or an announcement arrives in. Every one of them
    /// states what it does with the message; none accepts a message and
    /// discards it without saying so.
    void ingest_headers(peer_session::ptr const& peer, raw_message const& raw);
    void ingest_compact_block(peer_session::ptr const& peer, raw_message const& raw);
    void announce_from_inventory(peer_session::ptr const& peer, raw_message const& raw,
                                 detail::tx_relay_backlog& backlog);


    /// A cmpctblock or a blocktxn, parsed whole, to the node's compact block
    /// handlers. False when it does not parse, has bytes past its end, or is
    /// not taken.
    bool offer_compact_block(peer_session::ptr const& peer, raw_message const& raw);
    bool deliver_block_transactions(peer_session::ptr const& peer, raw_message const& raw);

    sync::compact_block_receiver* compact_blocks_{nullptr};

    bool compact_high_bandwidth_{true};

    // Peers choose what goes in here, so it is bounded and its membership test
    // is constant time. Beyond the bound new hashes are refused and the refusal
    // is recorded: the coordinator asks once when it cannot tell, which is the
    // same single request any announcement produces.
    static constexpr size_t max_announced_blocks = 1024;

    mutable std::mutex announced_blocks_mutex_;
    boost::unordered_flat_set<hash_digest> announced_blocks_;
    bool announced_blocks_overflowed_{false};
};

} // namespace kth::node

#endif // KTH_NETWORK_P2P_NODE_HPP
