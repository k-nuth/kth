// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_RPC_TX_REFUSAL_HPP
#define KTH_NODE_RPC_TX_REFUSAL_HPP

#include <asio/error.hpp>

#include <kth/infrastructure/error.hpp>

namespace kth::node::rpc {

// What the Bitcoin RPC protocol tells apart when the node does not admit a
// transaction. The node's own errors stay what they are inside it; this is
// where they are sorted for a client, in one place, so the methods that report
// a refusal cannot disagree about it.
enum class tx_refusal {
    unanswered,      // the node could not answer, which says nothing about the transaction
    missing_inputs,  // an input is not an unspent output the node knows
    already_pooled,  // the mempool holds this transaction
    pool_conflict,   // the mempool holds another spend of one of its inputs
    rejected,        // invalid, or against the node's policy
};

[[nodiscard]]
inline tx_refusal classify_refusal(code const& ec) {
    // A node that is stopping, a cancelled request, and a chain that moved
    // under the admission twice: the same transaction may be admitted later.
    if (ec == error::service_stopped || ec == error::operation_failed ||
        ec == error::stale_chain || ec == ::asio::error::operation_aborted) {
        return tx_refusal::unanswered;
    }
    if (ec == error::missing_previous_output) {
        return tx_refusal::missing_inputs;
    }
    if (ec == error::duplicate_transaction) {
        return tx_refusal::already_pooled;
    }
    if (ec == error::double_spend_mempool) {
        return tx_refusal::pool_conflict;
    }
    return tx_refusal::rejected;
}

} // namespace kth::node::rpc

#endif // KTH_NODE_RPC_TX_REFUSAL_HPP
