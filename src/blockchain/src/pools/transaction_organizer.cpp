// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/blockchain/pools/transaction_organizer.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <utility>

#include <kth/blockchain/define.hpp>
#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/blockchain/settings.hpp>
#include <kth/blockchain/validate/validate_transaction.hpp>
#include <kth/domain.hpp>

#include <asio/co_spawn.hpp>
#include <asio/cancellation_state.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

namespace kth::blockchain {

namespace {
struct return_admission {
    ::asio::experimental::concurrent_channel<void(std::error_code)>& channel;
    ~return_admission() { (void)channel.try_send(std::error_code{}); }
};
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
    , threads_(threads)
    , admission_(executor_, 1)
    , validator_(executor_, threads_, chain_, settings)
    , broadcaster_(executor_)
    , ds_proof_broadcaster_(executor_)
{
    (void)admission_.try_send(std::error_code{});
}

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
    return true;
}

bool transaction_organizer::stop() {
    admission_.close();
    validator_.stop();
    broadcaster_.stop();
    ds_proof_broadcaster_.stop();
    stopped_ = true;
    return true;
}

// Validate Transaction sequence.
//-----------------------------------------------------------------------------

// This is called from blockchain::transaction_validate.
::asio::awaitable<code> transaction_organizer::transaction_validate(transaction_const_ptr tx) const {
    if (stopped()) co_return error::service_stopped;
    auto const [wait_error] = co_await admission_.async_receive(::asio::as_tuple(::asio::use_awaitable));
    if (wait_error) {
        if (wait_error == ::asio::experimental::error::channel_cancelled ||
            wait_error == ::asio::error::operation_aborted) {
            co_return ::asio::error::operation_aborted;
        }
        co_return error::service_stopped;
    }
    return_admission const admission{admission_};
    if (stopped()) co_return error::service_stopped;
    // Once admitted, drain the validator's posted work before transferring the
    // token. Waiting callers can still cancel before they acquire it.
    co_await ::asio::this_coro::reset_cancellation_state(::asio::disable_cancellation());
    // Checks that are independent of chain state.
    auto ec = co_await validator_.check(tx);

    if (stopped()) {
        co_return error::service_stopped;
    }

    if (ec) {
        co_return ec;
    }

    // Checks that are dependent on chain state and prevouts.
    // The admission channel serializes validation-only and admitting callers.
    // Erase on every exit after the entry was created so the store does
    // not accumulate one entry per validated tx (idempotent if none was made).
    ec = co_await validator_.accept(tx);

    if (stopped()) {
        chain_.transaction_validations().erase(tx->hash());
        co_return error::service_stopped;
    }

    if (ec) {
        chain_.transaction_validations().erase(tx->hash());
        co_return ec;
    }

    if (tx->fees() < price(tx)) {
        chain_.transaction_validations().erase(tx->hash());
        co_return error::insufficient_fee;
    }

#if !defined(KTH_CURRENCY_BCH)
    if ( ! settings_.accept_non_standard_transactions &&
         tx->is_dusty(settings_.minimum_output_satoshis)) {
        chain_.transaction_validations().erase(tx->hash());
        co_return error::dusty_transaction;
    }
#endif

    // Checks that include script validation.
    auto const connected = co_await validator_.connect(tx);

    chain_.transaction_validations().erase(tx->hash());

    if (stopped()) {
        co_return error::service_stopped;
    }

    if (!connected) co_return connected.error();
    co_return validator_.check_standardness(tx);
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

// Transaction Organize sequence.
//-----------------------------------------------------------------------------

// This is called from blockchain::organize.
::asio::awaitable<code> transaction_organizer::organize(transaction_const_ptr tx,
    std::optional<uint64_t> first_seen) {
    if (stopped()) co_return error::service_stopped;
    auto const [wait_error] = co_await admission_.async_receive(::asio::as_tuple(::asio::use_awaitable));
    if (wait_error) {
        if (wait_error == ::asio::experimental::error::channel_cancelled ||
            wait_error == ::asio::error::operation_aborted) {
            co_return ::asio::error::operation_aborted;
        }
        co_return error::service_stopped;
    }
    return_admission const admission{admission_};
    if (stopped()) co_return error::service_stopped;
    // Once admitted, drain the validator's posted work before transferring the
    // token. Waiting callers can still cancel before they acquire it.
    co_await ::asio::this_coro::reset_cancellation_state(::asio::disable_cancellation());

    // Keep the admission token across both attempts. A new publication requires
    // fresh prevouts, consensus checks and scripts, not just another insertion.
    auto result = co_await organize_attempt(tx, first_seen);
    if (result == error::stale_chain && !stopped()) {
        result = co_await organize_attempt(tx, first_seen);
    }
    co_return result;
}

::asio::awaitable<code> transaction_organizer::organize_attempt(transaction_const_ptr tx,
    std::optional<uint64_t> first_seen) {
    auto const published = chain_.chain_view();

    if (stopped()) {
        co_return error::service_stopped;
    }

    auto const scripts = co_await validate_attempt(tx);
    if ( ! scripts) {
        co_return scripts.error();
    }

    //#########################################################################
    // Admit to the mempool. The tx is already validated (accept / fee / dust /
    // connect above); this only records it. add() enforces first-seen: it
    // returns false on a double-spend conflict with a pooled tx (or a duplicate).
    auto const seen = first_seen.value_or(uint64_t(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()));
    mempool_entry entry{
        tx,
        tx->fees(),
        uint32_t(tx->serialized_size(true)),
        uint32_t(scripts->sigchecks),
        seen};
#if defined(KTH_CURRENCY_BCH)
    if (scripts->flags) {
        entry.script_context = mempool_script_context{*scripts->flags, tx->utxos_hash()};
    }
#endif
    auto const committed = chain_.commit_validated_transaction(std::move(entry), published);
    if (committed) co_return committed;
    //#########################################################################

    // This gets picked up by node tx-out protocol for announcement to peers.
    notify(tx);

    co_return error::success;
}

// The checks admission makes before it records a transaction, shared by
// organize() and test_accept() so the two cannot drift apart. On success it
// yields the transaction's SigChecks and the flags used to execute its scripts.
// The caller holds the admission token.
awaitable_expected<transaction_organizer::admission_scripts>
transaction_organizer::validate_attempt(transaction_const_ptr tx) {
    // Checks that are independent of chain state.
    auto ec = co_await validator_.check(tx);

    if (stopped()) {
        co_return std::unexpected(error::service_stopped);
    }

    if (ec) {
        co_return std::unexpected(ec);
    }

    // The tx-validation store entry created during validator_.accept below is
    // in-flight validation scratch: nothing reads it once this coroutine
    // returns (a mempool tx that is later mined has its entry recreated by the
    // block populator, and mempool eviction — including mempool_v2's internal
    // has_room_for drop — never needs it). So erase it on every exit after it
    // was created. All erases run while this admission owns the validator token.
    auto const txid = tx->hash();
    auto const erase_tx_validation = [this, &txid] {
        chain_.transaction_validations().erase(txid);
    };

    // Checks that are dependent on chain state and prevouts.
    ec = co_await validator_.accept(tx);

    if (stopped()) {
        erase_tx_validation();
        co_return std::unexpected(error::service_stopped);
    }

    if (ec) {
        erase_tx_validation();
        co_return std::unexpected(ec);
    }

    if (tx->fees() < price(tx)) {
        erase_tx_validation();
        co_return std::unexpected(error::insufficient_fee);
    }

#if !defined(KTH_CURRENCY_BCH)
    if ( ! settings_.accept_non_standard_transactions &&
         tx->is_dusty(settings_.minimum_output_satoshis)) {
        erase_tx_validation();
        co_return std::unexpected(error::dusty_transaction);
    }
#endif

    // Checks that include script validation; on success yields the tx sigchecks.
    auto const connected = co_await validator_.connect(tx);

    if (stopped()) {
        erase_tx_validation();
        co_return std::unexpected(error::service_stopped);
    }

    if ( ! connected) {
        erase_tx_validation();
        co_return std::unexpected(connected.error());
    }

    // Only local Knuth policy can reject after consensus has succeeded.
    ec = validator_.check_standardness(tx);
    if (ec) {
        erase_tx_validation();
        co_return std::unexpected(ec);
    }

    admission_scripts scripts{*connected, std::nullopt};
#if defined(KTH_CURRENCY_BCH)
    // connect() reads this same per-transaction state under the admission token.
    chain_.transaction_validations().visit(txid, [&](auto const& validation) {
        if (validation.state) {
            scripts.flags = validation.state->enabled_flags();
        }
    });
#endif
    erase_tx_validation();
    co_return scripts;
}

// Test acceptance sequence.
//-----------------------------------------------------------------------------

// This is called from blockchain::test_accept.
awaitable_expected<size_t> transaction_organizer::test_accept(transaction_const_ptr tx) {
    if (stopped()) co_return std::unexpected(error::service_stopped);
    auto const [wait_error] = co_await admission_.async_receive(::asio::as_tuple(::asio::use_awaitable));
    if (wait_error) {
        if (wait_error == ::asio::experimental::error::channel_cancelled ||
            wait_error == ::asio::error::operation_aborted) {
            co_return std::unexpected(::asio::error::operation_aborted);
        }
        co_return std::unexpected(error::service_stopped);
    }
    return_admission const admission{admission_};
    if (stopped()) co_return std::unexpected(error::service_stopped);
    // Once admitted, drain the validator's posted work before transferring the
    // token. Waiting callers can still cancel before they acquire it.
    co_await ::asio::this_coro::reset_cancellation_state(::asio::disable_cancellation());

    // The pool's first-seen rule, read instead of claimed. Admission refuses a
    // transaction the pool already holds and one that spends an outpoint a
    // pooled transaction spends (mempool::add); validation alone cannot see
    // either, since prevouts are populated without the pool's spends.
    auto const& pool = chain_.mempool_ref();
    if (pool.contains(tx->hash())) {
        co_return std::unexpected(error::duplicate_transaction);
    }
    for (auto const& input : tx->inputs()) {
        if (pool.spender(input.previous_output())) {
            co_return std::unexpected(error::double_spend_mempool);
        }
    }

    auto const scripts = co_await validate_attempt(tx);
    if ( ! scripts) {
        co_return std::unexpected(scripts.error());
    }

    // What admission refuses only when it records the transaction, a step a
    // test never reaches: a pooled parent that left meanwhile, the minimum fee
    // of a pool that has been full, and the eviction of a pool at its limit.
    auto const refused = co_await chain_.test_commit_validated_transaction(mempool_entry{
        tx,
        tx->fees(),
        uint32_t(tx->serialized_size(true)),
        uint32_t(scripts->sigchecks),
        /*time_seen*/ 0});
    if (refused) {
        co_return std::unexpected(refused);
    }
    co_return scripts->sigchecks;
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
