// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SV2_TEMPLATE_PROVIDER_HPP
#define KTH_NODE_SV2_TEMPLATE_PROVIDER_HPP

#include <kth/node/sv2/feature.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/strand.hpp>
#include <asio/experimental/concurrent_channel.hpp>

#include <kth/infrastructure/utility/data.hpp>
#include <kth/blockchain/pools/block_template.hpp>
#include <kth/domain/chain/script.hpp>
#include <kth/domain/config/network.hpp>
#include <kth/node/mining/work_changes.hpp>
#include <kth/node/settings.hpp>
#include <kth/node/sv2/framing.hpp>
#include <kth/node/sv2/messages.hpp>
#include <kth/node/sv2/noise.hpp>
#include <kth/node/sv2/noise_credentials.hpp>

// Stratum V2 Template Provider (sv2-spec 07, Template Distribution Protocol)
// and Mining Protocol listener (sv2-spec 05): the listener, connection setup
// and block template flow. With Noise credentials every connection completes
// the Noise handshake (sv2-spec 04) first and its frames are encrypted;
// without them frames are plaintext, which is why the listener binds to
// localhost by default.

namespace kth::blockchain { struct block_chain; }

namespace kth::node::sv2 {

// The protocol state of one connection, kept apart from the socket so its
// rules can be tested without one. process() takes one complete frame and
// says what to send back and whether to close the connection.
struct template_provider_session {
    // The largest payload read from a client that has not negotiated BCH
    // large templates. The client's own messages are small (SubmitSolution,
    // the largest, carries a coinbase transaction of at most 64 KiB); the rest
    // of the room is for extension messages, which are read and discarded. A
    // longer frame closes the connection unread. Once 0x4C54 is granted, a
    // frame may take the whole U24 payload (max_payload()).
    static constexpr uint32_t max_payload_size = 1024 * 1024;
    static constexpr size_t max_templates = 8;

    // The SubmitSolution.CoinbaseTx (0x08) sequences one connection may have
    // open at once, one per template_id: the current templates and those of
    // the tip just replaced (CHIP 0x4C54, chunking rules).
    static constexpr size_t max_open_solutions = 4;

    // Whether a client that does not negotiate BCH large templates (0x4C54)
    // is served. This server sends transaction data, so by default it serves
    // Bitcoin Cash and refuses such a client (CHIP-2026-12, Serving Bitcoin
    // Cash rule 1). backward_compatible serves it within the core limits and
    // logs a warning (Backward Compatibility rules 1 to 3).
    enum class serving { bitcoin_cash, backward_compatible };

    // `network` sets the consensus bounds sent in TemplateLimits.
    explicit template_provider_session(
        domain::config::network network = domain::config::network::mainnet,
        serving mode = serving::bitcoin_cash)
        : network_(network), serving_(mode)
    {}

    // Include the header and the widest CompactSize counts as well as the
    // fixed coinbase fields and a full 100-byte scriptSig. Outputs are extra.
    static constexpr uint64_t coinbase_fixed_reserve = 248;

    // With BCH large templates, transaction data goes out in frames of at
    // most this payload, built one at a time as the socket drains. A BCH
    // transaction is at most 1,000,000 bytes, so each frame holds at least one.
    static constexpr size_t data_page_size = 1024 * 1024;

    struct result {
        data_chunk response;    // A complete frame to send, or empty.
        bool close = false;     // Close the connection after the response.
        bool constraints_changed = false;
        block_const_ptr solution;
    };

    [[nodiscard]]
    result process(message_header const& header, byte_span payload);

    // Publish a chain-produced selection, with NewTemplate before SetNewPrevHash.
    // The caller fetches it using this connection's byte and SigChecks reserves.
    [[nodiscard]]
    result set_template(blockchain::mining_template value);

    // Retire old work, but remember which issued ids belonged to an old tip.
    // The replaced tip's templates still take solutions until the next tip.
    // `height` is the tip's: work is kept only for a tip one block above the
    // one it was built on, where a block found on it would be a rival.
    void set_tip(hash_digest const& previous, size_t height);

    // Whether this client holds work for `tip` built for its current
    // constraints. Not so once the tip changed, even back to this one, or the
    // constraints did, until the next template is set.
    [[nodiscard]]
    bool has_work_for(hash_digest const& tip) const {
        return work_current_ && previous_ == tip;
    }

    // The largest frame payload this connection takes next: the whole U24
    // payload once BCH large templates (0x4C54) is granted, max_payload_size
    // before.
    [[nodiscard]] uint32_t max_payload() const;

