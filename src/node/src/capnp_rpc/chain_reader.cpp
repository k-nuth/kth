// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/capnp_rpc/reader.hpp>

#include <algorithm>
#include <cstring>
#include <utility>

#include <asio/co_spawn.hpp>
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

static_assert(std::is_same_v<std::shared_ptr<domain::message::transaction const>, transaction_const_ptr>,
    "to_transaction_data must take the pointer type fetch_transaction returns");

} // namespace

transaction_data to_transaction_data(
    std::tuple<std::shared_ptr<domain::message::transaction const>, size_t, size_t> const& confirmed) {
    auto const& [tx, index, height] = confirmed;   // (transaction, index, height)
    return transaction_data{to_data_chunk(*tx, /*wire*/ true),
        transaction_data::confirmed_position{height, index}};
}

chain_reader::chain_reader(blockchain::block_chain& chain, rpc_settings const& settings)
    : chain_(chain)
    , jobs_(settings.gbt_cache_size, settings.gbt_store_time) {}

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
    auto const& selection = work->tmpl.selection;
    auto depends = rpc::template_depends(selection.txs);
    full_template answer{to_next_block(*work), {}};
    answer.transactions.reserve(selection.txs.size());
    for (size_t i = 0; i < selection.txs.size(); ++i) {
        domain::chain::transaction const& tx = *selection.txs[i];
        template_transaction out{to_data_chunk(tx, /*wire*/ true), tx.hash(),
            std::vector<uint64_t>(depends[i].begin(), depends[i].end()), 0, 0};
        if (i < selection.policy.size()) {
            out.fee = selection.policy[i].fee;
            out.sigchecks = selection.policy[i].sigchecks;
        }
        answer.transactions.push_back(std::move(out));
    }
    co_return answer;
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

} // namespace kth::node::capnp_rpc
