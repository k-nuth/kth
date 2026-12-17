// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/grpc_rpc/chain_handlers.hpp>

#include <algorithm>
#include <string_view>

#include <fmt/format.h>

#include <kth/blockchain/interface/block_chain.hpp>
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

result<hash_digest> to_hash(std::string const& bytes, std::string_view field) {
    hash_digest hash;
    if (bytes.size() != hash.size()) {
        return std::unexpected(rpc_status{status_code::invalid_argument,
            fmt::format("{} must be exactly 32 bytes (internal byte order), got {}", field, bytes.size())});
    }
    std::copy(bytes.begin(), bytes.end(), hash.begin());
    return hash;
}

chain_reader make_chain_reader(blockchain::block_chain& chain) {
    auto reader = make_chain_reader<blockchain::block_chain>(chain);
    reader.submit = [&chain](transaction_ptr tx) -> ::asio::awaitable<result<hash_digest>> {
        auto const submitted = co_await rpc::submit_transaction(chain, tx);
        if ( ! submitted) {
            co_return std::unexpected(to_status(submitted.error()));
        }
        co_return tx->hash();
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