    // The latest CoinbaseOutputConstraints from this client, if any. Templates
    // for this connection must leave this room in the coinbase.
    [[nodiscard]]
    std::optional<coinbase_output_constraints> const& constraints() const {
        return constraints_;
    }

    // A connection that negotiated BCH large templates (0x4C54) is pushed
    // each template's transactions after its NewTemplate and SetNewPrevHash,
    // and is answered RequestTransactionData in pages. That data is taken a
    // frame at a time with next_data_frame() while sending_data().
    [[nodiscard]] bool sending_data() const;

    // An answer the client asked for is still to be sent. The caller reads no
    // further message until it is; any push ahead of it is finished first.
    [[nodiscard]] bool answering() const;

    // The next frame of that data. Empty when the template went away before
    // its push finished.
    [[nodiscard]] data_chunk next_data_frame();

private:
    enum class state { awaiting_setup, ready, closed };

    result close();
    // RequestExtensions.Error requiring 0x4C54, then the connection closes.
    result refuse_without_large_templates(uint16_t request_id, std::vector<uint16_t> unsupported);

    struct entry {
        uint64_t id;
        blockchain::mining_template value;
        std::vector<hash_digest> merkle_path;
        // Its transactions do not fit RequestTransactionData.Success.
        bool too_large;
        bool refusal_logged;
    };

    // The coinbase pieces received for one template's solution, before its
    // SubmitSolution.
    struct solution_pieces {
        uint64_t template_id;
        data_chunk coinbase;
        size_t count;
    };

    [[nodiscard]] result add_coinbase_piece(byte_span payload);
    [[nodiscard]] result submit(byte_span payload);
    // The TemplateLimits of a template set on this connection.
    [[nodiscard]] data_chunk limits_frame(uint64_t id, blockchain::mining_template const& value) const;

    // A current template, for any request. A solution may also name one of
    // the replaced tip's.
    [[nodiscard]] entry* find_template(uint64_t id);
    [[nodiscard]] entry const* find_solvable(uint64_t id) const;
    [[nodiscard]] bool stale(uint64_t id) const;

    // One template's transactions on their way: a push, or the answer to a
    // request, which leaves the push base alone.
    struct transfer {
        uint64_t id;
        bool push;
        // A push's transaction ids in block order, the next base once sent.
        std::vector<hash_digest> txids;
        // A delta sends Kept, then only what the base lacks.
        bool delta = false;
        bool kept_sent = false;
        size_t next = 0;        // The template's next transaction.
        size_t base_next = 0;   // The base's next id, for a delta.
    };

    void push(uint64_t id, std::vector<hash_digest> txids);
    void abandon();
    void skip_kept();
    [[nodiscard]] data_chunk kept_frame() const;
    [[nodiscard]] data_chunk page_frame(std::vector<transaction_const_ptr> const& txs);

    domain::config::network network_;
    serving serving_;
    state state_ = state::awaiting_setup;
    std::optional<coinbase_output_constraints> constraints_;
    std::optional<hash_digest> previous_;
    size_t tip_height_ = 0;
    bool work_current_ = false;
    std::deque<entry> templates_;
    // The templates of the tip just replaced, at most max_templates.
    std::deque<entry> replaced_;
    uint64_t next_id_ = 1;
    uint64_t stale_through_ = 0;

    bool large_templates_ = false;
    std::optional<transfer> transfer_;
    // At most one answer waits: the listener reads nothing until it is sent.
    std::optional<uint64_t> requested_;
    // The last template whose push finished, which the next push names as its
    // base, and its transaction ids in block order. The client tracks it too.
    uint64_t base_id_ = 0;
    std::vector<hash_digest> base_txids_;

