// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_MINING_BLOCK_SUBMIT_HPP
#define KTH_NODE_MINING_BLOCK_SUBMIT_HPP

#include <vector>

#include <kth/domain.hpp>
#include <kth/node/define.hpp>

namespace kth::node::mining {

// Reassemble the full block a light submission refers to: the miner's coinbase
// first, then the job's cached selection (CTOR order preserved).
domain::message::block assemble_block(
    domain::chain::header const& header,
    domain::chain::transaction const& coinbase,
    std::vector<transaction_const_ptr> const& job_txs);

// The merkle branch of the coinbase in the block assemble_block builds from
// `job_txs`: the hashes a miner folds its coinbase txid with, in order, to reach
// that block's merkle root. Empty when the selection is empty.
hash_list coinbase_merkle_branch(std::vector<transaction_const_ptr> const& job_txs);

// Fold `coinbase_hash` up `branch` (sha256d(node || sibling) at each level) to
// obtain the block's merkle root. Returns `coinbase_hash` when `branch` is empty.
// The coinbase is always index 0, so it is the left node at every level and the
// CVE-2012-2459 self-pairing check of chain::block::merkle_branch_root (built
// only with the neutrino option) cannot trigger here.
KND_API hash_digest coinbase_merkle_root(hash_digest const& coinbase_hash, hash_list const& branch);

} // namespace kth::node::mining

#endif // KTH_NODE_MINING_BLOCK_SUBMIT_HPP
