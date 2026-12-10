// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_BLOCKCHAIN_VALIDATE_TRANSACTION_HPP
#define KTH_BLOCKCHAIN_VALIDATE_TRANSACTION_HPP

#include <atomic>
#include <cstddef>
#include <expected>

#include <kth/blockchain/define.hpp>
#include <kth/blockchain/pools/branch.hpp>
#include <kth/blockchain/populate/populate_transaction.hpp>
#include <kth/blockchain/settings.hpp>
#include <kth/domain.hpp>
#include <kth/infrastructure/handlers.hpp>

#include <asio/any_io_executor.hpp>

namespace kth::blockchain {

// Forward declaration
struct block_chain;

/// This class is NOT thread safe.
struct KB_API validate_transaction {
    using executor_type = ::asio::any_io_executor;

    validate_transaction(executor_type executor, size_t threads, block_chain const& chain, settings const& settings);

    void start();
    void stop();

    /// Checks that are independent of chain state.
    [[nodiscard]]
    code check(domain::chain::transaction const& tx) const;

    /// Populates the previous outputs of `tx` and runs the checks that depend
    /// on them and on `state`, the chain state of the next block. Called by
    /// the one task that sequences transactions, never concurrently.
    [[nodiscard]]
    code accept(domain::chain::transaction const& tx, domain::chain::chain_state const& state) const;

    /// Local Knuth policy, called only after consensus validation succeeds.
    [[nodiscard]]
    code check_standardness(transaction_const_ptr const& tx) const;

    /// Script validation of one input whose previous output accept() already
    /// populated; on success yields the input's sigchecks (BCH). Inputs are
    /// independent, so several tasks may verify inputs of one transaction at
    /// the same time.
    [[nodiscard]]
    std::expected<size_t, code> connect_input(domain::chain::transaction const& tx, size_t input_index, domain::script_flags_t flags) const;

protected:
    inline
    bool stopped() const {
        return stopped_;
    }

private:
    // These are thread safe.
    std::atomic<bool> stopped_;
    bool const retarget_;
    bool const require_standard_;
#if defined(KTH_CURRENCY_BCH)
    domain::policy::transaction_standardness_parameters standardness_;
#endif

    // Caller must not invoke accept concurrently.
    populate_transaction transaction_populator_;
};

} // namespace kth::blockchain

#endif
