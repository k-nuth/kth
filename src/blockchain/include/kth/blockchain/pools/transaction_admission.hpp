// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_BLOCKCHAIN_TRANSACTION_ADMISSION_HPP
#define KTH_BLOCKCHAIN_TRANSACTION_ADMISSION_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

#include <asio/experimental/channel_select.hpp>
#include <asio/experimental/concurrent_channel.hpp>

#include <kth/domain.hpp>

// The messages of the transaction admission line. Its stations are long-lived
// tasks joined by fixed bounded channels:
//
//   callers --requests--> admission owner --parts--> verifiers
//      ^                    |        ^                   |
//      +------ reply -------+        +------ done -------+
//
// The owner alone sequences transactions (checks, previous outputs, fee) and
// alone admits them to the mempool. Independent transactions can be in
// verification together. Only the front of the window may be committed.

namespace kth::blockchain {

// A producer suspends when the owner cannot take another request.
constexpr size_t admission_request_capacity = 1024;

// Limit work against one chain view and bound the checks held at once.
// A transaction larger than the input budget can still run by itself.
constexpr size_t admission_window_max_transactions = 1024;
constexpr size_t admission_window_max_inputs = 4096;

// A verifier runs a part from start to end without giving its thread back. On
// a build with a single thread, the browser's, that thread is the one that
// serves everything else, so a part stays short: at some 50 microseconds per
// signature check, 64 checks are about 3 ms.
constexpr size_t admission_part_max_checks = 64;

// Split one transaction evenly across verifiers. A very large transaction
// needs several rounds of parts so a verifier still yields between them.
constexpr size_t admission_part_size(size_t checks, size_t verifiers) {
    auto const tasks = verifiers == 0 ? size_t(1) : verifiers;
    auto const even = checks / tasks + (checks % tasks == 0 ? size_t(0) : size_t(1));
    if (even == 0) {
        return 1;
    }
    return even > admission_part_max_checks ? admission_part_max_checks : even;
}

// What a caller asks the line to do with its transaction.
enum class admission_kind : uint8_t {
    // Validate, record in the mempool and announce.
    admit,
    // Validate only: nothing is recorded, nothing is announced.
    validate_only,
    // Whether admit would succeed now, the mempool's own refusals included:
    // nothing is recorded, nothing is announced.
    test_accept,
};

// The owner's whole answer: the transaction's sigchecks, or why it is refused.
using admission_result = std::expected<size_t, code>;

// Executor-free, like the request channel: the owner may answer after the
// caller is gone, together with its executor. Capacity one and answered at
// most once, so the owner's try_send cannot find it full. A caller that stops
// waiting closes it, which tells the owner to drop a request not yet taken.
using admission_reply = ::asio::experimental::select_channel<admission_result>;

// Enqueued, not yet admitted. A pipelined caller waits on the oldest reply
// or the line's stop token. The channel does not borrow the caller's executor.
struct pending_admission {
    std::shared_ptr<admission_reply> reply;
    std::stop_token stop;
};

struct admission_request {
    transaction_const_ptr tx;
    admission_kind kind;
    // Unix seconds the node first saw the transaction; now when absent.
    std::optional<uint64_t> first_seen;
    std::shared_ptr<admission_reply> reply;
};

using admission_request_channel = ::asio::experimental::select_channel<admission_request>;

// What the verifiers know between them about one transaction while
// its script checks are out: whether it is already refused, and the signature
// checks counted so far. The checks of a transaction go to several verifiers;
// this is how one of them learns that the rest is not worth running.
struct script_check_tally {
    std::atomic<bool> refused{false};
    std::atomic<uint32_t> sigchecks{0};
};

// One script check: input `input` of `*tx`. The owner fills in which check and
// the tally of its transaction; the verifier that holds the part fills in the
// outcome.
struct script_check {
    domain::chain::transaction const* tx;
    uint32_t input;
    script_check_tally* tally;
    // Whether the check was run. No verifier runs a check of a transaction
    // that is already refused.
    bool done;
    uint32_t sigchecks;
    code error;
};

// Whether a verifier still has to run `check`.
inline
bool script_check_wanted(script_check const& check) {
    return ! check.tally->refused.load(std::memory_order_relaxed);
}

// Writes down what running `check` gave. A failure, or a count of signature
// checks over what a transaction may have, refuses the transaction for every
// verifier.
inline
void record_script_check(script_check& check, std::expected<size_t, code> const& result) {
    check.done = true;
    if ( ! result) {
        check.error = result.error();
        check.tally->refused.store(true, std::memory_order_relaxed);
        return;
    }
    check.sigchecks = uint32_t(*result);
#if defined(KTH_CURRENCY_BCH)
    auto const before = check.tally->sigchecks.fetch_add(check.sigchecks, std::memory_order_relaxed);
    if (size_t(before) + check.sigchecks > max_tx_sigchecks) {
        check.tally->refused.store(true, std::memory_order_relaxed);
    }
#endif
}

// What the script checks of one transaction add up to: the failure of the
// lowest input that has one, or the count over the limit, or the
// transaction's signature checks. A check is left unrun only when its
// transaction was refused meanwhile; one left unrun with nothing to refuse the
// transaction was never verified, and that is no success.
inline
std::expected<size_t, code> script_checks_result(std::span<script_check const> checks) {
    size_t sigchecks = 0;
    bool unrun = false;
    for (auto const& check : checks) {
        if ( ! check.done) {
            unrun = true;
            continue;
        }
        if (check.error) {
            return std::unexpected(check.error);
        }
        sigchecks += check.sigchecks;
    }
#if defined(KTH_CURRENCY_BCH)
    if (sigchecks > max_tx_sigchecks) {
        return std::unexpected(code(error::transaction_sigchecks_limit));
    }
#endif
    if (unrun) {
        return std::unexpected(code(error::operation_failed));
    }
    return sigchecks;
}

// Each outstanding part keeps the transaction, tally and disjoint checks
// alive even if the owner stops first. Only the owner tracks the outstanding
// parts. The verifiers access only their checks and the shared tally.
struct transaction_scripts {
    transaction_const_ptr tx;
    script_check_tally tally;
    std::vector<script_check> checks;
    size_t outstanding{};
    size_t sent{};
    bool failed{};

    explicit transaction_scripts(transaction_const_ptr const& transaction)
        : tx(transaction) {
        auto const count = tx->inputs().size();
        checks.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            checks.push_back(script_check{tx.get(), uint32_t(i), &tally, false, 0, code{}});
        }
    }
};

struct script_check_part {
    std::shared_ptr<transaction_scripts> scripts;
    std::span<script_check> checks;
    domain::script_flags_t flags;
};

using script_part_result = std::expected<void, code>;
struct script_completion {
    std::shared_ptr<transaction_scripts> scripts;
    script_part_result result;
};

using script_check_part_channel = ::asio::experimental::concurrent_channel<void(std::error_code, script_check_part)>;
using script_part_result_channel = ::asio::experimental::select_channel<script_completion>;

} // namespace kth::blockchain

#endif // KTH_BLOCKCHAIN_TRANSACTION_ADMISSION_HPP
