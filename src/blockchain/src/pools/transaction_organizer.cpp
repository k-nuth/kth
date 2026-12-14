// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/blockchain/pools/transaction_organizer.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>

#include <boost/unordered/unordered_flat_set.hpp>
#include <spdlog/spdlog.h>

#include <kth/blockchain/define.hpp>
#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/blockchain/settings.hpp>
#include <kth/blockchain/validate/validate_transaction.hpp>
#include <kth/domain.hpp>

#include <asio/as_tuple.hpp>
#include <asio/cancellation_state.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/this_coro.hpp>

#if defined(KTH_SIGVERIFY_TURBO_BATCH) && ! defined(__EMSCRIPTEN__)
#include <secp256k1_turbo/batch_verify.hpp>
#include <secp256k1_turbo/deferred.hpp>
#endif

namespace kth::blockchain {

namespace {

// Each outstanding part reserves one slot for its completion.
constexpr size_t admission_window_capacity(size_t verifiers) noexcept {
    return 2 * verifiers;
}

// A request the owner has taken, and where the line has it.
struct window_item {
    admission_request request;
    std::shared_ptr<transaction_scripts> scripts{};
    std::optional<hash_digest> txid{};
    // It already went back once for fresh previous outputs and scripts,
    // because the chain moved before it could be answered.
    bool retried{false};
    // The owner finishes a retry even if the caller has left.
    bool started{false};
    // Why sequencing refused it, if it did. It keeps its place so
    // that it is answered in arrival order like the rest.
    code refused{};