    // The 0x08 sequences still open, at most max_open_solutions.
    std::vector<solution_pieces> solving_;
    // The latest template_ids whose SubmitSolution arrived, newest last: a
    // piece for one of them closes the connection.
    std::deque<uint64_t> submitted_;
};

// The node's wait: a steady timer on the awaiting coroutine's executor. It
// ends early when the operation that awaits it is cancelled.
[[nodiscard]] ::asio::awaitable<void> steady_wait(std::chrono::steady_clock::duration duration);

// The clocks a Template Provider reads. The node's are the system clock and
// steady timers. A test passes its own, so that a certificate ends and a
// deadline passes when the test says, not when time has passed.
struct template_provider_clock {
    // The time certificates are checked and signed at, in U32 seconds
    // (sv2-spec 4.5.2).
    std::function<std::expected<uint32_t, noise_error>()> now = noise_clock;
    // Completes once `duration` has passed.
    std::function<::asio::awaitable<void>(std::chrono::steady_clock::duration)> wait = steady_wait;
};

struct jd_client;

// Accepts Template Distribution and Mining Protocol clients on
// sv2.bind:sv2.port. Like the JSON-RPC server it runs on the node's executor,
// with one coroutine per connection, and every socket is owned by one strand.
struct template_provider {
    // `work_changes` is this provider's subscription to the node's
    // mining::work_changes: each ring has every client's tip read again.
    // `credentials`, loaded and checked before the node starts, turn Noise on.
    // `handshakes` computes the key generation and the two ECDH of each Noise
    // handshake, off the strand that serves every connection: `executor`
    // when empty, as in the node. `network` is the one sv2.mining.address
    // must be a cashaddr of.
    template_provider(sv2_settings const& settings, ::asio::any_io_executor executor,
        blockchain::block_chain& chain, mining::doorbell& work_changes,
        std::optional<noise_credentials> credentials = std::nullopt,
        template_provider_clock clock = {}, ::asio::any_io_executor handshakes = {},
        domain::config::network network = domain::config::network::mainnet);

    // Bind the listener and serve connections until stop(). Intended to be
    // co_spawned. Returns on a bind error, or once every connection has ended
    // after stop().
    ::asio::awaitable<void> run();

    // A bounded stop message, including when run() has not started yet.
    // Socket cancellation itself is performed only by the owner strand.
    void stop();

    // One startup outcome: the actual bound port, or the listener's error.
    // May be awaited before run() starts. Cancellation wakes the waiter.
    [[nodiscard]] ::asio::awaitable<uint16_t> wait_until_listening();

    // How long a connection has to complete its setup and send its coinbase
    // constraints, the Noise handshake included. One that has not by then is
    // closed: it would hold one of the listener's connections without ever
    // taking work. Noise does not authenticate the client, so one that
    // completes the handshake and then stays silent is cut here too. The
    // provider's clock says when it has passed. A Mining connection sends no
    // constraints: its setup is complete with SetupConnection.Success, and
    // sv2.mining.open_channel_timeout_seconds then limits the wait for its
    // first channel.
    std::chrono::steady_clock::duration setup_timeout = std::chrono::seconds(30);

private:
    ::asio::awaitable<void> run_owned();
    // `closed` is the connection's: it closes it when its inputs end, which
    // ends its wait for work. `upstream` is the Job Declaration client while
    // sv2.jd is on.
    ::asio::awaitable<void> serve_connection(::asio::ip::tcp::socket& socket,
        mining::doorbell& closed, jd_client* upstream);
    // The responder's side of Noise NX: the client's 64-byte key, then this
    // provider's 234-byte answer. The keys, or why the handshake failed.
    ::asio::awaitable<std::expected<noise_keys, std::string>> noise_handshake(
        ::asio::ip::tcp::socket& socket);

    sv2_settings const settings_;
    domain::config::network const network_;
    blockchain::block_chain& chain_;
    // What sv2.mining.address pays, once run() has decoded it. Unset while the
    // Mining Protocol is off.
    std::optional<domain::chain::script> payout_;
    // Taken by each connection; keeps extranonce prefixes apart across them.
    uint64_t next_salt_ = 1;
    std::shared_ptr<uint64_t> pool_allocations_ = std::make_shared<uint64_t>(0);
    template_provider_clock const clock_;
    // A handshake's key generation and its two ECDH are posted here, and what
    // they make is posted back to owner_, which serves every connection.
    ::asio::any_io_executor handshakes_;
    ::asio::strand<::asio::any_io_executor> owner_;
    ::asio::experimental::concurrent_channel<void(std::error_code, int)> stop_requests_;
    ::asio::experimental::concurrent_channel<void(std::error_code, uint16_t)> listening_;
    // Wakes the connections, and the JD client, when the mining work changes.
    // Rung by run_owned() on each ring of work_changes_; owner_ serializes
    // every use, the JD client's strand included, which runs on it.
    mining::work_bell work_;
    mining::doorbell& work_changes_;
    // Only owner_ changes it: certificate_at() may sign the certificate again.
    // The handshakes on handshakes_ read its static key, which never changes.
    std::optional<noise_credentials> credentials_;
    bool certificate_refusal_logged_ = false;
};

} // namespace kth::node::sv2

#endif // KTH_NODE_SV2_TEMPLATE_PROVIDER_HPP
