// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/blockchain/pools/transaction_organizer.hpp>

#include <algorithm>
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

namespace kth::blockchain {

namespace {

// A request the owner has taken, and where the line has it.
struct lot_item {
    admission_request request;
    // Its script checks are the lot's [first_check, first_check + inputs).
    size_t first_check{0};
    // It already went back once for fresh previous outputs and scripts,
    // because the chain moved before it could be answered.
    bool retried{false};
    // It has been in a lot. The owner finishes what it started on: a caller
    // that leaves afterwards does not make it drop the request.
    bool started{false};
    // Why sequencing refused it, if it did. It keeps its place in the lot so
    // that it is answered in arrival order like the rest.
    code refused{};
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
    // A lot has at most one part per verifier, so neither fills.
    , parts_(threads_)
    , parts_done_(threads_)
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
// owner lets go of the lot. What the checks of a part point at is held by the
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
        // request if it has not put it in a lot; one that has been in a lot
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

// The one task that sequences and admits transactions. Each turn of its loop
// is a lot: everything queued, validated against one published chain view up
// to their scripts, then the scripts of the whole lot on the verifiers, then
// admission in arrival order. While a lot is with the verifiers the requests
// accumulate, which is what forms the next lot.
::asio::awaitable<void> transaction_organizer::admission_owner(std::stop_token stop) {
    // It may start after the stop, and where the executor outlives the
    // organizer, after the organizer is gone.
    if (stop.stop_requested()) {
        co_return;
    }
    auto const executor = co_await ::asio::this_coro::executor;

    // Taken from the channel and not in a lot yet: a transaction the last lot
    // had no room for or that spends one of its outputs, and before those the
    // ones going back for fresh validation. Always consumed first, in order.
    std::deque<lot_item> waiting;
    std::vector<lot_item> lot;
    std::vector<lot_item> stale;
    // The transactions this lot would admit. One that spends an output of
    // theirs cannot find it until they are in the mempool, so it waits for
    // the next lot.
    boost::unordered_flat_set<hash_digest> lot_admits;

    while (true) {
        if (waiting.empty()) {
            auto taken = co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(requests_)
            ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
            auto& [ec, selected] = taken;
            if (ec) {
                co_return;
            }
            waiting.push_back(lot_item{std::move(*selected.value<0>())});
        }
        if (stop.stop_requested()) {
            co_return;
        }

        // Sequence the lot against one chain view. Admission later requires
        // that this is still the published one.
        auto const published = chain_.chain_view();
        auto const state = published ? published->state : nullptr;
        lot.clear();
        // What the script checks of this lot point at. The parts share it.
        auto const scripts = std::make_shared<lot_scripts>();
        auto& checks = scripts->checks;
        auto& tallies = scripts->tallies;
        lot_admits.clear();
        // Every request looked at counts toward the limit of the lot, also the
        // ones refused here and the ones whose caller left: a run of those
        // must not keep the transactions already in the lot from their scripts.
        size_t examined = 0;
        while (examined < admission_lot_max_transactions) {
            if (waiting.empty()) {
                std::error_code ec;
                auto next = requests_.try_receive(ec);
                if ( ! next) {
                    break;
                }
                waiting.push_back(lot_item{std::move(*next)});
            }
            auto& candidate = waiting.front();
            if ( ! candidate.started && abandoned(candidate.request)) {
                waiting.pop_front();
                ++examined;
                continue;
            }
            auto const& tx = *candidate.request.tx;
            auto const inputs = tx.inputs().size();
            if ( ! lot.empty()) {
                if (checks.size() + inputs > admission_lot_max_inputs) {
                    break;
                }
                if (std::ranges::any_of(tx.inputs(), [&](auto const& input) {
                        return lot_admits.contains(input.previous_output().hash()); })) {
                    break;
                }
                // A test or a validation is judged against the pool as the
                // admissions queued before it leave it, so it waits for the
                // lot after theirs.
                if (candidate.request.kind != admission_kind::admit && ! lot_admits.empty()) {
                    break;
                }
            }
            auto item = std::move(candidate);
            waiting.pop_front();
            ++examined;

            // Also for one that went back: what a chain that is gone refused
            // says nothing here.
            item.refused = sequence(item.request, state);
            if (item.refused) {
                lot.push_back(std::move(item));
                continue;
            }
            item.first_check = checks.size();
            auto& tally = tallies.emplace_back();
            scripts->transactions.push_back(item.request.tx);
            for (size_t input = 0; input < inputs; ++input) {
                checks.push_back(script_check{&tx, uint32_t(input), &tally, false, 0, code{}});
            }
            if (item.request.kind == admission_kind::admit) {
                lot_admits.insert(tx.hash());
            }
            lot.push_back(std::move(item));
        }

        // Lend the script checks to the verifiers and wait for every part to
        // come back, one round of at most a part per verifier at a time: the
        // channels hold that many, so a round never waits on itself. A part
        // that could not be run to its end stops the lending: the rest of the
        // round is waited for, and the checks left unrun answer their
        // transactions operation_failed.
        if ( ! checks.empty()) {
            auto const flags = state->enabled_flags();
            auto const part_size = admission_part_size(checks.size(), threads_);
            size_t first = 0;
            bool part_failed = false;
            while ( ! part_failed && first < checks.size()) {
                size_t lent = 0;
                for (; lent < threads_ && first < checks.size(); first += part_size) {
                    auto const count = std::min(part_size, checks.size() - first);
                    auto sent = co_await ::asio::experimental::make_select(
                        ::asio::experimental::send(parts_,
                            script_check_part{scripts, std::span(checks).subspan(first, count), flags})
                    ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
                    auto const& [ec, unsent] = sent;
                    (void)unsent;
                    if (ec || stop.stop_requested()) {
                        // The parts were closed: the line is stopping.
                        co_return;
                    }
                    ++lent;
                }
                for (size_t back = 0; back < lent; ++back) {
                    auto done = co_await ::asio::experimental::make_select(
                        ::asio::experimental::receive(parts_done_)
                    ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
                    auto& [ec, returned] = done;
                    if (ec || stop.stop_requested()) {
                        co_return;
                    }
                    if ( ! *returned.value<0>()) {
                        part_failed = true;
                    }
                }
            }
        }
        if (stop.stop_requested()) {
            co_return;
        }

        // Admit and answer in arrival order.
        stale.clear();
        // Once an admission goes back for the chain that moved, every request
        // after it goes back too: none of them may enter the pool ahead of it,
        // and what the lot worked out for them, a refusal included, is for a
        // chain that is gone.
        bool going_back = false;
        // A validation or a test answers for the chain as it is when it
        // answers. One whose chain moved while its scripts ran goes back, once,
        // like an admission, and so do the requests behind it.
        auto const dry_run_stale = [&](lot_item& item) {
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
        for (auto& item : lot) {
            if (going_back && ! stopped()) {
                stale.push_back(std::move(item));
                continue;
            }
            auto const& request = item.request;
            auto const& tx = request.tx;

            if (item.refused) {
                answer(request, std::unexpected(item.refused));
                continue;
            }

            // Again for a test: the pool may have gained a spender while the
            // scripts of the lot ran, from a block taken off the chain.
            if (request.kind == admission_kind::test_accept) {
                if (auto const conflict = pool_conflict(*tx)) {
                    answer(request, std::unexpected(conflict));
                    continue;
                }
            }

            // Checks that include script validation; on success the tx sigchecks.
            auto const verified = script_checks_result(
                std::span<script_check const>(checks).subspan(item.first_check, tx->inputs().size()));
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
                if ( ! dry_run_stale(item)) {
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
                if ( ! dry_run_stale(item)) {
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
            item->started = true;
            waiting.push_front(std::move(*item));
        }
    }
}

// The verifiers.
//-----------------------------------------------------------------------------

// One of a fixed set of tasks that run the script checks of the parts the
// owner lends. A part is a range of checks, not a transaction: the inputs of
// a large transaction are spread over several verifiers, and one part may
// hold the inputs of many small ones.
::asio::awaitable<void> transaction_organizer::script_verifier(std::stop_token stop) {
    // As the owner: it may start after the stop.
    if (stop.stop_requested()) {
        co_return;
    }
    auto const executor = co_await ::asio::this_coro::executor;
    while (true) {
        auto taken = co_await ::asio::experimental::make_select(
            ::asio::experimental::receive(parts_)
        ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto& [ec, selected] = taken;
        if (ec || stop.stop_requested()) {
            co_return;
        }
        auto const part = *selected.value<0>();
        auto const result = run_script_part(part);

        auto returned = co_await ::asio::experimental::make_select(
            ::asio::experimental::send(parts_done_, result)
        ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto const& [done_error, unsent] = returned;
        (void)unsent;
        if (done_error || stop.stop_requested()) {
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
