// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/rpc/mining_work.hpp>

#include <string_view>
#include <utility>

#include <boost/unordered/unordered_flat_map.hpp>
#include <fmt/format.h>

#include <kth/blockchain/pools/mempool.hpp>
#include <kth/infrastructure/error.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/node/mining/block_submit.hpp>
#include <kth/node/rpc/tx_submission.hpp>

namespace kth::node::rpc {

namespace {

mining_failure from_code(code const& ec) {
    if (ec == error::transition_in_progress) {
        return {mining_error::transition, ec.message()};
    }
    auto const not_yet = ec == error::service_stopped || ec == error::node_behind ||
        ec == error::node_stale;
    return {not_yet ? mining_error::unavailable : mining_error::internal, ec.message()};
}


// Translate only information supplied by admission. Some KTH codes combine
// multiple BCHN rejection reasons; those cannot be reconstructed at the RPC
// boundary and use BIP22's generic "rejected" instead of a KTH diagnostic.
std::optional<std::string> bip22_reject_reason(code const& ec, uint32_t version) {
    static constexpr std::pair<error::error_code_t, std::string_view> reasons[]{
        {error::invalid_proof_of_work, "high-hash"},
        {error::futuristic_timestamp, "time-too-new"},
        {error::checkpoints_failed, "bad-fork-prior-to-checkpoint"},
        {error::incorrect_proof_of_work, "bad-diffbits"},
        {error::timestamp_too_early, "time-too-old"},
        {error::orphan_block, "prev-blk-not-found"},
        {error::store_block_missing_parent, "prev-blk-not-found"},
        {error::invalid_previous_block, "bad-prevblk"},
        {error::block_size_limit, "bad-blk-length"},
        {error::empty_block, "bad-cb-missing"},
        {error::first_not_coinbase, "bad-cb-missing"},
        {error::extra_coinbases, "bad-tx-coinbase"},
        {error::internal_duplicate, "bad-txns-duplicate"},
        {error::block_internal_double_spend, "bad-txns-inputs-missingorspent"},
        {error::merkle_mismatch, "bad-txnmrklroot"},
        {error::block_non_final, "bad-txns-nonfinal"},
        {error::coinbase_height_mismatch, "bad-cb-height"},
        {error::coinbase_value_limit, "bad-cb-amount"},
        {error::previous_output_null, "bad-txns-prevout-null"},
        {error::invalid_coinbase_script_size, "bad-cb-length"},
        {error::coinbase_transaction, "bad-tx-coinbase"},
        {error::transaction_internal_double_spend, "bad-txns-inputs-duplicate"},
        {error::transaction_size_limit, "bad-txns-oversize"},
        {error::transaction_non_final, "bad-txns-nonfinal"},
        {error::unspent_duplicate, "bad-txns-BIP30"},
        {error::missing_previous_output, "bad-txns-inputs-missingorspent"},
        {error::double_spend, "bad-txns-inputs-missingorspent"},
        {error::coinbase_maturity, "bad-txns-premature-spend-of-coinbase"},
        {error::spend_exceeds_value, "bad-txns-in-belowout"},
        {error::sequence_locked, "bad-txns-nonfinal"},
        {error::invalid_tx_version, "bad-txns-version"},
        {error::transaction_version_out_of_range, "bad-txns-version"},
        {error::empty_transaction, "rejected"},
        {error::spend_overflow, "rejected"},
        {error::premature_validation, "rejected"},
        {error::finalized_header_violation, "rejected"},
#if defined(KTH_CURRENCY_BCH)
        {error::non_canonical_ordered, "tx-ordering"},
        {error::invalid_bitfield, "bad-txns-token-bad-bitfield"},
        {error::token_amount_negative, "bad-txns-token-amount-negative"},
        {error::token_fungible_only_amount_zero, "bad-txns-token-non-nft-amount-zero"},
        {error::token_amount_bitfield_mismatch, "bad-txns-token-amount-bitfield-mismatch"},
        {error::token_commitment_bitfield_mismatch, "bad-txns-token-commitment-bitfield-mismatch"},
        {error::token_fungible_with_commitment, "bad-txns-token-fungible-with-commitment"},
        {error::token_commitment_oversized, "bad-txns-token-commitment-oversized"},
        {error::token_coinbase_has_tokens, "bad-txns-coinbase-has-tokens"},
        {error::token_unparseable_output, "bad-txns-vout-tokenprefix"},
        {error::token_unparseable_input, "bad-txns-vin-tokenprefix"},
        {error::token_input_created_pre_activation, "bad-txns-vin-token-created-pre-activation"},
        {error::token_inputs_missing_or_spent, "bad-txns-inputs-missingorspent"},
        {error::token_duplicate_genesis, "bad-txns-token-dupe-genesis"},
        {error::token_invalid_category, "bad-txns-token-invalid-category"},
        {error::token_fungible_insufficient, "bad-txns-token-in-belowout"},
        {error::token_nft_ex_nihilo, "bad-txns-token-nft-ex-nihilo"},
        {error::token_amount_overflow, "bad-txns-token-amount-overflow"},
        {error::token_pre_activation_input, "bad-txns-vin-tokenprefix-preactivation"},
#endif
    };
    if (ec == error::old_version_block) {
        return fmt::format("bad-version(0x{:08x})", version);
    }
    for (auto const& [value, reason] : reasons) {
        // Compare categories as well as values: system errors can have the same
        // numeric value as a consensus error.
        if (ec == value) {
            return std::string(reason);
        }
    }
    return std::nullopt;
}

block_outcome verdict(block_verdict kind, std::string reason) {
    return {kind, std::move(reason)};
}

} // namespace

#if defined(KTH_CURRENCY_BCH)
std::expected<chain_progress, std::string> block_progress_at(blockchain::block_chain const& chain,
        hash_digest const& hash, size_t height, blockchain::block_chain::chain_view_ptr const& captured) {
    auto const progress = chain.get_block_progress(hash, captured ? captured : chain.chain_view());
    if ( ! progress) {
        return std::unexpected(progress.error().message());
    }
    if (height == progress->height) {
        return chain_progress{progress->ticks, progress->target_time, progress->next_target_time};
    }
    if (height == progress->height + 1) {
        return chain_progress{progress->ticks + progress->next_target_time,
            progress->next_target_time, progress->next_target_time};
    }
    return std::unexpected(std::string("block progress height mismatch"));
}
#endif

::asio::awaitable<std::expected<block_work, mining_failure>>
fetch_block_work(blockchain::block_chain const& chain, std::optional<uint64_t> after_generation) {
    auto tmpl = co_await chain.fetch_mining_template(
        blockchain::default_coinbase_reserve_size, std::nullopt, after_generation);
    if ( ! tmpl) {
        co_return std::unexpected(from_code(tmpl.error()));
    }
#if defined(KTH_CURRENCY_BCH)
    // The template's parent fixes its branch even if the active tip changes.
    auto const progress = block_progress_at(chain, tmpl->previous_block_hash, tmpl->height);
    if ( ! progress) {
        co_return std::unexpected(mining_failure{mining_error::internal, progress.error()});
    }
    co_return block_work{std::move(*tmpl), *progress};
#else
    co_return block_work{std::move(*tmpl), std::nullopt};
#endif
}

::asio::awaitable<std::expected<light_block_work, mining_failure>>
fetch_light_block_work(blockchain::block_chain const& chain, mining::job_store& jobs) {
    auto work = co_await fetch_block_work(chain);
    if ( ! work) {
        co_return std::unexpected(work.error());
    }
    auto job_id = jobs.add(work->tmpl.selection.txs);
    co_return light_block_work{std::move(*work), std::move(job_id)};
}

std::vector<std::vector<size_t>> template_depends(std::vector<transaction_const_ptr> const& txs) {
    boost::unordered_flat_map<hash_digest, size_t> position;
    position.reserve(txs.size());
    // One generation mark per possible parent, reused for every transaction.
    // No per-input scan or per-transaction clearing of the whole table.
    std::vector<size_t> last_dependency(txs.size(), txs.size());
    std::vector<std::vector<size_t>> depends(txs.size());
    for (size_t i = 0; i < txs.size(); ++i) {
        domain::chain::transaction const& tx = *txs[i];
        for (auto const& input : tx.inputs()) {
            auto const it = position.find(input.previous_output().hash());
            if (it != position.end() && last_dependency[it->second - 1] != i) {
                last_dependency[it->second - 1] = i;
                depends[i].push_back(it->second);
            }
        }
        position.emplace(tx.hash(), i + 1);
    }
    return depends;
}

std::expected<domain::message::block, block_decode_error> decode_block(byte_span wire) {
    byte_reader reader(wire);
    auto block = domain::message::block::from_data(reader, 0u);
    if ( ! block || reader.remaining_size() != 0) {
        return std::unexpected(block_decode_error::undecodable);
    }
    if (block->transactions().empty() || ! block->transactions().front().is_coinbase()) {
        return std::unexpected(block_decode_error::no_coinbase);
    }
    return std::move(*block);
}

std::optional<domain::message::block> decode_light_block(byte_span wire) {
    byte_reader reader(wire);
    auto block = domain::message::block::from_data(reader, 0u);
    if ( ! block || block->transactions().empty()) {
        return std::nullopt;
    }
    return std::move(*block);
}

std::optional<domain::message::block> assemble_light_block(domain::message::block const& solved,
        mining::job_store const& jobs, std::string const& job_id) {
    auto const job = jobs.get(job_id);
    if ( ! job) {
        return std::nullopt;
    }
    // The coinbase first, then the job's selection.
    return mining::assemble_block(solved.header(), solved.transactions().front(), *job);
}

std::expected<block_outcome, block_submit_failure> judge_block_submission(
        blockchain::block_submission_result const& result, uint32_t version) {
    auto const ec = result.error;
    if (ec == error::service_stopped) {
        return std::unexpected(block_submit_failure{block_submit_error::stopping, ec.message()});
    }
    if (ec == error::operation_failed || ec == error::file_system || ec == error::unknown) {
        return std::unexpected(block_submit_failure{block_submit_error::unanswered, ec.message()});
    }
    if (result.duplicate) {
        switch (result.validity) {
            case blockchain::block_validity::valid:
                return verdict(block_verdict::duplicate, "duplicate");
            case blockchain::block_validity::invalid:
                return verdict(block_verdict::duplicate_invalid, "duplicate-invalid");
            case blockchain::block_validity::unknown:
                break;
        }
        return verdict(block_verdict::duplicate_inconclusive, "duplicate-inconclusive");
    }
    if (ec == error::insufficient_work || ec == error::stale_chain) {
        return verdict(block_verdict::inconclusive, "inconclusive");
    }
    if ( ! ec) {
        if (result.validity == blockchain::block_validity::valid) {
            return verdict(block_verdict::accepted, "");
        }
        if (result.validity == blockchain::block_validity::invalid) {
            return verdict(block_verdict::rejected, "rejected");
        }
        return verdict(block_verdict::inconclusive, "inconclusive");
    }
    if (auto reason = bip22_reject_reason(ec, version)) {
        return verdict(block_verdict::rejected, std::move(*reason));
    }
    if (result.validity == blockchain::block_validity::invalid) {
        return verdict(block_verdict::rejected, "rejected");
    }
    return std::unexpected(block_submit_failure{block_submit_error::unanswered, ec.message()});
}

::asio::awaitable<std::expected<block_outcome, block_submit_failure>>
submit_mined_block(blockchain::block_chain& chain, block_const_ptr block) {
    auto const result = co_await chain.submit_block(block);
    co_return judge_block_submission(result, block->header().version());
}

work_change classify_work_change(
        work_snapshot const& previous, work_snapshot const& current) noexcept {
    if (current.tip != previous.tip) {
        return work_change::tip;
    }
    if (current.mempool_generation != previous.mempool_generation) {
        return work_change::mempool;
    }
    return work_change::none;
}

std::expected<work_snapshot, mining_failure> read_work_snapshot(
        blockchain::block_chain const& chain) {
    if (chain.stopped()) {
        return std::unexpected(mining_failure{mining_error::unavailable, "node is stopping"});
    }
    auto const view = chain.chain_view();
    if ( ! view) {
        return std::unexpected(mining_failure{mining_error::unavailable,
            "the chain has not published a tip yet"});
    }
    work_snapshot const snapshot{view->tip_hash, uint64_t(view->connected_tip_height),
        chain.mempool_ref().generation()};
    // Asked after the reads: a connection that began before them may have
    // changed the mempool already and not yet published its tip, and the ring
    // that ends it follows.
    if (chain.transition_in_progress()) {
        return std::unexpected(mining_failure{mining_error::transition,
            "a block is being connected"});
    }
    return snapshot;
}

std::expected<domain::message::block, solution_decode_error> assemble_solution(
        hash_digest const& previous_block_hash, uint32_t bits,
        hash_list const& merkle_branch, std::vector<transaction_const_ptr> const& job_txs,
        uint32_t version, uint32_t timestamp, uint32_t nonce, byte_span coinbase_wire) {
    auto tx = rpc::decode_transaction(coinbase_wire);
    if ( ! tx) {
        return std::unexpected(solution_decode_error::undecodable);
    }
    if ( ! tx->is_coinbase()) {
        return std::unexpected(solution_decode_error::not_coinbase);
    }
    auto const root = mining::coinbase_merkle_root(tx->hash(), merkle_branch);
    domain::chain::header const solved(version, previous_block_hash, root, timestamp, bits, nonce);
    return mining::assemble_block(solved, *tx, job_txs);
}

} // namespace kth::node::rpc
