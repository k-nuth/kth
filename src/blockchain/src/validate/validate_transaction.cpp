// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/blockchain/validate/validate_transaction.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <utility>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/blockchain/pools/branch.hpp>
#include <kth/blockchain/settings.hpp>
#include <kth/blockchain/validate/validate_input.hpp>
#include <kth/domain.hpp>
#include <kth/domain/multi_crypto_support.hpp>

namespace kth::blockchain {

using namespace kd::chain;
using namespace kd::machine;
using kd::script_flags_t;

#define NAME "validate_transaction"

// Database access is limited to: populator:
// spend: { spender }
// transaction: { exists, height, output }


validate_transaction::validate_transaction(executor_type executor, size_t threads, block_chain const& chain, settings const& settings)
  : stopped_(true),
    retarget_(settings.retarget),
    require_standard_( ! settings.accept_non_standard_transactions),
#if defined(KTH_CURRENCY_BCH)
    standardness_(settings.standardness),
#endif
    transaction_populator_(std::move(executor), threads, chain)
{
#if defined(KTH_CURRENCY_BCH)
    standardness_.minimum_output_value = std::max(standardness_.minimum_output_value,
                                                 settings.minimum_output_satoshis);
#endif
}

// Start/stop sequences.
//-----------------------------------------------------------------------------

void validate_transaction::start()
{
    stopped_ = false;
}

void validate_transaction::stop()
{
    stopped_ = true;
}

// Check.
//-----------------------------------------------------------------------------
// These checks are context free.

code validate_transaction::check(domain::chain::transaction const& tx) const {
#if defined(KTH_CURRENCY_BCH)
    return tx.check(max_tx_size, true, retarget_);
#else
    return tx.check(static_absolute_max_block_size(), true, retarget_);
#endif
}

code validate_transaction::check_standardness(transaction_const_ptr const& tx) const {
#if defined(KTH_CURRENCY_BCH)
    if (require_standard_) {
        return domain::policy::check_transaction_standardness(*tx, standardness_);
    }
#endif
    return error::success;
}

// Accept sequence.
//-----------------------------------------------------------------------------
// These checks require chain and tx state (net height and enabled forks).

code validate_transaction::accept(domain::chain::transaction const& tx, domain::chain::chain_state const& state) const {
    auto const populate_ec = transaction_populator_.populate(tx, state);

    if (stopped()) {
        return error::service_stopped;
    }

    if (populate_ec) {
        return populate_ec;
    }

    // Run contextual tx checks.
    auto const ec = tx.accept(
#if defined(KTH_CURRENCY_BCH)
        state.ticks(),
#endif
        state.enabled_flags(),
        state.height(),
        state.median_time_past(),
        state.is_lobachevski_enabled()
            ? state.dynamic_max_block_sigops()
            : static_max_block_sigops(state.network()),
        state.is_under_checkpoint(),
        true /*transaction_pool*/,
        false /*duplicate: a confirmed duplicate is not looked for*/
    );
    if (ec) return ec;
#if defined(KTH_CURRENCY_BCH)
    return tx.validate_token_birth(state.enabled_flags(), state.network());
#else
    return error::success;
#endif
}

// Connect sequence.
//-----------------------------------------------------------------------------
// These checks require chain state, block state and perform script validation.

std::expected<size_t, code> validate_transaction::connect_input(domain::chain::transaction const& tx, size_t input_index, script_flags_t flags) const {
    if (stopped()) {
        return std::unexpected(error::service_stopped);
    }

    auto const& prevout = tx.inputs()[input_index].previous_output();

    if ( ! prevout.validation.cache.is_valid()) {
        return std::unexpected(error::missing_previous_output);
    }

    auto const res = validate_input::verify_script(tx, uint32_t(input_index), flags);
    if (res.first != error::success) {
        return std::unexpected(res.first);
    }

    return size_t(res.second);
}

} // namespace kth::blockchain
