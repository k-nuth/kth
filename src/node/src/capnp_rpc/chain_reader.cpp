// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/capnp_rpc/reader.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <stop_token>
#include <utility>

#include <boost/unordered/unordered_flat_map.hpp>

#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/error.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/infrastructure/error.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/domain/chain/compact.hpp>
#include <kth/node/mining/block_submit.hpp>
#include <kth/node/rpc/mining_work.hpp>
#include <kth/node/rpc/tx_submission.hpp>

namespace kth::node::capnp_rpc {

namespace {

failure from_code(kth::code const& ec) {
    if (ec == error::not_found) {
        return {status::not_found, "not found"};
    }
    if (ec == error::service_stopped) {
        return {status::unavailable, "node is stopping"};
    }
    return {status::internal, ec.message()};
}

using flat_read = std::expected<std::vector<data_chunk>, database::result_code>;

// Runs on the chain's own worker pool. Everything it touches is passed by value
// or is the chain, which outlives the (suspended) caller that awaits it.
::asio::awaitable<flat_read> read_block_file(blockchain::block_chain& chain, uint32_t height) {
    co_return chain.fetch_blocks_raw(height, height);
}

// A submission the mempool does not hold, in this API's terms.
failure from_submission(rpc::tx_submit_failure const& failed) {
    switch (failed.kind) {
        case rpc::tx_submit_error::unanswered:
            return {status::unavailable, failed.reason};
        case rpc::tx_submit_error::chain_unreadable:
            return {status::internal, failed.reason};
        case rpc::tx_submit_error::missing_inputs:
            return {status::missing_inputs, failed.reason};
        case rpc::tx_submit_error::in_chain:
            return {status::already_in_chain, failed.reason};
        case rpc::tx_submit_error::pool_conflict:
            return {status::mempool_conflict, failed.reason};
        case rpc::tx_submit_error::rejected:
            return {status::rejected, failed.reason};
    }
    return {status::internal, failed.reason};
}

failure from_mining(rpc::mining_failure const& failed) {
    switch (failed.kind) {
        case rpc::mining_error::unavailable:
        case rpc::mining_error::transition:
            return {status::unavailable, failed.reason};
        case rpc::mining_error::internal:
            return {status::internal, failed.reason};
    }
    return {status::internal, failed.reason};
}

failure from_block_submission(rpc::block_submit_failure const& failed) {
    switch (failed.kind) {
        case rpc::block_submit_error::stopping:
            return {status::unavailable, failed.reason};
        case rpc::block_submit_error::unanswered:
            return {status::internal, failed.reason};
    }
    return {status::internal, failed.reason};
}

block_verdict to_verdict(rpc::block_verdict verdict) {
    switch (verdict) {
        case rpc::block_verdict::accepted: return block_verdict::accepted;
        case rpc::block_verdict::duplicate: return block_verdict::duplicate;
        case rpc::block_verdict::duplicate_invalid: return block_verdict::duplicate_invalid;
        case rpc::block_verdict::duplicate_inconclusive: return block_verdict::duplicate_inconclusive;
        case rpc::block_verdict::inconclusive: return block_verdict::inconclusive;
        case rpc::block_verdict::rejected: break;
    }
    return block_verdict::rejected;
}

next_block to_next_block(rpc::block_work const& work) {
    auto const& tmpl = work.tmpl;
    // from_compact only fails on an overflowing encoding, which a
    // chain-produced nBits never is; the target is then all zeros.
    hash_digest target{};
    if (auto const expanded = domain::chain::compact::from_compact(tmpl.bits)) {
        target = to_hash_digest(expanded->big());
    }
    return next_block{tmpl.version, tmpl.previous_block_hash, tmpl.height, tmpl.bits, target,
        tmpl.min_time, tmpl.current_time, tmpl.coinbase_value, tmpl.size_limit,
        tmpl.sigchecks_limit, work.progress};
}

std::vector<template_transaction> to_template_transactions(blockchain::block_template const& selection) {
    auto depends = rpc::template_depends(selection.txs);
    std::vector<template_transaction> out;
    out.reserve(selection.txs.size());
    for (size_t i = 0; i < selection.txs.size(); ++i) {
        domain::chain::transaction const& tx = *selection.txs[i];
        template_transaction entry{to_data_chunk(tx, /*wire*/ true), tx.hash(),
            std::vector<uint64_t>(depends[i].begin(), depends[i].end()), 0, 0};
        if (i < selection.policy.size()) {
            entry.fee = selection.policy[i].fee;
            entry.sigchecks = selection.policy[i].sigchecks;
        }
        out.push_back(std::move(entry));
    }
    return out;
}

static_assert(std::is_same_v<std::shared_ptr<domain::message::transaction const>, transaction_const_ptr>,
    "to_transaction_data must take the pointer type fetch_transaction returns");

} // namespace

transaction_data to_transaction_data(
    std::tuple<std::shared_ptr<domain::message::transaction const>, size_t, size_t> const& confirmed) {
    auto const& [tx, index, height] = confirmed;   // (transaction, index, height)
    return transaction_data{to_data_chunk(*tx, /*wire*/ true),
        transaction_data::confirmed_position{height, index}};
}

struct held_template {
    rpc::block_work work;
    hash_list merkle_branch;
};

struct chain_reader::held_store {
    uint64_t next_id{1};
    boost::unordered_flat_map<uint64_t, held_template> templates;

