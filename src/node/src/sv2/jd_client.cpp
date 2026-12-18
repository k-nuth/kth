// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sv2/jd_client.hpp>

#include <algorithm>
#include <string_view>
#include <chrono>
#include <cstdint>
#include <exception>
#include <limits>
#include <stdexcept>
#include <stop_token>
#include <utility>

#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include <boost/smart_ptr/make_shared.hpp>

#include <spdlog/spdlog.h>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/infrastructure/utility/assert.hpp>
#include <kth/node/detail/scope_action.hpp>
#include <kth/node/sv2/framing.hpp>
#include <kth/node/sv2/jd_messages.hpp>
#include <kth/node/sv2/mining_messages.hpp>
#include <kth/node/sv2/noise.hpp>

namespace kth::node::sv2 {

namespace {

jd_endpoint endpoint(std::string const& address) {
    auto value = parse_jd_endpoint(address);
    if ( ! value) throw std::invalid_argument("Invalid Job Declaration endpoint");
    return *value;
}

hash_digest authority(std::string const& text) {
    auto value = noise_parse_authority_key(text);
    if ( ! value) throw std::invalid_argument("Invalid Job Declaration authority key");
    return *value;
}

template <typename Message>
data_chunk frame(Message const& message) {
    auto const payload = to_data_chunk(message);
    auto bytes = to_data_chunk(message_header{framed_extension_type<Message>(),
        Message::message_type, static_cast<uint32_t>(payload.size())});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

template <typename Message>
std::optional<Message> parse(byte_span payload) {
    byte_reader source(payload);
    auto message = Message::from_data(source);
    if ( ! message || ! source.is_exhausted()) return std::nullopt;
    return std::move(*message);
}

// jd_session.cpp keeps the same helper in an anonymous namespace, so this
// translation unit cannot call it. The reader takes printable ASCII only
// (STR0_255), so upstream text is already one line; keep it short.
std::string printable_error_code(std::string const& code) {
    return code.substr(0, 64);
}

// Shares found before the pool names the custom job. Past this, drop rather
// than let a slow Success pin every downstream proof.
constexpr size_t max_cached_shares = 32;

// Shares are forwarded continuously, not only in the cached burst, so the
// record has to outlast a pool whose replies lag. Otherwise a refusal of
// current work would age out and escape sv2-spec 6.2. The engine's share
// history bound is reused. A reply for an older sequence is ignored, the same
// as a sequence this client never sent.
constexpr size_t max_tracked_shares = mining::max_remembered_shares;

// One declaration is accepted or replaced before a run of blocks. Two covers
// a pair found on the same coinbase before DeclareMiningJob.Success.
constexpr size_t max_pending_solutions = 2;

// sv2-spec 5.3.7 lets a proxy debounce UpdateChannel to once a second. A burst
// of downstream opens, updates and closes reaches the pool as one latest sum.
constexpr auto hash_rate_hold = std::chrono::seconds(1);

// How long to leave a pool whose node is on another tip before asking it for
// payout outputs again. A node is behind a new block for less than the first
// wait. Each further wait on the same tip is twice the one before, up to the
// longest: every request takes a token, and a pool keeps a token for minutes
// and closes a connection that holds too many. At the longest wait a pool
// that stays behind sees two requests a minute.
constexpr auto payout_retry_delay = std::chrono::seconds(1);
constexpr auto payout_retry_longest = std::chrono::seconds(30);

// The least time between two declarations of one tip that follow the pool's
// payouts. A pool whose payouts follow a share chain moves them every few
// seconds, and every declaration takes a token the pool keeps for minutes.
constexpr auto payout_refresh_spacing = std::chrono::seconds(4);

// Shares in a row a pool may answer as stale on the job it accepted. The
// pool drops a job once enough newer ones follow it, so one such answer is
// the race with its job stream and the job is declared again. A pool that
// answers every share that way is not counting them.
constexpr uint32_t max_stale_share_run = 8;
constexpr std::string_view error_stale_share = "stale-share";

} // namespace

jd_client::jd_client(sv2_settings const& settings, ::asio::any_io_executor executor,
    blockchain::block_chain* chain, mining::work_bell* work,
    ::asio::any_io_executor handshakes)
    : owner_(::asio::make_strand(executor))
    // One deadline covers connecting, the Noise handshake and each response,
    // as the listener's setup timeout covers its handshake.
    , mining_(owner_, endpoint(settings.jd.mining_address).host,
        endpoint(settings.jd.mining_address).port,
        authority(settings.jd.mining_authority_public_key),
        std::chrono::seconds(settings.jd.response_timeout_seconds), handshakes)
    , jds_host_(endpoint(settings.jd.jds_address).host)
    , jds_port_(endpoint(settings.jd.jds_address).port)
    , jds_authority_(authority(settings.jd.jds_authority_public_key))
    , jds_timeout_(std::chrono::seconds(settings.jd.response_timeout_seconds))
    , jds_handshakes_(handshakes)
    , declaration_(owner_, jds_host_, jds_port_, jds_authority_, jds_timeout_,
        jds_handshakes_)
    , jds_replacement_()
    , declaration_io_(&declaration_)
    , mining_session_(jd_peer::mining, endpoint(settings.jd.mining_address).host,
        endpoint(settings.jd.mining_address).port, settings.jd.user_identity,
        settings.jd.mode == "full-template")
    , declaration_session_(jd_peer::declaration, jds_host_, jds_port_,
        settings.jd.user_identity, settings.jd.mode == "full-template")
    , jobs_(settings.jd.user_identity, settings.jd.mode == "full-template")
    , chain_(chain)
    , work_(work)
    , response_timeout_(settings.jd.response_timeout_seconds)
    , declaration_wake_(owner_)
    , hash_rate_wake_(owner_)
    , ready_(owner_, 1)
    , publications_(owner_, 1)
{
    if (settings.jd.verify_address.empty()) return;
    auto const verify = endpoint(settings.jd.verify_address);
    verify_ = std::make_unique<jd_connection>(owner_, verify.host, verify.port,
        authority(settings.jd.verify_authority_public_key),
        std::chrono::seconds(settings.jd.response_timeout_seconds), handshakes);
    verify_session_ = std::make_unique<jd_session>(jd_peer::verify, verify.host,
        verify.port, settings.jd.user_identity, false);
    jobs_.use_verification(true);
}

bool jd_client::upstreams_ready() const {
    return mining_session_.ready() && declaration_session_.ready()
        && ( ! verify_session_ || verify_session_->ready());
}

::asio::awaitable<void> jd_client::serve(jd_connection& connection,
    jd_session& session, char const* name, jds_replacement* replacement) {
    using namespace ::asio::experimental::awaitable_operators;

    ::asio::steady_timer deadline(owner_);
    deadline.expires_at(std::chrono::steady_clock::time_point::max());
    bool done = false;
    bool timed_out = false;
    bool replace_jds = false;
    std::string failure;
    auto connected = [&] {
        if (stopped_) return false;
        deadline.expires_after(response_timeout_);
        return connection.send(session.start());
    };
    auto received = [&](data_chunk bytes) {
        if (stopped_) return false;
        byte_reader source(bytes);
        auto const header = message_header::from_data(source);
        if ( ! header) return false;
        auto const payload = source.read_bytes(source.remaining_size());
        if ( ! payload) return false;
        auto const peer = &session == &mining_session_ ? jd_peer::mining
            : &session == &declaration_session_ ? jd_peer::declaration : jd_peer::verify;
        // Before any routing: payout and large template frames below go to
        // the declaration without the session (CHIP-2026-12 handshake rule 5).
        if (session.ungranted(header->extension())) {
            failure = "upstream sent a frame of an extension it did not grant";
            return false;
        }
        // Share replies name one submission. Success leaves the job in place.
        // An error falls back only for a share on the accepted declaration
        // (sv2-spec 6.2); a stale or unknown sequence must not end JD mining.
        if (session.ready() && peer == jd_peer::mining && header->channel_msg()
            && header->extension() == 0
            && (header->msg_type == submit_shares_success::message_type
                || header->msg_type == submit_shares_error::message_type)) {
            // feed() delivers exactly the U24 payload_size bytes, and that U24
            // is the msg_length just parsed. A short share body fails in share_reply.
            if (auto reason = share_reply(*header, *payload)) {
                failure = std::move(*reason);
                return false;
            }
            return true;
        }
        bool const payout = header->extension() == requested_payout_outputs_extension
            && peer != jd_peer::mining;
        bool const large = header->extension() == large_templates_extension
            && peer == jd_peer::declaration;
        if (session.ready() && ((header->extension() == 0
                && (peer == jd_peer::declaration
                    || header->msg_type == set_custom_mining_job_success::message_type
                    || header->msg_type == set_custom_mining_job_error::message_type))
            || payout || large)) {
            return dispatch(jobs_.process(peer, *header, *payload));
        }
        auto const previous_prefix = mining_session_.channel()
            ? mining_session_.channel()->extranonce_prefix : data_chunk{};
        bool const opening = ! session.ready();
        auto result = session.process(*header, *payload);
        if (peer == jd_peer::declaration && session.ready()) {
            jobs_.use_payout_outputs(session.payout_outputs());
            jobs_.use_large_templates(session.large_templates());
        }
        if (peer == jd_peer::mining && session.ready()) {
            jobs_.use_mining_large_templates(session.large_templates());
        }
        if (peer == jd_peer::verify && session.ready()) {
            jobs_.use_verify_large_templates(session.large_templates());
        }
        // Once the upstream granted BCH large templates, its frames may take
        // the whole U24 payload.
        if (session.large_templates()) connection.allow_large_frames();
        if (result.close) {
            failure = result.error;
            // Never a second SetupConnection on the refused socket: the
            // caller opens a new one.
            if (replacement && peer == jd_peer::declaration && session.full_template_required()) {
                replace_jds = true;
                *replacement = jds_replacement::full_template;
            }
            return false;
        }
        // The channel request carried the sum noted before it was built. One
        // that changed while the request was outstanding is reported now.
        if (opening && session.ready() && peer == jd_peer::mining) wake_hash_rate();
        if (session.ready() && peer == jd_peer::mining && (jobs_.pending() || jobs_.work())
            && previous_prefix != mining_session_.channel()->extranonce_prefix) {
            failure = "pool changed the extranonce prefix of declared work";
            return false;
        }
        if (session.ready() && peer == jd_peer::mining) jobs_.note_target(mining_session_.channel()->target);
        if ( ! result.response.empty()) {
            // The next request gets a fresh deadline. Extensions and partial
            // input cannot extend the wait for the response already owed.
            deadline.expires_after(response_timeout_);
            if ( ! connection.send(std::move(result.response))) return false;
        }
        if (session.ready()) {
            deadline.cancel();
            if ( ! published_ && upstreams_ready()) {
                published_ = true;
                (void)ready_.try_send(std::error_code{}, 1);
                spdlog::info(verify_ ? "[sv2 jd] Pool, JDS and verify node ready; starting local declarations"
                    : "[sv2 jd] Both upstreams ready; starting local declarations");
                wake_declarations();
            }
        }
        return true;
    };
    auto exchange = [&]() -> ::asio::awaitable<void> {
        detail::scope_action finish([&] {
            done = true;
            deadline.cancel();
        }, true);
        try {
            auto reason = co_await connection.run(connected, received);
            if (failure.empty()) failure = std::move(reason);
        } catch (std::exception const& e) {
            failure = e.what();
        }
        // This close is the negotiation timeout, not a failed attempt. stop()
        // would shut the pool before the replacement connection exists.
        if (replace_jds) co_return;
        // Stopping either side consumes this attempt. There is no other
        // reconnect and no alternate pool, and no upstream can stall solo work.
        stop();
    };
    auto response_deadline = [&]() -> ::asio::awaitable<void> {
        while ( ! done && ! session.ready()) {
            auto [error] = co_await deadline.async_wait(::asio::as_tuple(::asio::use_awaitable));
            if (done || session.ready()) co_return;
            if (error == ::asio::error::operation_aborted) continue;
            // Full-template needs 0x4C54, so silence is not answered with a
            // connection without it (CHIP-2026-12 Serving Bitcoin Cash rule 4).
            if (&session == &declaration_session_ && session.awaiting_extensions()
                && session.requires_large_templates()) {
                failure = "no RequestExtensions answer; full-template declarations require BCH large templates (0x4C54)";
                connection.stop();
                co_return;
            }
            // Unanswered RequestExtensions must not be followed by a Job
            // Declaration frame on this socket. Close only it. A null pointer
            // is the replacement connection, which never negotiates, or the
            // pool: both stay on the terminal path below.
            if (replacement && &session == &declaration_session_
                && session.awaiting_extensions()) {
                replace_jds = true;
                *replacement = jds_replacement::without_extensions;
                connection.stop();
                co_return;
            }
            // The pool's Mining endpoint dropped RequestExtensions. Mine on it
            // without 0x4C54 rather than falling back to solo.
            if (&session == &mining_session_ && session.awaiting_extensions()) {
                auto request = session.open_channel_without_extensions();
                spdlog::info("[sv2 jd] Pool: no RequestExtensions answer; opening the channel without 0x4C54");
                deadline.expires_after(response_timeout_);
                if (request && connection.send(std::move(*request))) continue;
            }
            timed_out = true;
            connection.stop();
            co_return;
        }
    };
    co_await (exchange() && response_deadline());
    if (replace_jds) co_return;
    if ( ! published_) {
        published_ = true;
        (void)ready_.try_send(std::make_error_code(std::errc::connection_aborted), 0);
    }
    spdlog::warn("[sv2 jd] {}: {}; continuing solo mining", name,
        timed_out ? "setup response deadline expired" : failure);
}

::asio::awaitable<void> jd_client::serve_declaration() {
    // The first connection negotiates. Silence, or a refusal of coinbase-only,
    // returns here with the pool still up and that run() already joined, so
    // the JDS has seen the close.
    auto replacement = jds_replacement::none;
    co_await serve(declaration_, declaration_session_, "JDS", &replacement);
    if (replacement == jds_replacement::none || stopped_) co_return;
    // serve() names a replacement only after awaiting_extensions(), or after
    // the setup refusal closed the session, then returns without another
    // session message. The restart holds.
    if (replacement == jds_replacement::without_extensions) {
        KTH_CONTRACT(declaration_session_.restart_without_extensions());
    } else {
        KTH_CONTRACT(declaration_session_.restart_full_template());
        jobs_.use_full_template();
    }
    // Same endpoint as the connection that just closed. run() is one-shot, so
    // this is a new object rather than a second run of declaration_.
    jds_replacement_ = std::make_unique<jd_connection>(owner_, jds_host_, jds_port_,
        jds_authority_, jds_timeout_, jds_handshakes_);
    declaration_io_.store(jds_replacement_.get());
    // A pool stop() in this gap already ran, or runs after the store and closes
    // the new socket. Either way the handshake must not proceed.
    if (stopped_) {
        jds_replacement_->stop();
        co_return;
    }
    if (replacement == jds_replacement::without_extensions) {
        spdlog::info("[sv2 jd] No RequestExtensions answer within sv2.jd.response_timeout_seconds; replacing the JDS connection");
    } else {
        spdlog::info("[sv2 jd] The JDS requires full-template declarations; opening a new JDS connection with DECLARE_TX_DATA");
    }
    co_await serve(*jds_replacement_, declaration_session_, "JDS");
}

::asio::awaitable<void> jd_client::serve_verify() {
    if ( ! verify_) co_return;
    co_await serve(*verify_, *verify_session_, "verify node");
}

bool jd_client::send_declaration(data_chunk frame) {
    return declaration_io_.load()->send(std::move(frame));
}

::asio::awaitable<void> jd_client::run_owned() {
    using namespace ::asio::experimental::awaitable_operators;

    // Each ring of the mining work has the declarations read the tip again.
    // The watch is taken before that wake, so a change after the read it
    // leads to finds it.
    auto receive_work = [&]() -> ::asio::awaitable<void> {
        using namespace ::asio::experimental;
        if ( ! work_) co_return;
        auto const executor = co_await ::asio::this_coro::executor;
        // In this order: a stop ends the wait even when the work changed too.
        channel_select_options options;
        options.biased = true;
        while ( ! stopped_) {
            auto const watched = work_->watch();
            wake_declarations();
            auto completion = co_await make_select(
                receive(work_watch_ends_),
                receive(*watched)
            ).async_wait(executor, options, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            auto const& [ec, selected] = completion;
            if (selected.index == 0) co_return;
        }
    };
    auto declarations = [&]() -> ::asio::awaitable<void> {
        // End the wait for work before the join observes this child finishing.
        detail::scope_action finish([this] { work_watch_ends_.close(); }, true);
        co_await declare_templates();
    };
    co_await (serve(mining_, mining_session_, "pool")
        && serve_declaration() && serve_verify()
        && declarations() && receive_work() && report_hash_rate());
}

void jd_client::wake_declarations() {
    declaration_changed_ = true;
    declaration_wake_.cancel();
}

void jd_client::request_refresh() {
    auto const now = std::chrono::steady_clock::now();
    auto const earliest = last_declared_ + payout_refresh_spacing;
    // Several notices inside one spacing are one refresh.
    if ( ! refresh_at_) refresh_at_ = std::max(now, earliest);
    wake_declarations();
}

::asio::awaitable<void> jd_client::report_hash_rate() {
    // The only sender of UpdateChannel. After one is sent, later changes wait
    // out the hold and go together; otherwise the loop sleeps until a change.
    while ( ! stopped_) {
        auto const update = mining_session_.hash_rate_update();
        if (update && ! mining_.send(frame(*update))) {
            spdlog::warn("[sv2 jd] Pool output queue refused a hash rate update; continuing solo mining");
            stop();
            co_return;
        }
        hash_rate_held_ = update.has_value();
        hash_rate_wake_.expires_at(update
            ? std::chrono::steady_clock::now() + hash_rate_hold
            : std::chrono::steady_clock::time_point::max());
        (void)co_await hash_rate_wake_.async_wait(::asio::as_tuple(::asio::use_awaitable));
    }
}

void jd_client::wake_hash_rate() {
    // During the hold the loop reads the latest sum when the timer expires.
    if ( ! hash_rate_held_) hash_rate_wake_.cancel();
}

bool jd_client::dispatch(jd_declaration::result result) {
    if ( ! result.error.empty()) {
        spdlog::warn("[sv2 jd] {}; continuing solo mining", result.error);
        stop();
        return false;
    }
    if (result.outdated) {
        // While the pool's node is on another tip its notices say nothing
        // about that tip, and the wait already set decides when to ask.
        // Otherwise the installed job stays in use until the next one is
        // accepted.
        if ( ! payout_retry_) request_refresh();
        return true;
    }
    if (result.deferred) {
        // Both upstreams stay. Until the pool answers for this tip the
        // downstream work pays the solo address, as before the first
        // declaration.
        if ( ! payout_waiting_) {
            payout_waiting_ = true;
            spdlog::info("[sv2 jd] Pool has no payout outputs for this node's tip yet; asking again");
        }
        job_deadline_.reset();
        payout_retry_ = std::chrono::steady_clock::now() + payout_wait_;
        payout_wait_ = std::min(payout_wait_ * 2, std::chrono::seconds(payout_retry_longest));
        retire_cached();
        publish_solo();
        wake_declarations();
        return true;
    }
    if (result.progress) {
        if (jobs_.pending()) job_deadline_ = std::chrono::steady_clock::now() + response_timeout_;
        else job_deadline_.reset();
        wake_declarations();
    }
    if (( ! result.declaration.empty() && ! send_declaration(std::move(result.declaration)))
        || ( ! result.mining.empty() && ! mining_.send(std::move(result.mining)))
        || ( ! result.verify.empty() && ( ! verify_ || ! verify_->send(std::move(result.verify))))) {
        spdlog::warn("[sv2 jd] Upstream output queue refused declaration; continuing solo mining");
        stop();
        return false;
    }
    // Publish after the frame is queued. A full queue must not show downstream
    // miners a coinbase the pool never received.
    if (jobs_.work()) publish_pool();
    if (result.accepted) {
        payout_waiting_ = false;
        payout_wait_ = payout_retry_delay;
        stale_share_run_ = 0;
        spdlog::info("[sv2 jd] Pool accepted local template as job {}",
            jobs_.work()->upstream_job_id);
        flush_cached();
    }
    // installing is the first state where PushSolution is defined. Full-template
    // enters it at DeclareMiningJob.Success, before SetCustomMiningJob.Success.
    if (jobs_.can_push_solution() && ! flush_pending_solutions()) return false;
    return true;
}

::asio::awaitable<void> jd_client::declare_templates() {
    // This loop has no downstream await and only one outstanding declaration.
    // A slow JDS cannot pin a queue of old templates or delay solo jobs. After
    // the response, fetch only the latest connected tip's own selection.
    std::optional<hash_digest> previous;
    while ( ! stopped_) {
        declaration_changed_ = false;
        if (job_deadline_ && std::chrono::steady_clock::now() >= *job_deadline_) {
            spdlog::warn("[sv2 jd] Declaration response deadline expired; continuing solo mining");
            stop();
            co_return;
        }
        if (chain_ && upstreams_ready() && jobs_.pending()) {
            auto const view = chain_->chain_view();
            if (view && jobs_.has_template()
                && view->tip_hash != jobs_.template_value().previous_block_hash) {
                jobs_.supersede();
                job_deadline_.reset();
                // That coinbase will not be accepted. Shares mined on it must
                // not stay cached for the declaration that replaces it.
                retire_cached();
            }
        }
        if (chain_ && upstreams_ready() && ! jobs_.pending()) {
            auto const view = chain_->chain_view();
            // The pool had no payout outputs for this tip a moment ago. The
            // tip is the same, so nothing else would declare it again.
            auto const retrying = payout_retry_
                && std::chrono::steady_clock::now() >= *payout_retry_;
            // The pool's payouts moved under the job installed for this tip.
            auto const refreshing = refresh_at_
                && std::chrono::steady_clock::now() >= *refresh_at_;
            if (view && (previous != view->tip_hash || retrying || refreshing)
                && mining_session_.channel()) {
                payout_retry_.reset();
                refresh_at_.reset();
                // Another tip is another race: the pool's node is behind it
                // for a moment at most, unless it is behind for good.
                if (previous != view->tip_hash) payout_wait_ = payout_retry_delay;
                // Allocation outputs fit B0_64K. Reserve their maximum size
                // before selecting transactions; the builder checks the exact
                // completed coinbase against the returned block limit.
                auto value = co_await chain_->fetch_mining_template(blockchain::coinbase_reserve{248 + uint64_t{0xffff}, 0});
                if (stopped_) co_return;
                auto const latest = chain_->chain_view();
                // The tip can move while the template is built. Do not declare
                // a parent the chain has already left, and do not start a
                // second declaration over one that completed during the fetch.
                if (value && latest && latest->tip_hash == value->previous_block_hash
                    && ! jobs_.pending() && mining_session_.channel()) {
                    previous = value->previous_block_hash;
                    // start() drops the previous declared coinbase before its
                    // token exists. A cached share from that coinbase must not
                    // be flushed under the next job id.
                    retire_cached();
                    last_declared_ = std::chrono::steady_clock::now();
                    if ( ! dispatch(jobs_.start(std::move(*value), *mining_session_.channel()))) co_return;
                } else if ((retrying || refreshing) && ! jobs_.pending()) {
                    // No template to declare this time. Keep the wait, or the
                    // same tip is never declared.
                    payout_retry_ = std::chrono::steady_clock::now() + payout_wait_;
                }
            }
        }
        // A tip or reply can arrive while the template fetch is suspended.
        // Remember that wake even when there was no timer wait to cancel.
        if (declaration_changed_) continue;
        auto wake = job_deadline_.value_or(std::chrono::steady_clock::time_point::max());
        if (payout_retry_) wake = std::min(wake, *payout_retry_);
        if (refresh_at_) wake = std::min(wake, *refresh_at_);
        declaration_wake_.expires_at(wake);
        (void)co_await declaration_wake_.async_wait(::asio::as_tuple(::asio::use_awaitable));
    }
}

::asio::awaitable<void> jd_client::run() {
    detail::scope_action finish([this] {
        ready_.cancel();
        ready_.close();
    }, true);
    co_await ::asio::co_spawn(owner_, run_owned(), ::asio::use_awaitable);
}

::asio::awaitable<void> jd_client::drain() {
    // The strand runs handlers in the order they were posted, so this empty
    // one runs after every observe_share and observe_hash_rate before it.
    co_await ::asio::co_spawn(owner_, []() -> ::asio::awaitable<void> { co_return; },
        ::asio::use_awaitable);
}

void jd_client::stop() {
    bool const first = ! stopped_.exchange(true);
    if (first) {
        // Declaration state is only touched on this strand. A stop from the
        // listener posts the payout switch; one from this strand does it now,
        // before run() can return and destroy the client. The same posting
        // drops a block held for DeclareMiningJob.Success, so fallback cannot
        // push it afterwards.
        if (owner_.running_in_this_thread()) {
            pending_solutions_.clear();
            wake_declarations();
            hash_rate_wake_.cancel();
            work_watch_ends_.close();
            if (pool_live_) publish_solo();
        } else {
            ::asio::post(owner_, [this] {
                pending_solutions_.clear();
                wake_declarations();
                hash_rate_wake_.cancel();
                work_watch_ends_.close();
                if (pool_live_) publish_solo();
            });
        }
    }
    mining_.stop();
    // declaration_io_ is declaration_ until the replacement is published.
    // A pool stop() after that publish has to close the new socket too.
    auto* const declaration = declaration_io_.load();
    declaration->stop();
    if (declaration != &declaration_) declaration_.stop();
    if (verify_) verify_->stop();
    (void)ready_.try_send(std::make_error_code(std::errc::operation_canceled), 0);
    ready_.cancel();
    ready_.close();
}

boost::shared_ptr<jd_notice const> jd_client::notice() const {
    return notice_.load();
}

std::shared_ptr<jd_client::publication_channel> jd_client::subscribe_publications() {
    auto channel = publications_.subscribe();
    // Registration and this wake-up cover a publication before the first wait.
    (void)channel->try_send(std::error_code{}, 1);
    return channel;
}

void jd_client::unsubscribe_publications(std::shared_ptr<publication_channel> const& channel) {
    publications_.unsubscribe(channel);
}

void jd_client::observe_share(mining::pool_proof proof) {
    ::asio::post(owner_, [this, proof = std::move(proof)] {
        if (stopped_) return;
        note_share(proof);
    });
}

void jd_client::observe_hash_rate(uint64_t connection, double rate) {
    ::asio::post(owner_, [this, connection, rate] {
        if (stopped_) return;
        if (rate == 0) hash_rates_.erase(connection);
        else hash_rates_[connection] = rate;
        double total = 0;
        for (auto const& entry : hash_rates_) total += entry.second;
        // The wire field is F32. A pool refuses infinity as an invalid rate, so
        // a sum past its range is sent as the largest finite value.
        mining_session_.note_hash_rate(static_cast<float>(
            std::min(total, double{std::numeric_limits<float>::max()})));
        wake_hash_rate();
    });
}

void jd_client::publish_pool() {
    if (stopped_) return;
    auto const& work = jobs_.work();
    if ( ! work) return;
    auto const current = notice_.load();
    if (current && current->pool && current->pooled.generation == work->generation
        && current->pooled.coinbase_tx_prefix == work->coinbase_tx_prefix
        && current->pooled.coinbase_tx_suffix == work->coinbase_tx_suffix
        && current->pooled.tmpl.previous_block_hash == work->tmpl.previous_block_hash
        && current->pooled.upstream_extranonce_prefix == work->upstream_extranonce_prefix
        && current->pooled.upstream_extranonce_size == work->upstream_extranonce_size) {
        return;
    }
    auto next = boost::make_shared<jd_notice>();
    next->pool = true;
    next->previous = work->tmpl.previous_block_hash;
    next->pooled = *work;
    next->generation = (current ? current->generation : 0) + 1;
    notice_.store(next);
    pool_live_ = true;
    // A full slot already asks the consumer to load the latest notice.
    publications_.publish(1);
}

void jd_client::publish_solo() {
    if ( ! pool_live_) return;
    pool_live_ = false;
    if ( ! jobs_.has_template()) return;
    auto const current = notice_.load();
    auto next = boost::make_shared<jd_notice>();
    next->pool = false;
    next->solo = jobs_.template_value();
    next->previous = next->solo.previous_block_hash;
    next->generation = (current ? current->generation : 0) + 1;
    notice_.store(next);
    publications_.publish(1);
    spdlog::info("[sv2 jd] Downstream work pays the solo address again");
}

void jd_client::note_share(mining::pool_proof const& proof) {
    auto const& work = jobs_.work();
    // A share mined on another declaration's coinbase must not be cached,
    // submitted or pushed against the work installed now. generation is the
    // declared coinbase, not the downstream job id.
    bool const current = work && proof.generation == work->generation;
    // Spec 6.4.9: PushSolution is defined once the JDS has accepted the
    // declaration (DeclareMiningJob.Success), which is full-template only.
    // A block found earlier is held until that reply. Coinbase-only still
    // connects the block locally and never pushes. The full extranonce is
    // the pool prefix plus the nested miner bytes. BCH has no witness bytes.
    if (proof.block && proof.full_extranonce.size() <= 32 && current) {
        if (jobs_.can_push_solution()) {
            if ( ! push_block(proof)) return;
        } else if (jobs_.full_template() && pending_solutions_.size() < max_pending_solutions) {
            // Only this coinbase can become the job the JDS accepts.
            pending_solutions_.push_back(proof);
        }
    }
    // A replacement leaves the tip's recent jobs valid, so a block can still
    // come from a coinbase the JDS no longer holds. The caller submits it.
    if (proof.block && ! current && jobs_.full_template()) {
        spdlog::info("[sv2 jd] Block from replaced declaration {} is submitted locally, not to the JDS",
            proof.generation);
    }
    // The downstream channel refused this share for its harder target. Only
    // its block goes upstream.
    if (proof.block_only) return;
    if ( ! current || to_uint256(proof.header_hash) > to_uint256(work->upstream_target)) return;
    if ( ! work->upstream_accepted) {
        if (cached_.size() < max_cached_shares) cached_.push_back(proof);
        return;
    }
    forward_share(proof);
}

void jd_client::forward_share(mining::pool_proof const& proof) {
    auto const& work = jobs_.work();
    if ( ! work || ! work->upstream_accepted || proof.generation != work->generation
        || proof.upstream_extranonce.size() != work->upstream_extranonce_size) {
        return;
    }
    submit_shares_extended message;
    message.channel_id = work->upstream_channel_id;
    message.sequence_number = share_sequence_++;
    message.job_id = work->upstream_job_id;
    message.nonce = proof.nonce;
    message.ntime = proof.ntime;
    message.version = proof.version;
    message.extranonce = proof.upstream_extranonce;
    if ( ! mining_.send(frame(message))) {
        spdlog::warn("[sv2 jd] Pool output queue refused a share; continuing solo mining");
        stop();
        return;
    }
    remember_submitted(message.sequence_number, proof.generation, proof.block);
}

void jd_client::remember_submitted(uint32_t sequence, uint32_t generation, bool block) {
    if (submitted_.size() >= max_tracked_shares) submitted_.pop_front();
    submitted_.push_back(submitted_share{sequence, generation, block});
}

std::optional<std::string> jd_client::share_reply(message_header const& header,
    byte_span payload) {
    auto const upstream = mining_session_.channel()
        ? std::optional<uint32_t>{mining_session_.channel()->channel_id} : std::nullopt;
    if (header.msg_type == submit_shares_success::message_type) {
        auto const message = parse<submit_shares_success>(payload);
        if ( ! message) return "malformed share success";
        if ( ! upstream || message->channel_id != *upstream) {
            return "share success for another channel";
        }
        stale_share_run_ = 0;
        return std::nullopt;
    }
    // The mining handler calls this only for Success or Error. Success returned above.
    auto const message = parse<submit_shares_error>(payload);
    if ( ! message) return "malformed share error";
    if ( ! upstream || message->channel_id != *upstream) return "share error for another channel";
    auto const code = printable_error_code(message->error_code);
    auto const found = std::find_if(submitted_.begin(), submitted_.end(),
        [&](submitted_share const& share) { return share.sequence == message->sequence_number; });
    // Never sent, or already pushed out of the bounded record.
    if (found == submitted_.end()) {
        spdlog::debug("[sv2 jd] ignoring share error for unknown sequence {}",
            message->sequence_number);
        return std::nullopt;
    }
    // The share that found a block moves the tip. The pool can reach that tip
    // first, from this node's PushSolution or from the network, and then
    // answer the share as an old job. An honest race, not a refused share.
    if (found->block) {
        spdlog::debug("[sv2 jd] ignoring share error {} for the block found by sequence {}",
            code, message->sequence_number);
        return std::nullopt;
    }
    auto const& work = jobs_.work();
    // The declaration this share was mined on has been replaced or is not the
    // one the pool acknowledged. An honest race, not a refusal of current work.
    if ( ! work || ! work->upstream_accepted || found->generation != work->generation) {
        spdlog::debug("[sv2 jd] ignoring stale share error {} for sequence {}",
            code, message->sequence_number);
        return std::nullopt;
    }
    // The pool no longer holds the job it accepted: enough newer jobs of its
    // own have followed on this channel. The share is lost and the template
    // is declared again. Any other code, and this one share after share, is
    // a pool that does not count valid work.
    if (message->error_code == error_stale_share && stale_share_run_ < max_stale_share_run) {
        ++stale_share_run_;
        spdlog::info("[sv2 jd] Pool no longer holds job {}; declaring the template again",
            work->upstream_job_id);
        request_refresh();
        return std::nullopt;
    }
    return "pool refused a valid share on an accepted job (" + code + ")";
}

bool jd_client::push_block(mining::pool_proof const& proof) {
    if (stopped_) return false;
    push_solution message;
    message.extranonce = proof.full_extranonce;
    message.prev_hash = proof.prev_hash;
    message.nonce = proof.nonce;
    message.ntime = proof.ntime;
    message.nbits = proof.bits;
    message.version = proof.version;
    if ( ! send_declaration(frame(message))) {
        spdlog::warn("[sv2 jd] JDS output queue refused PushSolution; continuing solo mining");
        stop();
        return false;
    }
    return true;
}

bool jd_client::flush_pending_solutions() {
    if ( ! jobs_.can_push_solution()) return true;
    auto const& work = jobs_.work();
    std::vector<mining::pool_proof> pending;
    pending.swap(pending_solutions_);
    if ( ! work) return true;
    for (auto const& proof : pending) {
        // Replaced while the proof sat here: not the job the JDS just accepted.
        if (proof.generation != work->generation) continue;
        if ( ! push_block(proof)) return false;
    }
    return true;
}

void jd_client::flush_cached() {
    auto const& work = jobs_.work();
    if ( ! work || ! work->upstream_accepted) return;
    std::vector<mining::pool_proof> pending;
    pending.swap(cached_);
    for (auto const& proof : pending) {
        // Replacement also drops the cache. This still refuses a proof that
        // was queued for an older coinbase and noted after the new work existed.
        if (proof.generation != work->generation) continue;
        if (to_uint256(proof.header_hash) <= to_uint256(work->upstream_target)) {
            forward_share(proof);
        }
    }
}

void jd_client::retire_cached() {
    cached_.clear();
    pending_solutions_.clear();
}

::asio::awaitable<void> jd_client::wait_until_ready() {
    (void)co_await ready_.async_receive(::asio::use_awaitable);
}

} // namespace kth::node::sv2
