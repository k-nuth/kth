// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_RPC_TX_SUBMISSION_HPP
#define KTH_NODE_RPC_TX_SUBMISSION_HPP

#include <cstddef>
#include <expected>
#include <optional>
#include <string>

#include <asio/awaitable.hpp>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/node/define.hpp>

// Submitting a transaction to the mempool on a client's behalf, for every RPC
// backend: the JSON-RPC sendrawtransaction, the gRPC SubmitTransaction and the
// Cap'n Proto submitTransaction answer from this one decision, each in its own
// protocol's terms.

namespace kth::node::rpc {

// The transaction `wire` holds in its peer-to-peer serialization, or none when
// the bytes are not exactly one transaction (nothing may follow it).
KND_API std::optional<domain::chain::transaction> decode_transaction(byte_span wire);

// The output `outpoint` names in the confirmed UTXO set at height `tip`, or
// none when it is not there. "Not resolved" means only that the active versions
// cannot answer: the older ones are asked with a request of one, and only their
// miss is absence. The error is the reason the store could not answer.
KND_API std::expected<std::optional<blockchain::block_chain::output_info>, std::string>
confirmed_unspent(blockchain::block_chain const& chain,
    domain::chain::output_point const& outpoint, size_t tip);

// Why a submitted transaction is not in the mempool.
enum class tx_submit_error {
    unanswered,        // the node could not answer, which says nothing about the transaction
    chain_unreadable,  // the chain could not be read to tell whether a block holds it
    missing_inputs,    // an input is not an unspent output the node knows
    in_chain,          // a block already holds it
    pool_conflict,     // the mempool holds another spend of one of its inputs
    rejected,          // invalid, or against the node's policy
};

struct tx_submit_failure {
    tx_submit_error kind;
    // The node's own words for it. For people: clients branch on `kind`.
    std::string reason;
};

// Validates `tx` and admits it to the mempool through
// block_chain::submit_transaction. Succeeds once the mempool holds the
// transaction, also when it already did. A refused transaction that a block
// holds is reported as in_chain whatever the refusal was: confirmed, its
// inputs are spent, by itself. The UTXO set knows a confirmed transaction only
// while one of its outputs is unspent; after that it reads as missing_inputs.
KND_API ::asio::awaitable<std::expected<void, tx_submit_failure>>
submit_transaction(blockchain::block_chain& chain, transaction_const_ptr tx);

} // namespace kth::node::rpc

#endif // KTH_NODE_RPC_TX_SUBMISSION_HPP
