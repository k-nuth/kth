// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_BLOCKCHAIN_TRANSACTION_ORGANIZER_HPP
#define KTH_BLOCKCHAIN_TRANSACTION_ORGANIZER_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <stop_token>

#include <boost/unordered/unordered_flat_map.hpp>

#include <kth/blockchain/define.hpp>
#include <kth/blockchain/pools/transaction_admission.hpp>
#include <kth/blockchain/settings.hpp>
#include <kth/blockchain/validate/validate_transaction.hpp>
#include <kth/domain.hpp>

#include <kth/infrastructure/handlers.hpp>
#include <kth/infrastructure/utility/prioritized_mutex.hpp>
#include <kth/infrastructure/utility/threadpool.hpp>

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>

#include <kth/infrastructure/utility/broadcaster.hpp>

namespace kth::blockchain {

using kth::awaitable_expected;

// Forward declaration
struct block_chain;

/// This class is thread safe.
/// Organises transactions via the transaction pool to the blockchain.
///
/// organize(), transaction_validate() and test_accept() only queue a request
/// for the admission line (see transaction_admission.hpp) and suspend until
/// its owner answers. A caller cancelled while it waits gets operation_aborted
/// and its request is dropped if sequencing has not started. The owner
/// finishes a request it has started, including any retry after a block.
/// stop() answers every waiter service_stopped.
struct KB_API transaction_organizer {
    using executor_type = ::asio::any_io_executor;
    using ptr = std::shared_ptr<transaction_organizer>;
    using transaction_handler = std::function<bool(code, transaction_const_ptr)>;
    using ds_proof_handler = std::function<bool(code, double_spend_proof_const_ptr)>;
    using transaction_broadcaster = broadcaster<transaction_const_ptr>;
    using ds_proof_broadcaster = broadcaster<double_spend_proof_const_ptr>;

    transaction_organizer(prioritized_mutex& mutex, executor_type executor, size_t threads, threadpool& thread_pool, block_chain& chain, settings const& settings);
    virtual ~transaction_organizer();

    /// Queue a live transaction without waiting for its verdict.
    [[nodiscard]]
    awaitable_expected<pending_admission> enqueue_transaction(transaction_const_ptr tx) const;

    bool start();
    bool stop();

    /// Validate and admit `tx`. `first_seen` (unix seconds) is when the node
    /// first saw it, for one reloaded from mempool.dat; by default, now.
    [[nodiscard]]
    ::asio::awaitable<code> organize(transaction_const_ptr tx,
        std::optional<uint64_t> first_seen = std::nullopt);

    [[nodiscard]]
    ::asio::awaitable<code> organize(double_spend_proof_const_ptr ds_proof);

    [[nodiscard]]
    ::asio::awaitable<code> transaction_validate(transaction_const_ptr tx) const;

    /// Whether organize() would admit `tx`, without admitting it: the pool's
    /// first-seen rule and every check admission makes, but nothing is added
    /// to the pool and nothing is announced. The answer is for the pool as it
    /// is now, which can change before a later organize(). Yields the
    /// transaction's sigchecks when it would be admitted.
    [[nodiscard]]
    awaitable_expected<size_t> test_accept(transaction_const_ptr tx);

    [[nodiscard]]
    transaction_broadcaster::channel_ptr subscribe();
    [[nodiscard]]
    ds_proof_broadcaster::channel_ptr subscribe_ds_proof();
    void unsubscribe(transaction_broadcaster::channel_ptr const& channel);
    void unsubscribe_ds_proof(ds_proof_broadcaster::channel_ptr const& channel);

    [[nodiscard]]
    awaitable_expected<inventory_ptr> fetch_mempool(size_t maximum) const;

    [[nodiscard]]
    awaitable_expected<double_spend_proof_const_ptr> fetch_ds_proof(hash_digest const& hash) const;

protected:
    bool stopped() const;
    uint64_t price(transaction_const_ptr tx) const;

    // One script check of a part. Virtual so that a test can make a verifier
    // fail.
    virtual std::expected<size_t, code> run_script_check(script_check const& check,
        domain::script_flags_t flags) const;

    // A task of the line ended with an exception: writes down why, closes
    // admission and wakes every caller that is waiting.
    void line_failed(std::exception_ptr failure);

private:
    awaitable_expected<pending_admission> enqueue(admission_request request) const;

    // Reception: queues one request for the owner and waits for its answer.
    ::asio::awaitable<admission_result> request_admission(transaction_const_ptr tx,
        admission_kind kind, std::optional<uint64_t> first_seen) const;

    // The stations of the line. They run on executor_ from start() until
    // stop() closes their channels or that executor stops. None of them uses
    // this object once the stop is signalled: each looks at its own copy of
    // the stop token whenever it resumes, before anything else. The executor
    // may outlive the organizer, as the browser's does.
    ::asio::awaitable<void> admission_owner(std::stop_token stop);
    ::asio::awaitable<void> script_verifier(std::stop_token stop);
    void close_line();
    script_part_result run_script_part(script_check_part const& part) const;

    // The owner's steps for one transaction.
    code pool_conflict(domain::chain::transaction const& tx) const;
    code sequence(admission_request const& request, domain::chain::chain_state::ptr const& state) const;

    // Subscription.
    void notify(transaction_const_ptr tx);
    void notify_ds_proof(double_spend_proof_const_ptr tx);

    // This must be protected by the implementation.
    block_chain& chain_;

    // These are thread safe.
    prioritized_mutex& mutex_;
    std::atomic<bool> stopped_;
    settings const& settings_;
    executor_type executor_;
    size_t threads_;
    validate_transaction validator_;

    // The admission line. Callers send on requests_; the owner lends parts on
    // parts_ and the verifiers return each one on parts_done_.
    // stop_ wakes every caller that is waiting for a place or for its answer.
    bool line_started_{false};
    std::stop_source stop_;
    mutable admission_request_channel requests_;
    script_check_part_channel parts_;
    script_part_result_channel parts_done_;

    transaction_broadcaster broadcaster_;
    ds_proof_broadcaster ds_proof_broadcaster_;

    boost::unordered_flat_map<hash_digest, double_spend_proof_const_ptr> ds_proofs_;
};

} // namespace kth::blockchain

#endif