    created_template store(rpc::block_work work) {
        auto const id = next_id++;
        auto header = to_next_block(work);
        auto branch = mining::coinbase_merkle_branch(work.tmpl.selection.txs);
        templates.emplace(id, held_template{std::move(work), branch});
        return created_template{id, std::move(header), std::move(branch)};
    }
};

chain_reader::chain_reader(blockchain::block_chain& chain, rpc_settings const& settings)
    : chain_(chain)
    , jobs_(settings.gbt_cache_size, settings.gbt_store_time)
    , held_(std::make_unique<held_store>()) {}

chain_reader::~chain_reader() = default;

// The reader runs on the network's pool, so it reads only what the chain makes
// safe from any thread: the published chain view, the header index and the
// fetch_* queries, never the get_* readers. A submission enters the chain where
// every transaction from outside the node does: block_chain::submit_transaction.

namespace {

// Whether `hash` is the active chain's block at `height`.
bool active_at(blockchain::block_chain const& chain, size_t height, hash_digest const& hash) {
    auto const& headers = chain.headers();
    auto const index = headers.active_at(int32_t(height));
    return index != headers.null_index && headers.get_hash(index) == hash;
}

} // namespace

::asio::awaitable<result<chain_info>> chain_reader::get_chain_info() {
    // One publication: the connected tip's height and hash read together.
    auto const view = chain_.chain_view();
    if ( ! view) {
        co_return std::unexpected(failure{status::unavailable, "the chain has not published a tip yet"});
    }
    auto const block_height = uint64_t(view->connected_tip_height);
    auto const headers = chain_.headers().active_tip_height();
    co_return chain_info{block_height, std::max(block_height, uint64_t(std::max(headers, 0))),
        view->tip_hash};
}

::asio::awaitable<result<block_data>> chain_reader::get_block(hash_digest const& hash) {
    // The by-hash block fetch of the chain is not backed by the flat-file block
    // store (the block store is addressed by height), so resolve the height and
    // read the stored wire bytes of that height instead.
    auto const known = co_await chain_.fetch_block_height(hash);
    if ( ! known) {
        co_return std::unexpected(from_code(known.error()));
    }
    auto const height = *known;

    // Only validated, connected blocks of the active chain are served: a header
    // above the connected tip has no validated body, and a header on a side
    // branch shares its height with an active block.
    auto const view = chain_.chain_view();
    if ( ! view) {
        co_return std::unexpected(failure{status::unavailable, "the chain has not published a tip yet"});
    }
    if (height > view->connected_tip_height) {
        co_return std::unexpected(failure{status::not_found,
            "block is not part of the connected chain"});
    }
    if ( ! active_at(chain_, height, hash)) {
        co_return std::unexpected(failure{status::not_found, "block is on a side branch"});
    }

    // The flat-file read is blocking disk I/O: run it on the chain's worker pool
    // and suspend this strand meanwhile. The await is the ownership: this frame
    // (and with it the hash and chain reference) cannot be destroyed or resumed
    // until the pool task has finished, even if the operation is cancelled.
    auto raw = co_await ::asio::co_spawn(chain_.thread_pool().get_executor(),
        read_block_file(chain_, uint32_t(height)), ::asio::use_awaitable);
    if ( ! raw) {
        if (chain_.stopped()) {
            co_return std::unexpected(failure{status::unavailable, "node is stopping"});
        }
        if (raw.error() == database::result_code::key_not_found) {
            co_return std::unexpected(failure{status::not_found, "block data not stored"});
        }
        co_return std::unexpected(failure{status::internal, "block read failed"});
    }
    if (raw->size() != 1 || raw->front().size() < 80) {
        co_return std::unexpected(failure{status::internal, "block read failed"});
    }

    // Back on the owner strand. The height was resolved before the read, and a
    // reorganization can have replaced that height meanwhile: the bytes must be
    // the requested block, and it must still be the active one. Otherwise a
    // different block would be returned under the requested hash.
    auto const& wire = raw->front();
    if (bitcoin_hash(byte_span{wire.data(), 80}) != hash) {
        co_return std::unexpected(failure{status::not_found, "block changed during read"});
    }
    if ( ! active_at(chain_, height, hash)) {
        if (chain_.stopped()) {
            co_return std::unexpected(failure{status::unavailable, "node is stopping"});
        }
        co_return std::unexpected(failure{status::not_found, "block left the active chain during read"});
    }
    co_return block_data{height, std::move(raw->front())};
}

::asio::awaitable<result<transaction_data>> chain_reader::get_transaction(hash_digest const& hash) {
    // Confirmed first: the node has no transaction index yet (issue #491), so
    // this reports not_found today and starts answering when the index lands.
    auto const confirmed = co_await chain_.fetch_transaction(hash, /*require_confirmed*/ true);
    if (confirmed) {
        co_return to_transaction_data(*confirmed);
    }
    if (confirmed.error() != error::not_found) {
        co_return std::unexpected(from_code(confirmed.error()));
    }

    auto const pooled = co_await chain_.fetch_unconfirmed_transaction(hash);
    if ( ! pooled) {
        co_return std::unexpected(from_code(pooled.error()));
    }
    co_return transaction_data{to_data_chunk(**pooled, /*wire*/ true), std::nullopt};
}

::asio::awaitable<result<submitted_transaction>> chain_reader::submit_transaction(data_chunk const& wire) {
    auto tx = rpc::decode_transaction(wire);
    if ( ! tx) {
        co_return std::unexpected(failure{status::invalid_argument,
            "wire is not exactly one serialized transaction"});
    }
    auto const pooled = std::make_shared<domain::message::transaction const>(std::move(*tx));
    auto const submitted = co_await rpc::submit_transaction(chain_, pooled);
    if ( ! submitted) {
        co_return std::unexpected(from_submission(submitted.error()));
    }
    co_return submitted_transaction{pooled->hash()};
}

::asio::awaitable<result<full_template>> chain_reader::get_block_template() {
    auto const work = co_await rpc::fetch_block_work(chain_);
    if ( ! work) {
        co_return std::unexpected(from_mining(work.error()));
    }
    co_return full_template{to_next_block(*work), to_template_transactions(work->tmpl.selection)};
}

::asio::awaitable<result<light_template>> chain_reader::get_block_template_light() {
    auto light = co_await rpc::fetch_light_block_work(chain_, jobs_);
    if ( ! light) {
        co_return std::unexpected(from_mining(light.error()));
    }
    co_return light_template{to_next_block(light->work), std::move(light->job_id),
        mining::coinbase_merkle_branch(light->work.tmpl.selection.txs)};
}

::asio::awaitable<result<submitted_block>> chain_reader::submit_block(data_chunk const& wire) {
    auto decoded = rpc::decode_block(wire);
    if ( ! decoded) {
        co_return std::unexpected(failure{status::invalid_argument,
            decoded.error() == rpc::block_decode_error::undecodable
                ? "wire is not exactly one serialized block"
                : "wire does not start with a coinbase"});
    }
    auto const block = std::make_shared<domain::message::block const>(std::move(*decoded));
    auto const outcome = co_await rpc::submit_mined_block(chain_, block);
    if ( ! outcome) {
        co_return std::unexpected(from_block_submission(outcome.error()));
    }
    co_return submitted_block{block->hash(), to_verdict(outcome->verdict), outcome->reason};
}

::asio::awaitable<result<submitted_block>> chain_reader::submit_block_light(data_chunk const& wire,
        std::string const& job_id) {
    auto const solved = rpc::decode_light_block(wire);
    if ( ! solved) {
        co_return std::unexpected(failure{status::invalid_argument,
            "wire is not a serialized block with a coinbase"});
    }
    auto assembled = rpc::assemble_light_block(*solved, jobs_, job_id);
    if ( ! assembled) {
        co_return std::unexpected(failure{status::not_found, "job_id not found or expired"});
    }
    auto const block = std::make_shared<domain::message::block const>(std::move(*assembled));
    auto const outcome = co_await rpc::submit_mined_block(chain_, block);
    if ( ! outcome) {
        co_return std::unexpected(from_block_submission(outcome.error()));
    }
    co_return submitted_block{block->hash(), to_verdict(outcome->verdict), outcome->reason};
}

::asio::awaitable<result<created_template>> chain_reader::create_new_block() {
    auto work = co_await rpc::fetch_block_work(chain_);
    if ( ! work) {
        co_return std::unexpected(from_mining(work.error()));
    }
    co_return held_->store(std::move(*work));
}

::asio::awaitable<result<template_transactions>> chain_reader::get_template_transactions(
    uint64_t template_id) {
    auto const it = held_->templates.find(template_id);
    if (it == held_->templates.end()) {
        co_return std::unexpected(failure{status::not_found, "template not found or released"});
    }
    co_return template_transactions{to_template_transactions(it->second.work.tmpl.selection)};
}

::asio::awaitable<result<wait_next_outcome>> chain_reader::wait_next_template(
    uint64_t template_id, wait_next_options const& options, mining::work_bell* bell) {
    auto const it = held_->templates.find(template_id);
    if (it == held_->templates.end()) {
        co_return std::unexpected(failure{status::not_found, "template not found or released"});
    }
    auto const prev_tip = it->second.work.tmpl.previous_block_hash;
    auto const prev_gen = it->second.work.tmpl.mempool_generation;
    auto const prev_fees = it->second.work.tmpl.selection.total_fees;

    using steady_clock = std::chrono::steady_clock;
    constexpr uint64_t max_wait_ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::hours(24) * 365).count());
    auto const start = steady_clock::now();
    bool const has_timeout = options.timeout_ms != 0;
    auto const timeout_deadline = has_timeout
        ? start + std::chrono::milliseconds(std::min(options.timeout_ms, max_wait_ms))
        : steady_clock::time_point::max();
    bool const tip_only = options.fee_threshold == std::numeric_limits<uint64_t>::max();
    auto const mempool_deadline = tip_only
        ? steady_clock::time_point::max()
        : start + std::chrono::milliseconds(std::min(options.min_mempool_wait_ms, max_wait_ms));
    uint64_t checked_gen = prev_gen;

    auto const executor = co_await ::asio::this_coro::executor;
    mining::doorbell silent{1};

    for (;;) {
        // Watch before reading so a change racing the check closes this doorbell.
        auto const watching = bell != nullptr ? bell->watch() : std::shared_ptr<mining::doorbell>{};
        // Set when a template could not be built because a block is being
        // connected: the ring that ends the connection follows, so wait for it.
        bool connecting = false;
        auto const view = chain_.chain_view();
        if ( ! view || view->tip_hash != prev_tip) {
            auto fresh = co_await rpc::fetch_block_work(chain_);
            if (fresh) {
                co_return wait_next_outcome{held_->store(std::move(*fresh))};
            }
            if (fresh.error().kind != rpc::mining_error::transition) {
                co_return std::unexpected(from_mining(fresh.error()));
            }
            connecting = true;
        }

        auto const cur_gen = chain_.mempool_ref().generation();
        auto const now = steady_clock::now();
        if ( ! connecting && ! tip_only && now >= mempool_deadline && cur_gen != checked_gen) {
            auto fresh = co_await rpc::fetch_block_work(chain_, checked_gen);
            if (fresh) {
                auto const tip_after = chain_.chain_view();
                if ( ! tip_after || tip_after->tip_hash != prev_tip ||
                    fresh->tmpl.previous_block_hash != prev_tip) {
                    co_return wait_next_outcome{held_->store(std::move(*fresh))};
                }
                auto const new_fees = fresh->tmpl.selection.total_fees;
                auto const fee_gain = new_fees > prev_fees ? (new_fees - prev_fees) : uint64_t{0};
                if (options.fee_threshold == 0 || fee_gain >= options.fee_threshold) {
                    co_return wait_next_outcome{held_->store(std::move(*fresh))};
                }
                // The generation these fees were read at. A cached selection
                // can be older than cur_gen, and the changes after it are
                // still to be checked.
                checked_gen = fresh->tmpl.mempool_generation;
                if (has_timeout && steady_clock::now() >= timeout_deadline) {
                    co_return wait_next_outcome{std::nullopt};
                }
                continue;
            }
            if (fresh.error().kind != rpc::mining_error::transition) {
                co_return std::unexpected(from_mining(fresh.error()));
            }
            connecting = true;
        }

        if (has_timeout && now >= timeout_deadline) {
            co_return wait_next_outcome{std::nullopt};
        }

        auto until = timeout_deadline;
        if ( ! tip_only && cur_gen != checked_gen && now < mempool_deadline) {
            until = std::min(until, mempool_deadline);
        }

        auto completion = co_await ::asio::experimental::make_select(
            ::asio::experimental::receive(watching ? *watching : silent),
            ::asio::experimental::after(until)
        ).async_wait(executor, ::asio::experimental::channel_select_options{},
            std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto const& [ec, selected] = completion;
        if (ec == ::asio::error::operation_aborted) {
            co_return std::unexpected(failure{status::unavailable, "cancelled"});
        }
    }
}