    // Never repopulate a transaction in use by a verifier. Children need
    // their parents in the pool and dry runs must observe earlier evictions.
    bool can_follow(window_item const& first, size_t inputs,
                    boost::unordered_flat_set<hash_digest> const& pending) const {
        if ( ! txid || first.request.kind != admission_kind::admit ||
             inputs + request.tx->inputs().size() > admission_window_max_inputs || pending.contains(*txid)) {
            return false;
        }
        return std::ranges::none_of(request.tx->inputs(), [&](auto const& input) {
            return pending.contains(input.previous_output().hash());
        });
    }
};

void answer(admission_request const& request, admission_result result) {
    // Refused only when the caller stopped waiting and closed its reply.
    (void)request.reply->try_send(std::move(result));
}

// Whether the caller stopped waiting: it closes its reply when it does, and
// an empty closed channel reads as end of file.
bool abandoned(admission_request const& request) {
    std::error_code ec;
    (void)request.reply->try_receive(ec);
    return ec == ::asio::error::eof;
}

void log_line_failure(std::exception_ptr failure) {
    try {
        std::rethrow_exception(failure);
    } catch (std::exception const& e) {
        spdlog::critical("[blockchain] Transaction admission ended with an exception: {}", e.what());
    } catch (...) {
        spdlog::critical("[blockchain] Transaction admission ended with an unknown exception");
    }
}

mempool_entry entry_of(transaction_const_ptr const& tx, size_t sigchecks, uint64_t time_seen) {
    return mempool_entry{
        tx,
        tx->fees(),
        uint32_t(tx->serialized_size(true)),
        uint32_t(sigchecks),
        time_seen};
}

} // namespace

using namespace std::placeholders;

#define NAME "transaction_organizer"

// TODO(legacy): create priority pool at blockchain level and use in both organizers.

transaction_organizer::transaction_organizer(prioritized_mutex& mutex, executor_type executor, size_t threads, threadpool& thread_pool, block_chain& chain, settings const& settings)
    : chain_(chain)
    , mutex_(mutex)
    , stopped_(true)
    , settings_(settings)
    , executor_(std::move(executor))
    , threads_(std::max(size_t(1), threads))
    , validator_(executor_, threads_, chain_, settings)
    // Every sender waiting for a place is a caller that already exists, so
    // their number needs no second limit.
    , requests_(admission_request_capacity, std::numeric_limits<size_t>::max())
    // The owner accounts for each part until it consumes its completion.
    , parts_(executor_, admission_window_capacity(threads_))
    , parts_done_(admission_window_capacity(threads_))
    , broadcaster_(executor_)
    , ds_proof_broadcaster_(executor_)
{}

// Properties.
//-----------------------------------------------------------------------------

bool transaction_organizer::stopped() const {
    return stopped_;
}

// Start/stop sequences.
//-----------------------------------------------------------------------------

bool transaction_organizer::start() {
    stopped_ = false;
    broadcaster_.start();
    ds_proof_broadcaster_.start();
    validator_.start();
    if ( ! line_started_) {
#if defined(KTH_SIGVERIFY_TURBO_BATCH) && ! defined(__EMSCRIPTEN__)
        // Admission can be the first user of the device. Its workers
        // already run in parallel, just like the block validation workers.
        secp256k1_turbo::set_host_threads(1);
#endif
        line_started_ = true;
        // No task of the line is meant to end with an exception. One that
        // does must not go unnoticed: the callers would wait for answers that
        // never come.
        // The handler may run after the organizer is gone, where the executor
        // outlives it: then the stop is already signalled, and all that is
        // left to do is to write the cause down.
        auto const supervise = [this, stop = stop_.get_token()](std::exception_ptr failure) {
            if ( ! failure) {
                return;
            }
            if (stop.stop_requested()) {
                log_line_failure(failure);
                return;
            }
            line_failed(failure);
        };
        ::asio::co_spawn(executor_, admission_owner(stop_.get_token()), supervise);
        for (size_t verifier = 0; verifier < threads_; ++verifier) {
            ::asio::co_spawn(executor_, script_verifier(stop_.get_token()), supervise);
        }
    }
    return true;
}

transaction_organizer::~transaction_organizer() {
    // A task that resumes after this finds the stop and returns.
    stop_.request_stop();
}

// Nothing here waits for the line. The stop token wakes every caller, whether
// its request is still queued or already with the owner, so each is answered
// service_stopped even if the executor of the line never runs again. It is
// also the last word for the tasks: one that resumes after it returns without
// using the organizer, so a part on its way to a verifier is not run and the
// owner drops its window. What the checks of a part point at is held by the
// part itself.
bool transaction_organizer::stop() {
    stopped_ = true;
    validator_.stop();
    close_line();
    broadcaster_.stop();
    ds_proof_broadcaster_.stop();
    return true;
}

// Closing the requests ends the owner and closing the parts ends the
// verifiers. The way back of the parts is closed too: the owner may be waiting
// for a part that will not come.
void transaction_organizer::close_line() {
    stop_.request_stop();
    requests_.close();
    parts_.close();
    parts_done_.close();
}

void transaction_organizer::line_failed(std::exception_ptr failure) {
    log_line_failure(failure);
    stopped_ = true;
    close_line();
}

// Reception.
//-----------------------------------------------------------------------------

// This is called from blockchain::transaction_validate.
::asio::awaitable<code> transaction_organizer::transaction_validate(transaction_const_ptr tx) const {
    auto const result = co_await request_admission(std::move(tx), admission_kind::validate_only, std::nullopt);
    co_return result ? code(error::success) : result.error();
}

// This is called from blockchain::organize.
::asio::awaitable<code> transaction_organizer::organize(transaction_const_ptr tx,
    std::optional<uint64_t> first_seen) {
    auto const result = co_await request_admission(std::move(tx), admission_kind::admit, first_seen);
    co_return result ? code(error::success) : result.error();
}

// This is called from blockchain::test_accept.
awaitable_expected<size_t> transaction_organizer::test_accept(transaction_const_ptr tx) {
    co_return co_await request_admission(std::move(tx), admission_kind::test_accept, std::nullopt);
}

::asio::awaitable<admission_result> transaction_organizer::request_admission(transaction_const_ptr tx,
    admission_kind kind, std::optional<uint64_t> first_seen) const {
    if (stopped()) {
        co_return std::unexpected(error::service_stopped);
    }
    if ( ! tx) {
        co_return std::unexpected(error::operation_failed);
    }
    // A caller that is already cancelled queues nothing.
    auto cancellation = co_await ::asio::this_coro::cancellation_state;
    if (cancellation.cancelled() != ::asio::cancellation_type::none) {
        co_return std::unexpected(code(::asio::error::operation_aborted));
    }
    auto const executor = co_await ::asio::this_coro::executor;
    auto const stop = stop_.get_token();
    // Shared with the request: the owner answers through it, and this caller
    // closes it when it stops waiting, which a single channel handle moved
    // into the request could not do.
    auto const reply = std::make_shared<admission_reply>(1);

    // Named, then bound by reference: GCC 16 never destroys the object behind
    // a by-value structured binding still in scope at a later suspension.
    auto queued = co_await ::asio::experimental::make_select(
        ::asio::experimental::send(requests_, admission_request{std::move(tx), kind, first_seen, reply})
    ).async_wait(executor, {}, stop, ::asio::as_tuple(::asio::deferred));
    auto const& [queue_error, unsent] = queued;
    (void)unsent;
    if (queue_error) {
        // Nothing was queued: the request is still in the send that failed.
        co_return std::unexpected(stop.stop_requested() || queue_error == ::asio::error::broken_pipe
            ? code(error::service_stopped) : code(::asio::error::operation_aborted));
    }
    // A cancellation that arrived while the send completed must not make the
    // wait below throw with the request already queued.
    cancellation = co_await ::asio::this_coro::cancellation_state;
    if (cancellation.cancelled() != ::asio::cancellation_type::none) {
        reply->close();
        co_return std::unexpected(code(::asio::error::operation_aborted));
    }

    auto answered = co_await ::asio::experimental::make_select(
        ::asio::experimental::receive(*reply)
    ).async_wait(executor, {}, stop, ::asio::as_tuple(::asio::deferred));
    auto& [reply_error, selected] = answered;
    if (reply_error) {
        // Stopped or cancelled. Closing the reply makes the owner drop the
        // request if it has not started it; one already started
        // is finished without a listener. An answer that was already there
        // still counts.
        reply->close();
        std::error_code drained;
        if (auto late = reply->try_receive(drained)) {
            co_return std::move(*late);
        }
        co_return std::unexpected(stop.stop_requested()
            ? code(error::service_stopped) : code(::asio::error::operation_aborted));
    }
    co_return std::move(*selected.value<0>());
}

// The admission owner.
//-----------------------------------------------------------------------------

// The pool's first-seen rule, read instead of claimed. Admission refuses a
// transaction the pool already holds and one that spends an outpoint a pooled
// transaction spends (mempool::add); validation alone cannot see either, since
// prevouts are populated without the pool's spends.
code transaction_organizer::pool_conflict(domain::chain::transaction const& tx) const {
    auto const& pool = chain_.mempool_ref();
    if (pool.contains(tx.hash())) {
        return error::duplicate_transaction;
    }
    for (auto const& input : tx.inputs()) {
        if (pool.spender(input.previous_output())) {
            return error::double_spend_mempool;
        }
    }
    return error::success;
}

// Everything admission checks before scripts, shared by the three kinds of
// request so they cannot drift apart. It leaves the previous outputs of the
// transaction populated for the script checks.
code transaction_organizer::sequence(admission_request const& request,
    domain::chain::chain_state::ptr const& state) const {
    auto const& tx = *request.tx;

    if (request.kind == admission_kind::test_accept) {
        if (auto const conflict = pool_conflict(tx)) {
            return conflict;
        }
    }

    // Checks that are independent of chain state.
    if (auto const ec = validator_.check(tx)) {
        return ec;
    }

    if ( ! state) {
        return error::transaction_validation_state_failed;
    }

    // Checks that are dependent on chain state and prevouts.
    if (auto const ec = validator_.accept(tx, *state)) {
        return ec;
    }

    if (tx.fees() < price(request.tx)) {
        return error::insufficient_fee;
    }

#if !defined(KTH_CURRENCY_BCH)
    if ( ! settings_.accept_non_standard_transactions &&
         tx.is_dusty(settings_.minimum_output_satoshis)) {
        return error::dusty_transaction;
    }
#endif

    return error::success;
}

// Keep the verifiers supplied while the owner commits the ready prefix.
// A chain change drains the old window before any retry can reuse a tx.
::asio::awaitable<void> transaction_organizer::admission_owner(std::stop_token stop) {
    // It may start after the stop, and where the executor outlives the
    // organizer, after the organizer is gone.
    if (stop.stop_requested()) {
        co_return;
    }
    auto const executor = co_await ::asio::this_coro::executor;

    // Retries precede any request held for capacity or a pending parent.
    std::deque<window_item> waiting;
    std::deque<window_item> active;
    std::vector<window_item> stale;
    boost::unordered_flat_set<hash_digest> pending_ids;
    auto const capacity = admission_window_capacity(threads_);
#if defined(KTH_SIGVERIFY_TURBO_BATCH) && ! defined(__EMSCRIPTEN__)
    // Keep an entire SIMD vector together when splitting one transaction.
    // The CPU backend always has at least one lane.
    auto const lanes = secp256k1_turbo::lanes(secp256k1_turbo::best_backend());
#endif

    while (true) {
        if (waiting.empty()) {
            auto taken = co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(requests_)
            ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            auto& [ec, selected] = taken;
            if (ec) {
                co_return;
            }
            waiting.push_back(window_item{std::move(*selected.value<0>())});
        }
        if (stop.stop_requested()) {
            co_return;
        }

        // Fill the window against one chain view. Admission later requires
        // that this is still the published one.
        auto const published = chain_.chain_view();
        auto const state = published ? published->state : nullptr;
        size_t in_flight = 0;
        size_t inputs = 0;
        size_t examined = 0;
        auto const finish = [&](script_completion const& done) {
            --in_flight;
            --done.scripts->outstanding;
            if ( ! done.result) {
                done.scripts->failed = true;
            }
        };
        stale.clear();
        // Once an admission goes back for the chain that moved, every request
        // after it goes back too: none of them may enter the pool ahead of it,
        // and what was determined for them, a refusal included, is for a
        // chain that is gone.
        bool going_back = false;
        // A sequencing refusal and a dry run can both depend on the old
        // prevouts. Retry once if the view changed before the answer.
        auto const retry_if_stale = [&](window_item& item) {
            if (stopped() || chain_.chain_view() == published) {
                return false;
            }
            going_back = true;
            if (item.retried) {
                answer(item.request, std::unexpected(code(error::stale_chain)));
            } else {
                item.retried = true;
                stale.push_back(std::move(item));
            }
            return true;
        };
        while (true) {
            if (stop.stop_requested()) {
                co_return;
            }
            // Only the tail can have parts left to send. A credit covers
            // both the outgoing part and its reply, so neither send blocks.
            if ( ! active.empty() && active.back().scripts) {
                auto const& tail = active.back().scripts;
                auto const count = tail->checks.size();
                auto width = admission_part_size(count, threads_);
#if defined(KTH_SIGVERIFY_TURBO_BATCH) && ! defined(__EMSCRIPTEN__)
                if (count >= lanes) {
                    width = std::min(admission_part_max_checks, ((width + lanes - 1) / lanes) * lanes);
                }
#endif
                while ( ! going_back && ! tail->failed && tail->sent < count && in_flight < capacity) {
                    auto const n = std::min(width, count - tail->sent);
                    auto const range = std::span(tail->checks).subspan(tail->sent, n);
                    if ( ! parts_.try_send(std::error_code{}, script_check_part{tail, range, state->enabled_flags()})) {
                        co_return;
                    }
                    tail->sent += n;
                    ++tail->outstanding;
                    ++in_flight;
                }
            }

            // Retire only in arrival order, even a refusal. If the head is
            // still running, use this turn to start another independent tx.
            if (active.empty() && examined != 0) {
                break;
            }
            if (active.empty() || (active.front().scripts && active.front().scripts->outstanding != 0)) {
                std::error_code ec;
                if (in_flight != 0) {
                    if (auto done = parts_done_.try_receive(ec)) {
                        finish(*done);
                        continue;
                    }
                }
                auto const room = ! going_back && examined < admission_window_max_transactions &&
                    active.size() < capacity && in_flight < capacity && inputs < admission_window_max_inputs &&
                    (active.empty() || chain_.chain_view() == published);
                if (room && waiting.empty()) {
                    if (auto next = requests_.try_receive(ec)) {
                        waiting.push_back(window_item{std::move(*next)});
                    }
                }
                if (room && ! waiting.empty()) {
                    auto& candidate = waiting.front();
                    if ( ! candidate.started && abandoned(candidate.request)) {
                        waiting.pop_front();
                        ++examined;
                        continue;
                    }
                    auto const& tx = *candidate.request.tx;
                    auto const count = tx.inputs().size();
                    bool const admit = candidate.request.kind == admission_kind::admit;
                    if (admit && ! candidate.txid) {
                        candidate.txid = tx.hash();
                    }
                    if (active.empty() || candidate.can_follow(active.front(), inputs, pending_ids)) {
                        auto& entry = active.emplace_back(std::move(candidate));
                        waiting.pop_front();
                        ++examined;
                        entry.refused = sequence(entry.request, state);
                        if ( ! entry.refused) {
                            entry.scripts = std::make_shared<transaction_scripts>(entry.request.tx);
                            inputs += count;
                            if (admit) {
                                pending_ids.insert(*entry.txid);
                            }
                        }
                        continue;
                    }
                }
                // No work can start. Wait for the next completion, or for
                // input if it can be used without skipping a queued request.
                auto event = co_await ::asio::experimental::make_select(
                    ::asio::experimental::receive(parts_done_),
                    ::asio::experimental::receive(requests_).when(room && waiting.empty())
                ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
                auto& [error, selected] = event;
                if (error || stop.stop_requested()) {
                    co_return;
                }
                if (selected.index == 0) {
                    finish(*selected.value<0>());
                } else {
                    waiting.push_back(window_item{std::move(*selected.value<1>())});
                }
                continue;
            }

            auto item = std::move(active.front());
            active.pop_front();
            if (item.scripts) {
                inputs -= item.scripts->checks.size();
                if (item.request.kind == admission_kind::admit) {
                    pending_ids.erase(*item.txid);
                }
            }
            if (going_back && ! stopped()) {
                stale.push_back(std::move(item));
                continue;
            }
            auto const& request = item.request;
            auto const& tx = request.tx;

            if (item.refused) {
                if ( ! retry_if_stale(item)) {
                    answer(request, std::unexpected(item.refused));
                }
                continue;
            }

            // Even fully populated checks can still be provisional if the
            // verifier failed while finishing its signature batch.
            if (item.scripts->failed) {
                answer(request, std::unexpected(code(error::operation_failed)));
                continue;
            }

            // Again for a test: the pool may have gained a spender while the
            // scripts ran, from a block taken off the chain.
            if (request.kind == admission_kind::test_accept) {
                if (auto const conflict = pool_conflict(*tx)) {
                    answer(request, std::unexpected(conflict));
                    continue;
                }
            }

            // Checks that include script validation; on success the tx sigchecks.
            auto const verified = script_checks_result(item.scripts->checks);
            if ( ! verified) {
                answer(request, verified);
                continue;
            }

            // Only local Knuth policy can reject after consensus has succeeded.
            if (auto const ec = validator_.check_standardness(tx)) {
                answer(request, std::unexpected(ec));
                continue;
            }

            if (request.kind == admission_kind::validate_only) {
                if ( ! retry_if_stale(item)) {
                    answer(request, verified);
                }
                continue;
            }

            if (request.kind == admission_kind::test_accept) {
                // What admission refuses only when it records the transaction,
                // a step a test never reaches: a pooled parent that left
                // meanwhile, the minimum fee of a pool that has been full, and
                // the eviction of a pool at its limit.
                auto const refused = co_await chain_.test_commit_validated_transaction(
                    entry_of(tx, *verified, /*time_seen*/ 0));
                if (stop.stop_requested()) {
                    co_return;
                }
                if ( ! retry_if_stale(item)) {
                    answer(request, refused ? admission_result(std::unexpected(refused)) : verified);
                }
                continue;
            }

            //#################################################################
            // Admit to the mempool. The tx is already validated; this only
            // records it. add() enforces first-seen: it returns false on a
            // double-spend conflict with a pooled tx (or a duplicate).
            auto const seen = request.first_seen.value_or(uint64_t(
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count()));
            auto const committed = chain_.commit_validated_transaction(
                entry_of(tx, *verified, seen), published);
            //#################################################################

            // The chain view changed between sequencing and here. A new
            // publication requires fresh prevouts, consensus checks and
            // scripts, not just another insertion: once.
            if (committed == error::stale_chain && ! stopped()) {
                // Whether or not this one may try again, the chain moved under
                // the requests behind it.
                going_back = true;
                if ( ! item.retried) {
                    item.retried = true;
                    stale.push_back(std::move(item));
                    continue;
                }
            }
            if (committed) {
                answer(request, std::unexpected(committed));
                continue;
            }

            // This gets picked up by node tx-out protocol for announcement to peers.
            notify(tx);
            answer(request, verified);
        }
        for (auto item = stale.rbegin(); item != stale.rend(); ++item) {
            item->scripts.reset();
            item->started = true;
            waiting.push_front(std::move(*item));
        }
    }
}

// The verifiers.
//-----------------------------------------------------------------------------

#if defined(KTH_SIGVERIFY_TURBO_BATCH) && ! defined(__EMSCRIPTEN__)
namespace {

// Take only work already available. No timer and no suspension to fill a
// vector. Eight single-input transactions fill an IFMA vector, while eight
// full parts can reach the default CUDA threshold of 512 signatures.
constexpr size_t max_group_parts = 8;
constexpr size_t vector_checks = 8;

struct script_group {
    std::array<script_check_part, max_group_parts> parts;
    std::array<script_part_result, max_group_parts> results;
    size_t size = 0;

    void append(script_check_part&& part) {
        parts[size++] = std::move(part);
    }
};

// A verifier cannot lend its thread to another coroutine with a collection
// open. A script failure can be final even before cryptography runs. Keep
// each part's own verdict and publish nothing until the batch has finished.
template <typename Run, typename Recheck>
void verify_group(script_group& group, script_check_part_channel& parts, std::stop_token const& stop,
                  Run run, Recheck recheck) {
    namespace deferred = secp256k1_turbo::deferred;
    try {
        // Only a definitive failure may be deferred. Let the interpreter
        // continue optimistically and gather more work while it runs, even
        // if a later check ends up refusing the transaction.
        bool const large = group.parts[0].scripts->checks.size() >= secp256k1_turbo::gpu_min_batch();
        deferred::begin();
        for (;;) {
            auto const i = group.size - 1;
            group.results[i] = run(group.parts[i]);
            if (group.size == max_group_parts || ( ! large && deferred::pending() >= vector_checks)) {
                break;
            }
            if (stop.stop_requested()) {
                deferred::cancel();
                return;
            }
            parts.try_receive([&](std::error_code error, script_check_part next) {
                if ( ! error) {
                    group.append(std::move(next));
                }
            });
            if (group.size == i + 1) {
                break;
            }
        }
        auto const signatures = deferred::end();
        if (signatures.invalid == 0) {
            return;
        }

        // A bad signature must not reject its neighbours. The interpreter
        // now runs inline, so it can attribute the exact failure. Successful
        // checks are already tallied and must not be counted twice.
        bool reproduced = false;
        for (size_t i = 0; i < group.size; ++i) {
            auto& part = group.parts[i];
            for (auto& check : part.checks) {
                if ( ! check.done) {
                    continue;
                }
                auto const exact = recheck(check, part.flags);
                if ( ! exact) {
                    record_script_check(check, exact);
                    reproduced = true;
                }
            }
        }
        if (reproduced) {
            return;
        }
        spdlog::error("[blockchain] Deferred admission signature failure not reproduced inline");
    } catch (...) {
        deferred::cancel();
        spdlog::error("[blockchain] Admission signature verification could not complete");
    }
    // Never admit a provisional success after an inconclusive batch.
    for (size_t i = 0; i < group.size; ++i) {
        group.results[i] = std::unexpected(code(error::operation_failed));
    }
}

} // namespace
#endif

// A large transaction can have several parts in verification at once.
::asio::awaitable<void> transaction_organizer::script_verifier(std::stop_token stop) {
    while ( ! stop.stop_requested()) {
        auto taken = co_await parts_.async_receive(::asio::as_tuple(::asio::use_awaitable));
        auto& [ec, part] = taken;
        if (ec || stop.stop_requested()) {
            co_return;
        }
#if defined(KTH_SIGVERIFY_TURBO_BATCH) && ! defined(__EMSCRIPTEN__)
        // Do not open a collection for a short isolated part. Input count
        // only estimates signature work. Never wait for another part.
        if (part.checks.size() >= vector_checks || parts_.ready()) {
            script_group group;
            group.append(std::move(part));
            verify_group(group, parts_, stop,
                [this](auto const& p) { return run_script_part(p); },
                [this](auto const& check, auto flags) { return run_script_check(check, flags); });
            for (size_t i = 0; i < group.size; ++i) {
                if (stop.stop_requested() ||
                    ! parts_done_.try_send(script_completion{std::move(group.parts[i].scripts), group.results[i]})) {
                    co_return;
                }
            }
            continue;
        }
#endif
        auto const result = run_script_part(part);
        if (stop.stop_requested() || ! parts_done_.try_send(script_completion{std::move(part.scripts), result})) {
            co_return;
        }
    }
}

// Runs the checks of a part. Nothing in a script check is meant to throw, but
// what it calls may, running out of memory for one: the part still has to go
// back, or the owner would wait for it for ever.
script_part_result transaction_organizer::run_script_part(script_check_part const& part) const {
    try {
        // The rest of a transaction is not worth running once it is refused,
        // by this verifier or by another one.
        for (auto& check : part.checks) {
            if ( ! script_check_wanted(check)) {
                continue;
            }
            record_script_check(check, run_script_check(check, part.flags));
        }
        return {};
    } catch (std::exception const& e) {
        spdlog::critical("[blockchain] A transaction script check ended with an exception: {}", e.what());
    } catch (...) {
        spdlog::critical("[blockchain] A transaction script check ended with an unknown exception");
    }
    return std::unexpected(code(error::operation_failed));
}

std::expected<size_t, code> transaction_organizer::run_script_check(script_check const& check,
    domain::script_flags_t flags) const {
    return validator_.connect_input(*check.tx, check.input, flags);
}

// DSProof Organize sequence.
//-----------------------------------------------------------------------------

// This is called from blockchain::organize.
::asio::awaitable<code> transaction_organizer::organize(double_spend_proof_const_ptr ds_proof) {
    // Critical Section
    ///////////////////////////////////////////////////////////////////////////
    mutex_.lock_low_priority();

    if (stopped()) {
        mutex_.unlock_low_priority();
        co_return error::service_stopped;
    }

    ds_proofs_.try_emplace(hash(*ds_proof), ds_proof);

    mutex_.unlock_low_priority();
    ///////////////////////////////////////////////////////////////////////////

    // This gets picked up by node DSProof-out protocol for announcement to peers.
    notify_ds_proof(ds_proof);

    co_return error::success;
}

// Subscription.
//-----------------------------------------------------------------------------

// private
void transaction_organizer::notify(transaction_const_ptr tx) {
    broadcaster_.publish(tx);
}

void transaction_organizer::notify_ds_proof(double_spend_proof_const_ptr ds_proof) {
    ds_proof_broadcaster_.publish(ds_proof);
}

transaction_organizer::transaction_broadcaster::channel_ptr transaction_organizer::subscribe() {
    return broadcaster_.subscribe();
}

transaction_organizer::ds_proof_broadcaster::channel_ptr transaction_organizer::subscribe_ds_proof() {
    return ds_proof_broadcaster_.subscribe();
}

void transaction_organizer::unsubscribe(transaction_broadcaster::channel_ptr const& channel) {
    broadcaster_.unsubscribe(channel);
}

void transaction_organizer::unsubscribe_ds_proof(ds_proof_broadcaster::channel_ptr const& channel) {
    ds_proof_broadcaster_.unsubscribe(channel);
}

// Queries.
//-----------------------------------------------------------------------------

awaitable_expected<inventory_ptr>
transaction_organizer::fetch_mempool(size_t maximum) const {
    // TODO(mempool): serve the P2P `mempool` message from the new mempool.
    // The old transaction_pool stub was removed; wire this to the rebuilt
    // mempool once it lands.
    co_return std::unexpected(error::not_implemented);
}

awaitable_expected<double_spend_proof_const_ptr>
transaction_organizer::fetch_ds_proof(hash_digest const& hash) const {
    // Critical Section
    ///////////////////////////////////////////////////////////////////////////
    mutex_.lock_low_priority();

    auto it = ds_proofs_.find(hash);
    if (it == ds_proofs_.end()) {
        mutex_.unlock_low_priority();
        co_return std::unexpected(error::not_found);
    }

    auto const res = it->second;

    mutex_.unlock_low_priority();
    ///////////////////////////////////////////////////////////////////////////

    co_return res;
}

// Utility.
//-----------------------------------------------------------------------------

uint64_t transaction_organizer::price(transaction_const_ptr tx) const {
    auto const byte_fee = settings_.byte_fee_satoshis;
    auto const sigop_fee = settings_.sigop_fee_satoshis;

    // Guard against summing signed values by testing independently.
    if (byte_fee == 0.0f && sigop_fee == 0.0f) return 0;

    // TODO: this is a second pass on size and sigops, implement cache.
    // This at least prevents uncached calls when zero fee is configured.
    auto byte = byte_fee > 0 ? byte_fee * tx->serialized_size(true) : 0;
    // BCH: P2SH always active, no segwit.
    auto sigop = sigop_fee > 0 ? sigop_fee * tx->signature_operations(true /*bip16*/, false /*bip141*/) : 0;

    // Require at least one satoshi per tx if there are any fees configured.
    return std::max(uint64_t(1), uint64_t(byte + sigop));
}

} // namespace kth::blockchain
