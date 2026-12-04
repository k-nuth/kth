// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SV2_JD_CLIENT_HPP
#define KTH_NODE_SV2_JD_CLIENT_HPP

#include <kth/node/sv2/feature.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>

#include <boost/smart_ptr/atomic_shared_ptr.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>

#include <kth/infrastructure/utility/broadcaster.hpp>
#include <kth/node/mining/work_changes.hpp>
#include <kth/node/settings.hpp>
#include <kth/node/sv2/jd_connection.hpp>
#include <kth/node/sv2/jd_declaration.hpp>
#include <kth/node/sv2/jd_failover.hpp>
#include <kth/node/sv2/jd_session.hpp>
#include <kth/node/sv2/jd_settings.hpp>

namespace kth::blockchain { struct block_chain; }

namespace kth::node::sv2 {

// One published template for downstream miners. `generation` advances only
// when the coinbase they should mine changes. Readers load the pointer and
// never wait on an upstream socket.
struct jd_notice {
    uint64_t generation = 0;
    bool pool = false;
    hash_digest previous{};
    mining::declared_work pooled{};
    blockchain::mining_template solo{};
};

// Own each Mining/JDS pair together. Only the active pair publishes payouts;
// one higher-priority pair may recover without disturbing downstream work.
struct jd_client {
    // settings have passed validate_jd_settings and solo payout validation.
    // `work` rings on every change of the mining work, on the strand
    // `executor` is (the listener's), so this client's strand, which runs on
    // it, may watch it; each ring has every pair's declarations, and the
    // schedule, read the tip again.
    // Without a chain nothing is declared, and `work` may be absent too.
    // `handshakes` computes each upstream's Noise key generation and ECDH,
    // off `executor`: `executor` when empty.
    jd_client(sv2_settings const& settings, ::asio::any_io_executor executor,
        blockchain::block_chain* chain = nullptr, mining::work_bell* work = nullptr,
        ::asio::any_io_executor handshakes = {});

    ::asio::awaitable<void> run();
    void stop();

    // Completes once every hand-off posted to this client before the call has
    // run. The owner awaits it after joining the connections that post them,
    // so none can run on a destroyed client.
    [[nodiscard]] ::asio::awaitable<void> drain();

    // Both protocol setups and the extended channel, or a terminal error.
    // Local listener readiness never waits for this result.
    [[nodiscard]] ::asio::awaitable<void> wait_until_ready();

    // Empty until an allocation has been published, or until fallback republishes
    // the same template for the solo payout. Safe to call off this client's strand.
    [[nodiscard]] boost::shared_ptr<jd_notice const> notice() const;
    [[nodiscard]] boost::shared_ptr<jd_status const> status() const;

    using publication_channel = broadcaster<int>::channel_type;

    // One buffered wake-up per subscriber, including the current publication.
    // Read notice() for the latest work; a slow miner never holds up the JDS.
    [[nodiscard]] std::shared_ptr<publication_channel> subscribe_publications();
    // Cancel a pending receive before unsubscribing, just as for chain events.
    void unsubscribe_publications(std::shared_ptr<publication_channel> const& channel);

    // Queue a share for the pool and, in full-template mode, for the JDS.
    // Returns without waiting for either socket. The block is organized by the caller.
    void observe_share(mining::pool_proof proof);

    // One downstream connection's summed channel hash rate, keyed by its
    // connection salt; zero forgets the connection. The upstream channel
    // reports the sum over every connection. Returns without waiting for the pool.
    void observe_hash_rate(uint64_t connection, double rate);

private:
    struct attempt;
    ::asio::awaitable<void> run_owned();
    ::asio::awaitable<void> run_attempt(std::shared_ptr<attempt> value);
    ::asio::awaitable<void> serve(attempt& value, jd_connection& connection,
        jd_session& session, jd_peer peer);
    ::asio::awaitable<void> declare_templates(attempt& value);
    // The only sender of this pair's UpdateChannel. Ends once the pair stops.
    ::asio::awaitable<void> report_hash_rate(attempt& value);
    // hash_rates_ added up, as the F32 the pool is sent.
    [[nodiscard]] float hash_rate_total() const;
    void start_attempt(size_t index, bool probe);
    void fail(attempt& value, jd_failure kind, std::string reason);
    void update_status();
    void mark_ready(attempt& value);
    bool recover_at_boundary();
    bool dispatch(attempt& value, jd_declaration::result result);
    bool share_response(attempt& value, message_header const& header, byte_span payload);
    // Always false: the attempt ends, and the entry starts again at the new
    // address now or, before the pair was healthy, after its retry hold.
    bool follow_reconnect(attempt& value, jd_peer peer, byte_span payload);
    // The pool left RequestExtensions unanswered. The entry starts again at
    // once with a pair that does not ask (extension 0x0001, section 4).
    void restart_without_extensions(attempt& value);
    void publish_pool(attempt& value);
    void publish_solo(attempt const& value);
    void note_share(attempt& value, mining::pool_proof const& proof);
    void forward_share(attempt& value, mining::pool_proof const& proof);
    void remember_submitted(attempt& value, uint32_t sequence, uint32_t generation,
        hash_digest const& previous, std::chrono::steady_clock::time_point sent, bool block);
    // False when the JDS queue refuses the frame and this attempt is stopping.
    [[nodiscard]] bool push_block(attempt& value, mining::pool_proof const& proof);
    [[nodiscard]] bool flush_pending_solutions(attempt& value);
    void flush_cached(attempt& value);
    // Drop shares and unpushed block proofs from a declaration being replaced.
    void retire_cached(attempt& value);

    ::asio::strand<::asio::any_io_executor> owner_;
    // Given to each pair's connections for their Noise key generation and
    // ECDH. Empty, they compute them on owner_.
    ::asio::any_io_executor const handshakes_;
    sv2_settings const settings_;
    std::vector<sv2_settings::jd_upstream> const upstreams_;
    jd_failover policy_;
    // Addresses named by a followed Reconnect, per entry and connection. An
    // entry's are dropped when it fails, so its retry uses the configured ones.
    struct redirect {
        std::optional<jd_endpoint> mining;
        std::optional<jd_endpoint> declaration;
    };
    std::vector<redirect> redirects_;
    // Entries whose last pair got no RequestExtensions answer. Their next pair
    // opens its channel without asking; starting it clears the mark.
    std::vector<bool> unanswered_;
    std::shared_ptr<attempt> active_;
    std::shared_ptr<attempt> probe_;
    blockchain::block_chain* const chain_;
    mining::work_bell* const work_;
    std::chrono::seconds const response_timeout_;
    // Each downstream connection's summed channel hash rate, by connection salt.
    // Only the active pair reports their total; a probe's channel carries zero.
    std::map<uint64_t, double> hash_rates_;
    // Closed on owner_ once the schedule ends: it ends the wait for work_ to
    // ring.
    mining::doorbell work_watch_ends_{1};
    ::asio::experimental::concurrent_channel<void(std::error_code, int)> ready_;
    ::asio::experimental::concurrent_channel<void(std::error_code, int)> wake_;
    boost::atomic_shared_ptr<jd_notice> notice_;
    boost::atomic_shared_ptr<jd_status> status_;
    broadcaster<int> publications_;
    std::atomic_bool stopped_{false};
    bool published_ = false;
};

} // namespace kth::node::sv2

#endif // KTH_NODE_SV2_JD_CLIENT_HPP