::asio::awaitable<result<submitted_block>> chain_reader::submit_solution(
    uint64_t template_id, solution_submission const& solution) {
    auto const it = held_->templates.find(template_id);
    if (it == held_->templates.end()) {
        co_return std::unexpected(failure{status::not_found, "template not found or released"});
    }
    // Copy before any co_await: releasing this capability concurrently could
    // erase the entry while the submission awaits admission.
    auto const previous_block_hash = it->second.work.tmpl.previous_block_hash;
    auto const bits = it->second.work.tmpl.bits;
    auto const branch = it->second.merkle_branch;
    auto const txs = it->second.work.tmpl.selection.txs;

    auto assembled = rpc::assemble_solution(previous_block_hash, bits, branch, txs,
        solution.version, solution.timestamp, solution.nonce, solution.coinbase);
    if ( ! assembled) {
        co_return std::unexpected(failure{status::invalid_argument,
            assembled.error() == rpc::solution_decode_error::undecodable
                ? "coinbase is not exactly one serialized transaction"
                : "coinbase is not a valid coinbase transaction"});
    }
    auto const block = std::make_shared<domain::message::block const>(std::move(*assembled));
    auto const outcome = co_await rpc::submit_mined_block(chain_, block);
    if ( ! outcome) {
        co_return std::unexpected(from_block_submission(outcome.error()));
    }
    co_return submitted_block{block->hash(), to_verdict(outcome->verdict), outcome->reason};
}

void chain_reader::release_template(uint64_t template_id) {
    held_->templates.erase(template_id);
}

} // namespace kth::node::capnp_rpc
