// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/grpc_rpc/chain_handlers.hpp>

#include <algorithm>
#include <stop_token>
#include <string_view>

#include <asio/as_tuple.hpp>
#include <asio/deferred.hpp>
#include <asio/error.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/this_coro.hpp>
#include <fmt/format.h>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain/chain/compact.hpp>
#include <kth/node/mining/block_submit.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>
#include <kth/infrastructure/utility/data.hpp>

namespace kth::node::grpc_rpc {

namespace {

namespace v1 = ::kth::rpc::v1;

using reader_ptr = std::shared_ptr<chain_reader const>;

// The chain-facing halves. They run on the chain executor, take their inputs by
// value (they are coroutines: a reference parameter could dangle) and return
// plain data, so no chain object crosses back to the transport thread.
::asio::awaitable<result<chain_tip>> read_tip(reader_ptr reader) {
    co_return reader->tip();
}

::asio::awaitable<result<confirmed_block>> read_block(reader_ptr reader, hash_digest hash) {
    co_return co_await reader->block(hash);
}

::asio::awaitable<result<found_transaction>> read_transaction(reader_ptr reader, hash_digest hash) {
    co_return co_await reader->transaction(hash);
}

::asio::awaitable<result<hash_digest>> submit_to_mempool(reader_ptr reader, transaction_ptr tx) {
    co_return co_await reader->submit(std::move(tx));
}

::asio::awaitable<result<rpc::block_work>> read_block_template(reader_ptr reader) {
    co_return co_await reader->block_template();
}

::asio::awaitable<result<rpc::light_block_work>> read_light_template(reader_ptr reader) {
    co_return co_await reader->light_template();
}

::asio::awaitable<result<rpc::block_outcome>> submit_to_chain(reader_ptr reader, block_const_ptr block) {
    co_return co_await reader->submit_block(std::move(block));
}

::asio::awaitable<result<rpc::block_outcome>> submit_light_to_chain(reader_ptr reader,
        std::shared_ptr<domain::message::block const> solved, std::string job_id) {
    co_return co_await reader->submit_light(std::move(solved), std::move(job_id));
}

::asio::awaitable<std::expected<rpc::work_snapshot, rpc::mining_failure>>
read_work_snapshot(reader_ptr reader) {
    co_return reader->work_snapshot();
}

// Whether `bell` rang. False when the wait was aborted: the server is shutting
// down or the call ended.
::asio::awaitable<bool> rung(::asio::any_io_executor executor, mining::doorbell& bell) {
    auto const [ec, selected] = co_await ::asio::experimental::make_select(
        ::asio::experimental::receive(bell)
    ).async_wait(executor, ::asio::experimental::channel_select_options{},
        std::stop_token{}, ::asio::as_tuple(::asio::deferred));
    co_return ec != ::asio::error::operation_aborted && selected.index == 0;
}

bool connecting(std::expected<rpc::work_snapshot, rpc::mining_failure> const& snapshot) {
    return ! snapshot && snapshot.error().kind == rpc::mining_error::transition;
}

std::string as_bytes(hash_digest const& hash) {
    return std::string(reinterpret_cast<char const*>(hash.data()), hash.size());
}

byte_span as_span(std::string const& bytes) {
    return byte_span(reinterpret_cast<uint8_t const*>(bytes.data()), bytes.size());
}

// The template's header fields, limits and progress, in the API's terms.
void fill(v1::BlockTemplate& out, rpc::block_work const& work) {
    auto const& tmpl = work.tmpl;
    out.set_version(tmpl.version);
    out.set_previous_block_hash(as_bytes(tmpl.previous_block_hash));
    out.set_height(tmpl.height);
    out.set_bits(tmpl.bits);
    // from_compact only fails on an overflowing encoding, which a
    // chain-produced nBits never is; the target is then left empty.
    if (auto const target = domain::chain::compact::from_compact(tmpl.bits)) {
        out.set_target(as_bytes(to_hash_digest(target->big())));
    }
    out.set_min_time(tmpl.min_time);
    out.set_current_time(tmpl.current_time);
    out.set_coinbase_value(tmpl.coinbase_value);
    out.set_size_limit(tmpl.size_limit);
    out.set_sigchecks_limit(tmpl.sigchecks_limit);
    if (work.progress) {
        auto* progress = out.mutable_progress();
        progress->set_ticks(work.progress->ticks);
        progress->set_target_time(work.progress->target_time);
    }
}

void fill(v1::SubmitBlockResponse& out, rpc::block_outcome const& outcome, hash_digest const& hash) {
    out.set_verdict(to_proto(outcome.verdict));
    out.set_reason(outcome.reason);
    out.set_hash(as_bytes(hash));
}

v1::MiningWorkEvent make_work_event(rpc::work_snapshot const& snap, v1::MiningWorkChange change) {
    v1::MiningWorkEvent event;
    event.set_best_block_hash(as_bytes(snap.tip));
    event.set_block_height(snap.height);
    event.set_change(change);
    return event;
}

template <typename Awaitable>
auto on_chain(::asio::any_io_executor const& executor, Awaitable&& work) {
    return ::asio::co_spawn(executor, std::forward<Awaitable>(work), ::asio::use_awaitable);
}

} // namespace

::kth::rpc::v1::Network to_proto(domain::config::network selected) {
    // GCC takes `network` below for the type the using-declaration brings in, so
    // the parameter has another name.
    using domain::config::network;
    switch (selected) {
        case network::mainnet: return v1::NETWORK_MAINNET;
        case network::testnet: return v1::NETWORK_TESTNET3;
        case network::regtest: return v1::NETWORK_REGTEST;
#if defined(KTH_CURRENCY_BCH)
        case network::testnet4: return v1::NETWORK_TESTNET4;
        case network::scalenet: return v1::NETWORK_SCALENET;
        case network::chipnet: return v1::NETWORK_CHIPNET;
#endif
    }
    return v1::NETWORK_UNSPECIFIED;
}

rpc_status to_status(kth::code const& ec, std::string_view what) {
    auto message = std::string(what) + ": " + ec.message();
    if (ec == error::not_found) {
        return {status_code::not_found, std::move(message)};
    }
    if (ec == error::service_stopped) {
        return {status_code::unavailable, std::move(message)};
    }
    return {status_code::internal, std::move(message)};
}

rpc_status to_status(database::result_code code, std::string_view what) {
    auto message = std::string(what);
    if (code == database::result_code::key_not_found) {
        return {status_code::not_found, message + ": not found"};
    }
    return {status_code::internal, fmt::format("{}: storage error {}", message, int(code))};
}

rpc_status to_status(rpc::tx_submit_failure const& failed) {
    switch (failed.kind) {
        case rpc::tx_submit_error::unanswered:
            return {status_code::unavailable, failed.reason};
        case rpc::tx_submit_error::chain_unreadable:
            return {status_code::internal, failed.reason};
        case rpc::tx_submit_error::missing_inputs:
            return {status_code::not_found, "inputs missing or spent: " + failed.reason};
        case rpc::tx_submit_error::in_chain:
            return {status_code::already_exists, failed.reason};
        case rpc::tx_submit_error::pool_conflict:
            return {status_code::aborted, "conflicts with a transaction in the mempool: " + failed.reason};
        case rpc::tx_submit_error::rejected:
            return {status_code::failed_precondition, "rejected: " + failed.reason};
    }
    return {status_code::internal, failed.reason};
}

rpc_status to_status(rpc::mining_failure const& failed) {
    switch (failed.kind) {
        case rpc::mining_error::unavailable:
        case rpc::mining_error::transition:
            return {status_code::unavailable, failed.reason};
        case rpc::mining_error::internal:
            return {status_code::internal, failed.reason};
    }
    return {status_code::internal, failed.reason};
}

rpc_status to_status(rpc::block_submit_failure const& failed) {
    switch (failed.kind) {
        case rpc::block_submit_error::stopping:
            return {status_code::unavailable, failed.reason};
        case rpc::block_submit_error::unanswered:
            return {status_code::internal, failed.reason};
    }
    return {status_code::internal, failed.reason};
}

v1::BlockVerdict to_proto(rpc::block_verdict verdict) {
    switch (verdict) {
        case rpc::block_verdict::accepted: return v1::BLOCK_VERDICT_ACCEPTED;
        case rpc::block_verdict::duplicate: return v1::BLOCK_VERDICT_DUPLICATE;
        case rpc::block_verdict::duplicate_invalid: return v1::BLOCK_VERDICT_DUPLICATE_INVALID;
        case rpc::block_verdict::duplicate_inconclusive: return v1::BLOCK_VERDICT_DUPLICATE_INCONCLUSIVE;
        case rpc::block_verdict::inconclusive: return v1::BLOCK_VERDICT_INCONCLUSIVE;
        case rpc::block_verdict::rejected: return v1::BLOCK_VERDICT_REJECTED;
    }
    return v1::BLOCK_VERDICT_UNSPECIFIED;
}

v1::MiningWorkChange to_proto(rpc::work_change change) {
    switch (change) {
        case rpc::work_change::none: return v1::MINING_WORK_CHANGE_UNSPECIFIED;
        case rpc::work_change::tip: return v1::MINING_WORK_CHANGE_TIP;
        case rpc::work_change::mempool: return v1::MINING_WORK_CHANGE_MEMPOOL;
    }
    return v1::MINING_WORK_CHANGE_UNSPECIFIED;
}

result<hash_digest> to_hash(std::string const& bytes, std::string_view field) {
    hash_digest hash;
    if (bytes.size() != hash.size()) {
        return std::unexpected(rpc_status{status_code::invalid_argument,
            fmt::format("{} must be exactly 32 bytes (internal byte order), got {}", field, bytes.size())});
    }
    std::copy(bytes.begin(), bytes.end(), hash.begin());
    return hash;
}

chain_reader make_chain_reader(blockchain::block_chain& chain, mining::job_store& jobs,
    mining::doorbell* work_changes) {
    auto reader = make_chain_reader<blockchain::block_chain>(chain);
    reader.submit = [&chain](transaction_ptr tx) -> ::asio::awaitable<result<hash_digest>> {
        auto const submitted = co_await rpc::submit_transaction(chain, tx);
        if ( ! submitted) {
            co_return std::unexpected(to_status(submitted.error()));
        }
        co_return tx->hash();
    };
    reader.block_template = [&chain]() -> ::asio::awaitable<result<rpc::block_work>> {
        auto work = co_await rpc::fetch_block_work(chain);
        if ( ! work) {
            co_return std::unexpected(to_status(work.error()));
        }
        co_return std::move(*work);
    };
    reader.light_template = [&chain, &jobs]() -> ::asio::awaitable<result<rpc::light_block_work>> {
        auto light = co_await rpc::fetch_light_block_work(chain, jobs);
        if ( ! light) {
            co_return std::unexpected(to_status(light.error()));
        }
        co_return std::move(*light);
    };
    reader.submit_block = [&chain](block_const_ptr block) -> ::asio::awaitable<result<rpc::block_outcome>> {
        auto outcome = co_await rpc::submit_mined_block(chain, std::move(block));
        if ( ! outcome) {
            co_return std::unexpected(to_status(outcome.error()));
        }
        co_return std::move(*outcome);
    };
    reader.submit_light = [&chain, &jobs](std::shared_ptr<domain::message::block const> solved,
            std::string job_id) -> ::asio::awaitable<result<rpc::block_outcome>> {
        auto assembled = rpc::assemble_light_block(*solved, jobs, job_id);
        if ( ! assembled) {
            co_return std::unexpected(rpc_status{status_code::not_found,
                "job_id not found or expired"});
        }
        auto outcome = co_await rpc::submit_mined_block(chain,
            std::make_shared<domain::message::block const>(std::move(*assembled)));
        if ( ! outcome) {
            co_return std::unexpected(to_status(outcome.error()));
        }
        co_return std::move(*outcome);
    };
    reader.work_changes = work_changes;
    reader.work_snapshot = [&chain] {
        return rpc::read_work_snapshot(chain);
    };
    return reader;
}

handlers make_chain_handlers(chain_reader reader, v1::Network network,
    ::asio::any_io_executor chain_executor, size_t max_block_reads) {

    auto const shared = std::make_shared<chain_reader const>(std::move(reader));
    // Block bodies being read: counted on the transport's thread, where every
    // handler starts and resumes.
    auto const block_reads = std::make_shared<size_t>(0);
    handlers out;

    out.get_chain_info = [shared, network, chain_executor](v1::GetChainInfoRequest const&)
            -> ::asio::awaitable<result<v1::GetChainInfoResponse>> {
        auto const tip = co_await on_chain(chain_executor, read_tip(shared));
        if ( ! tip) {
            co_return std::unexpected(tip.error());
        }
        v1::GetChainInfoResponse response;
        response.set_network(network);
        response.set_block_height(tip->block_height);
        response.set_header_height(tip->header_height);
        response.set_best_block_hash(std::string(
            reinterpret_cast<char const*>(tip->best_block_hash.data()), tip->best_block_hash.size()));
        co_return response;
    };

    out.get_block = [shared, chain_executor, block_reads, max_block_reads](v1::GetBlockRequest const& request)
            -> ::asio::awaitable<result<v1::GetBlockResponse>> {
        auto const hash = to_hash(request.hash(), "hash");
        if ( ! hash) {
            co_return std::unexpected(hash.error());
        }
        // A body can be tens of megabytes, read from disk on the chain's pool,
        // which validation shares: only a few at once, whatever max_in_flight is.
        if (*block_reads >= max_block_reads) {
            co_return std::unexpected(rpc_status{status_code::resource_exhausted,
                "too many blocks are being read; retry later"});
        }
        ++*block_reads;
        struct release {
            size_t& count;
            ~release() { --count; }
        } const reading{*block_reads};
        auto const found = co_await on_chain(chain_executor, read_block(shared, *hash));
        if ( ! found) {
            co_return std::unexpected(found.error());
        }
        // The stored wire bytes, copied into the message on the transport thread so
        // a large block does not occupy the chain executor.
        v1::GetBlockResponse response;
        response.set_raw_block(std::string(
            reinterpret_cast<char const*>(found->raw->data()), found->raw->size()));
        response.set_height(found->height);
        co_return response;
    };

    out.get_transaction = [shared, chain_executor](v1::GetTransactionRequest const& request)
            -> ::asio::awaitable<result<v1::GetTransactionResponse>> {
        auto const hash = to_hash(request.hash(), "hash");
        if ( ! hash) {
            co_return std::unexpected(hash.error());
        }
        auto const found = co_await on_chain(chain_executor, read_transaction(shared, *hash));
        if ( ! found) {
            co_return std::unexpected(found.error());
        }
        auto const wire = to_data_chunk(
            static_cast<domain::chain::transaction const&>(*found->transaction), /*wire*/ true);
        v1::GetTransactionResponse response;
        response.set_raw_transaction(std::string(reinterpret_cast<char const*>(wire.data()), wire.size()));
        if (found->confirmed_at) {
            auto* confirmation = response.mutable_confirmation();
            confirmation->set_block_height(found->confirmed_at->first);
            confirmation->set_index_in_block(found->confirmed_at->second);
        }
        co_return response;
    };

    // The mining methods, offered only by a reader that has all four.
    if (shared->block_template && shared->light_template && shared->submit_block && shared->submit_light) {
        out.get_block_template = [shared, chain_executor](v1::GetBlockTemplateRequest const&)
                -> ::asio::awaitable<result<v1::GetBlockTemplateResponse>> {
            auto const work = co_await on_chain(chain_executor, read_block_template(shared));
            if ( ! work) {
                co_return std::unexpected(work.error());
            }
            // Serialized here, on the transport thread, so a full template does not
            // occupy the chain executor.
            v1::GetBlockTemplateResponse response;
            fill(*response.mutable_next_block(), *work);
            auto const& selection = work->tmpl.selection;
            auto const depends = rpc::template_depends(selection.txs);
            response.mutable_transactions()->Reserve(int(selection.txs.size()));
            for (size_t i = 0; i < selection.txs.size(); ++i) {
                domain::chain::transaction const& tx = *selection.txs[i];
                auto* out_tx = response.add_transactions();
                auto const wire = to_data_chunk(tx, /*wire*/ true);
                out_tx->set_raw_transaction(std::string(reinterpret_cast<char const*>(wire.data()), wire.size()));
                out_tx->set_hash(as_bytes(tx.hash()));
                for (auto const index : depends[i]) {
                    out_tx->add_depends(index);
                }
                if (i < selection.policy.size()) {
                    out_tx->set_fee(selection.policy[i].fee);
                    out_tx->set_sigchecks(selection.policy[i].sigchecks);
                }
            }
            co_return response;
        };

        out.get_block_template_light = [shared, chain_executor](v1::GetBlockTemplateLightRequest const&)
                -> ::asio::awaitable<result<v1::GetBlockTemplateLightResponse>> {
            auto const light = co_await on_chain(chain_executor, read_light_template(shared));
            if ( ! light) {
                co_return std::unexpected(light.error());
            }
            v1::GetBlockTemplateLightResponse response;
            fill(*response.mutable_next_block(), light->work);
            response.set_job_id(light->job_id);
            for (auto const& hash : mining::coinbase_merkle_branch(light->work.tmpl.selection.txs)) {
                response.add_merkle_branch(as_bytes(hash));
            }
            co_return response;
        };

        out.submit_block = [shared, chain_executor](v1::SubmitBlockRequest const& request)
                -> ::asio::awaitable<result<v1::SubmitBlockResponse>> {
            // Decoded here, on the transport thread: bytes that are not a block
            // need no chain.
            auto decoded = rpc::decode_block(as_span(request.raw_block()));
            if ( ! decoded) {
                co_return std::unexpected(rpc_status{status_code::invalid_argument,
                    decoded.error() == rpc::block_decode_error::undecodable
                        ? "raw_block is not exactly one serialized block"
                        : "raw_block does not start with a coinbase"});
            }
            auto const block = std::make_shared<domain::message::block const>(std::move(*decoded));
            auto const outcome = co_await on_chain(chain_executor, submit_to_chain(shared, block));
            if ( ! outcome) {
                co_return std::unexpected(outcome.error());
            }
            v1::SubmitBlockResponse response;
            fill(response, *outcome, block->hash());
            co_return response;
        };

        out.submit_block_light = [shared, chain_executor](v1::SubmitBlockLightRequest const& request)
                -> ::asio::awaitable<result<v1::SubmitBlockResponse>> {
            auto solved = rpc::decode_light_block(as_span(request.raw_block()));
            if ( ! solved) {
                co_return std::unexpected(rpc_status{status_code::invalid_argument,
                    "raw_block is not a serialized block with a coinbase"});
            }
            // The job's transactions do not change the header, so the block's hash
            // is the solved header's.
            auto const hash = solved->hash();
            auto const outcome = co_await on_chain(chain_executor, submit_light_to_chain(shared,
                std::make_shared<domain::message::block const>(std::move(*solved)), request.job_id()));
            if ( ! outcome) {
                co_return std::unexpected(outcome.error());
            }
            v1::SubmitBlockResponse response;
            fill(response, *outcome, hash);
            co_return response;
        };
    }

    if (shared->work_snapshot && shared->work_changes != nullptr) {
        auto bell = std::make_shared<mining::work_bell>();
        out.background = [changes = shared->work_changes, bell](std::stop_token token)
                -> ::asio::awaitable<void> {
            mining::doorbell ends{1};
            std::stop_callback const on_stop(token, [&ends] { ends.close(); });
            co_await mining::ring_on_work_changes(*changes, *bell, ends);
        };
        out.watch_mining_work = [shared, chain_executor, bell](
                v1::WatchMiningWorkRequest const&, stream_sink<v1::MiningWorkEvent> send)
                -> ::asio::awaitable<result<void>> {
            auto const executor = co_await ::asio::this_coro::executor;
            // Arm before reading so a change racing the initial snapshot is never missed.
            auto watching = bell->watch();
            auto initial = co_await on_chain(chain_executor, read_work_snapshot(shared));
            // While a block is being connected the tip it moves to is not
            // published yet: wait for the ring that ends the connection.
            while (connecting(initial)) {
                if ( ! co_await rung(executor, *watching)) {
                    co_return result<void>{};
                }
                watching = bell->watch();
                initial = co_await on_chain(chain_executor, read_work_snapshot(shared));
            }
            if ( ! initial) {
                co_return std::unexpected(to_status(initial.error()));
            }
            auto last = *initial;
            if ( ! co_await send(make_work_event(last, v1::MINING_WORK_CHANGE_INITIAL))) {
                co_return result<void>{};
            }
            for (;;) {
                if ( ! co_await rung(executor, *watching)) {
                    co_return result<void>{};
                }
                watching = bell->watch();
                auto const current = co_await on_chain(chain_executor, read_work_snapshot(shared));
                if (connecting(current)) {
                    continue;
                }
                if ( ! current) {
                    co_return std::unexpected(to_status(current.error()));
                }
                auto const change = rpc::classify_work_change(last, *current);
                if (change == rpc::work_change::none) {
                    continue;
                }
                last = *current;
                if ( ! co_await send(make_work_event(last, to_proto(change)))) {
                    co_return result<void>{};
                }
            }
        };
    }

    if ( ! shared->submit) {
        return out;
    }
    out.submit_transaction = [shared, chain_executor](v1::SubmitTransactionRequest const& request)
            -> ::asio::awaitable<result<v1::SubmitTransactionResponse>> {
        // Decoded here, on the transport thread: bytes that are not a
        // transaction need no chain.
        auto const& raw = request.raw_transaction();
        auto tx = rpc::decode_transaction(
            byte_span(reinterpret_cast<uint8_t const*>(raw.data()), raw.size()));
        if ( ! tx) {
            co_return std::unexpected(rpc_status{status_code::invalid_argument,
                "raw_transaction is not exactly one serialized transaction"});
        }
        auto const submitted = co_await on_chain(chain_executor, submit_to_mempool(shared,
            std::make_shared<domain::message::transaction const>(std::move(*tx))));
        if ( ! submitted) {
            co_return std::unexpected(submitted.error());
        }
        v1::SubmitTransactionResponse response;
        response.set_hash(std::string(
            reinterpret_cast<char const*>(submitted->data()), submitted->size()));
        co_return response;
    };

    return out;
}

} // namespace kth::node::grpc_rpc
