// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/rpc/tx_submission.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <utility>

#include <kth/database/databases/utxoz_database.hpp>
#include <kth/infrastructure/error.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/node/rpc/tx_refusal.hpp>

namespace kth::node::rpc {

namespace {

using failed = std::expected<void, tx_submit_failure>;

failed refused(tx_submit_error kind, std::string reason) {
    return std::unexpected(tx_submit_failure{kind, std::move(reason)});
}

// Whether a block already holds `tx`, as far as the UTXO set can say: one of
// its outputs is still unspent there. Once every output is spent the set no
// longer knows the transaction, and it reads as one with missing inputs.
std::expected<bool, std::string> confirmed_with_unspent_output(
        blockchain::block_chain const& chain, domain::chain::transaction const& tx) {
    auto const view = chain.chain_view();
    if ( ! view || ! view->state) {
        return std::unexpected(std::string("chain state unavailable"));
    }
    auto const hash = tx.hash();
    for (size_t index = 0; index < tx.outputs().size(); ++index) {
        auto const utxo = confirmed_unspent(chain,
            domain::chain::output_point{hash, uint32_t(index)}, view->connected_tip_height);
        if ( ! utxo) {
            return std::unexpected(utxo.error());
        }
        if (*utxo) {
            return true;
        }
    }
    return false;
}

} // namespace

std::optional<domain::chain::transaction> decode_transaction(byte_span wire) {
    byte_reader reader(wire);
    auto tx = domain::chain::transaction::from_data(reader, /*wire*/ true);
    if ( ! tx || ! reader.is_exhausted()) {
        return std::nullopt;
    }
    return std::move(*tx);
}

std::expected<std::optional<blockchain::block_chain::output_info>, std::string>
confirmed_unspent(blockchain::block_chain const& chain,
        domain::chain::output_point const& outpoint, size_t tip) {
    auto const unreadable = [] {
        return std::unexpected(std::string("the UTXO store could not be read"));
    };
    auto utxo = chain.get_utxo(outpoint, tip);
    if (utxo) {
        return std::optional{std::move(*utxo)};
    }
    if (utxo.error() != database::result_code::not_resolved) {
        return unreadable();
    }
    auto const height = database::to_store_height(tip);
    if ( ! height) {
        return std::unexpected(std::string("tip height does not fit the UTXO store"));
    }
    auto const& txid = outpoint.hash();
    std::array<utxoz::lookup_request, 1> const own{utxoz::lookup_request{
        utxoz::make_outpoint(std::span<uint8_t const, 32>{txid.data(), 32}, outpoint.index()),
        *height}};
    auto const resolved = chain.utxo_resolve(own);
    if ( ! resolved) {
        return unreadable();
    }
    auto const it = resolved->found.find(own[0].key);
    if (it == resolved->found.end()) {
        return std::optional<blockchain::block_chain::output_info>{};
    }
    return std::optional{blockchain::block_chain::output_info{
        it->second.output(), it->second.height(),
        it->second.median_time_past(), it->second.coinbase()}};
}

::asio::awaitable<std::expected<void, tx_submit_failure>>
submit_transaction(blockchain::block_chain& chain, transaction_const_ptr tx) {
    auto const ec = co_await chain.submit_transaction(tx);
    if ( ! ec) {
        co_return failed{};
    }

    auto const refusal = classify_refusal(ec);
    if (refusal == tx_refusal::unanswered) {
        co_return refused(tx_submit_error::unanswered, ec.message());
    }
    // Admission reports a pooled transaction sent again as a conflict with its
    // own spends.
    if (refusal == tx_refusal::already_pooled ||
        (refusal == tx_refusal::pool_conflict && chain.mempool_ref().contains(tx->hash()))) {
        co_return failed{};
    }
    if (refusal == tx_refusal::pool_conflict) {
        co_return refused(tx_submit_error::pool_conflict, ec.message());
    }
    // A confirmed transaction is refused for what it is now: its inputs are
    // spent, by itself, or it is a coinbase. Whatever the refusal, a block
    // that holds it is the answer.
    auto const confirmed = confirmed_with_unspent_output(chain, *tx);
    if ( ! confirmed) {
        co_return refused(tx_submit_error::chain_unreadable, confirmed.error());
    }
    if (*confirmed) {
        co_return refused(tx_submit_error::in_chain, "transaction already in block chain");
    }
    if (refusal == tx_refusal::missing_inputs) {
        co_return refused(tx_submit_error::missing_inputs, ec.message());
    }
    co_return refused(tx_submit_error::rejected, ec.message());
}

} // namespace kth::node::rpc
