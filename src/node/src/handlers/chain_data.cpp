// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/handlers/chain_data.hpp>

#include <algorithm>
#include <utility>

#include <kth/domain/message/block.hpp>
#include <kth/domain/message/compact_block.hpp>
#include <kth/domain/message/headers.hpp>
#include <kth/domain/message/merkle_block.hpp>
#include <kth/domain/message/transaction.hpp>
#include <kth/domain/message/not_found.hpp>
#if defined(KTH_WITH_BLOOM_FILTERS)
#include <kth/node/detail/bloom_filters.hpp>
#endif
#include <kth/node/p2p_node.hpp>
#include <kth/node/sync/tip_announcement.hpp>

#include <spdlog/spdlog.h>

namespace kth::node::handlers::chain_data {

namespace {

using index_t = blockchain::header_index::index_t;
constexpr auto null_index = blockchain::header_index::null_index;

// The connected chain as seen from its tip: an entry is on it when the tip's
// ancestor at the entry's height is the entry itself.
struct connected_chain {
    blockchain::header_index const& index;
    index_t tip;
    int32_t tip_height;

    [[nodiscard]]
    bool contains(index_t idx) const {
        if (idx == null_index) {
            return false;
        }
        auto const height = index.get_height(idx);
        return height >= 0 && height <= tip_height && index.get_ancestor(tip, height) == idx;
    }
};

} // namespace

domain::message::header::list headers_after_locator(blockchain::header_index const& index,
    hash_digest const& tip, hash_list const& locator, hash_digest const& stop, size_t limit) {

    auto const tip_idx = index.find(tip);
    if (tip_idx == null_index || limit == 0) {
        return {};
    }
    connected_chain const chain{index, tip_idx, index.get_height(tip_idx)};
    auto const stop_idx = stop == null_hash ? null_index : index.find(stop);

    if (locator.empty()) {
        if ( ! chain.contains(stop_idx)) {
            return {};
        }
        return {index.get_header(stop_idx)};
    }

    // The fork point: the first locator entry on the connected chain, or genesis.
    int32_t fork_height = 0;
    for (auto const& hash : locator) {
        auto const idx = index.find(hash);
        if (chain.contains(idx)) {
            fork_height = index.get_height(idx);
            break;
        }
    }

    auto const first = int64_t(fork_height) + 1;
    auto last = std::min(int64_t(chain.tip_height), first + int64_t(limit) - 1);
    if (chain.contains(stop_idx) && index.get_height(stop_idx) >= first) {
        last = std::min(last, int64_t(index.get_height(stop_idx)));
    }
    if (last < first) {
        return {};
    }

    // Walked down from the last one through parent links, then filled in order.
    domain::message::header::list headers(size_t(last - first + 1));
    auto idx = index.get_ancestor(tip_idx, int32_t(last));
    for (auto at = headers.size(); at > 0; --at) {
        headers[at - 1] = index.get_header(idx);
        idx = index.get_parent_index(idx);
    }
    return headers;
}

bool block_request_allowed(blockchain::header_index const& index, hash_digest const& tip,
    hash_digest const& hash) {

    auto const tip_idx = index.find(tip);
    if (tip_idx == null_index) {
        return false;
    }
    connected_chain const chain{index, tip_idx, index.get_height(tip_idx)};
    auto const idx = index.find(hash);
    return chain.contains(idx) && index.has_block_data(idx);
}

bool block_request_allowed(blockchain::header_index const& index, hash_digest const& tip,
    hash_digest const& hash, std::optional<hash_digest> const& validated_ahead) {

    if (block_request_allowed(index, tip, hash)) {
        return true;
    }
    // The marker outlives the connect, and the chain may have moved since it
    // was noted: it names a block that may be served only while that block is
    // still the next one on the tip.
    return hash == validated_ahead && sync::builds_on_tip(index, tip, hash) &&
        index.has_block_data(index.find(hash));
}

std::optional<domain::message::block_transactions> block_transactions_for(
    domain::message::block const& block, domain::message::get_block_transactions const& request) {

    auto const& indexes = request.indexes();
    auto const& transactions = block.transactions();
    // A request's indexes are strictly increasing (it cannot be built
    // otherwise), so the last one bounds them all, and it is checked before
    // anything is reserved.
    if (request.block_hash() != block.hash() ||
            ( ! indexes.empty() && indexes.back() >= transactions.size())) {
        return std::nullopt;
    }
    domain::chain::transaction::list selected;
    selected.reserve(indexes.size());
    for (auto const index : indexes) {
        selected.push_back(transactions[size_t(index)]);
    }
    return domain::message::block_transactions(request.block_hash(), std::move(selected));
}

::asio::awaitable<message_result> handle_get_headers(blockchain::block_chain& chain,
    network::peer_session& peer, domain::message::get_headers const& request) {

    if (request.start_hashes().size() > max_get_headers_locator) {
        spdlog::debug("[chain_data] getheaders locator of {} entries from [{}]; disconnecting",
            request.start_hashes().size(), peer.authority());
        co_return message_result::disconnect;
    }
    auto const view = chain.chain_view();
    if ( ! view) {
        co_return message_result::handled;
    }
    auto headers = domain::message::headers::create(headers_after_locator(chain.headers(),
        view->tip_hash, request.start_hashes(), request.stop_hash()));
    if ( ! headers) {
        co_return message_result::handled;
    }
    spdlog::debug("[chain_data] Sending {} header(s) to [{}]", headers->elements().size(),
        peer.authority());
    (void)co_await peer.send_data(*headers);
    co_return message_result::handled;
}

::asio::awaitable<message_result> handle_get_data(blockchain::block_chain& chain,
    network::peer_session& peer, domain::message::get_data const& request,
    [[maybe_unused]] bool filtered_blocks) {

    using type_id = domain::message::inventory_vector::type_id;
    auto const view = chain.chain_view();
    domain::message::inventory_vector::list missing;
    for (auto const& item : request.inventories()) {
        if (item.type() == type_id::transaction) {
            // Only what this peer was announced, or listed in its answer to
            // `mempool`, while it is pooled: a transaction not yet announced
            // to it is not given away, whatever the peer says it knows (BCHN
            // answers from what it relayed, and from the pool what was pooled
            // when the peer's `mempool` was answered).
            auto const entry = chain.get_mempool_transaction(item.hash());
            auto const listed = [&] {
                auto const answered = peer.tx_inventory().mempool_answered();
                return answered && entry->entry_id <= *answered;
            };
            if (entry && (peer.tx_inventory().announced(item.hash()) || listed())) {
                if (co_await peer.send_data(*entry->tx)) {
                    co_return message_result::handled;
                }
                continue;
            }
            missing.push_back(item);
            continue;
        }
#if defined(KTH_WITH_BLOOM_FILTERS)
        if (filtered_blocks && item.type() == type_id::filtered_block) {
            // BIP37: the proof that the transactions matching the peer's
            // filter are in the block, then those transactions. A peer that
            // loaded no filter has the one that holds everything, and gets
            // every transaction of the block (BCHN).
            if (view && block_request_allowed(chain.headers(), view->tip_hash, item.hash(),
                    chain.validated_ahead())) {
                auto const block = co_await chain.fetch_block(item.hash());
                if (block) {
                    // The filter as it is now: the peer may have replaced it
                    // while the block was read.
                    auto const answer = detail::filter_block(*block->first, peer.tx_inventory().filter());
                    if (co_await peer.send_data(answer.proof)) {
                        co_return message_result::handled;
                    }
                    auto const& transactions = block->first->transactions();
                    for (auto const at : answer.matched) {
                        domain::message::transaction const matched(transactions[at]);
                        peer.tx_inventory().add_known(matched.hash());
                        if (co_await peer.send_data(matched)) {
                            co_return message_result::handled;
                        }
                    }
                    continue;
                }
            }
            missing.push_back(item);
            continue;
        }
#endif
        if (item.type() != type_id::block && item.type() != type_id::compact_block) {
            continue;
        }
        if (view && block_request_allowed(chain.headers(), view->tip_hash, item.hash(),
                chain.validated_ahead())) {
            auto const block = co_await chain.fetch_block(item.hash());
            if (block) {
                auto const& served = *block->first;
                // On the connected chain, so at or below the view's tip, or
                // the block after it.
                bool const compact = item.type() == type_id::compact_block &&
                    ! served.transactions().empty() &&
                    block->second + max_compact_block_depth >= view->connected_tip_height;
                code ec;
                if (compact) {
                    ec = co_await peer.send_data(domain::message::compact_block::factory_from_block(served));
                } else {
                    ec = co_await peer.send_data(served);
                }
                if (ec) {
                    // The peer is gone; nothing more can be sent to it.
                    co_return message_result::handled;
                }
                continue;
            }
            spdlog::debug("[chain_data] Block {} requested by [{}] could not be read: {}",
                encode_hash(item.hash()), peer.authority(), block.error().message());
        }
        missing.push_back(item);
    }
    if ( ! missing.empty()) {
        if (auto const reply = domain::message::not_found::create(std::move(missing))) {
            (void)co_await peer.send_data(*reply);
        }
    }
    co_return message_result::handled;
}

::asio::awaitable<message_result> handle_get_block_transactions(blockchain::block_chain& chain,
    network::peer_session& peer, domain::message::get_block_transactions const& request) {

    if (request.indexes().empty()) {
        // No reason to ask for nothing.
        spdlog::debug("[chain_data] getblocktxn for no transaction from [{}]; disconnecting",
            peer.authority());
        co_return message_result::disconnect;
    }
    auto const view = chain.chain_view();
    if ( ! view || ! block_request_allowed(chain.headers(), view->tip_hash, request.block_hash(),
            chain.validated_ahead())) {
        spdlog::debug("[chain_data] getblocktxn for block {} from [{}], neither on the connected chain "
            "nor validated ahead of it",
            encode_hash(request.block_hash()), peer.authority());
        co_return message_result::handled;
    }
    auto const block = co_await chain.fetch_block(request.block_hash());
    if ( ! block) {
        spdlog::debug("[chain_data] Block {} requested by [{}] could not be read: {}",
            encode_hash(request.block_hash()), peer.authority(), block.error().message());
        co_return message_result::handled;
    }
    auto const reply = block_transactions_for(*block->first, request);
    if ( ! reply) {
        spdlog::debug("[chain_data] getblocktxn past the {} transaction(s) of block {} from [{}]; "
            "disconnecting", block->first->transactions().size(), encode_hash(request.block_hash()),
            peer.authority());
        co_return message_result::disconnect;
    }
    (void)co_await peer.send_data(*reply);
    co_return message_result::handled;
}

} // namespace kth::node::handlers::chain_data
