// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_RPC_MINING_WORK_HPP
#define KTH_NODE_RPC_MINING_WORK_HPP

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include <asio/awaitable.hpp>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/blockchain/local_block_admission.hpp>
#include <kth/blockchain/pools/block_template.hpp>
#include <kth/domain.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/node/define.hpp>
#include <kth/node/mining/job_store.hpp>
#include <kth/node/rpc/chain_progress.hpp>

// Mining work for a client, for every RPC backend: the JSON-RPC
// getblocktemplate, getblocktemplatelight, submitblock and submitblocklight,
// the gRPC GetBlockTemplate, GetBlockTemplateLight, SubmitBlock and
// SubmitBlockLight, and the Cap'n Proto getBlockTemplate,
// getBlockTemplateLight, submitBlock and submitBlockLight answer from these
// decisions, each in its own protocol's terms.

namespace kth::node::rpc {

// Why a template call has no template for the client.
enum class mining_error {
    unavailable,  // the node is stopping, or cannot give work yet (behind, stale): ask again
    transition,   // a block is being connected; the ring that ends it follows: ask again then
    internal,     // the node failed in a way that is not the client's fault
};

struct mining_failure {
    mining_error kind;
    // The node's own words for it. For people: clients branch on `kind`.
    std::string reason;
};

#if defined(KTH_CURRENCY_BCH)
// The progress under CHIP-2025-03 of the block at `height` on the branch of
// `hash`, which is that block or its parent, read under `captured` (the chain's
// current view when null). The error is why it cannot be read.
KND_API std::expected<chain_progress, std::string> block_progress_at(
    blockchain::block_chain const& chain, hash_digest const& hash, size_t height,
    blockchain::block_chain::chain_view_ptr const& captured = {});
#endif

// The next block's template, as a miner gets it.
struct block_work {
    blockchain::mining_template tmpl;
    // The block's progress under CHIP-2025-03. None in a build without it.
    std::optional<chain_progress> progress;
};

// The chain's template for the next block, with the default coinbase reserve.
// `after_generation` is the long poll's, as in
// block_chain::fetch_mining_template.
KND_API ::asio::awaitable<std::expected<block_work, mining_failure>>
fetch_block_work(blockchain::block_chain const& chain,
    std::optional<uint64_t> after_generation = std::nullopt);

// A template whose transactions stay in the node, under `job_id`, for a light
// submission.
struct light_block_work {
    block_work work;
    std::string job_id;
};

// fetch_block_work, with the template's transactions stored in `jobs`.
KND_API ::asio::awaitable<std::expected<light_block_work, mining_failure>>
fetch_light_block_work(blockchain::block_chain const& chain, mining::job_store& jobs);

// For each transaction of a template, in order, the 1-based positions of the
// earlier template transactions it spends from (BIP22 "depends"), each once.
KND_API std::vector<std::vector<size_t>> template_depends(
    std::vector<transaction_const_ptr> const& txs);

// Why bytes are not a block the node can judge.
enum class block_decode_error {
    undecodable,  // not exactly one block in its wire serialization
    no_coinbase,  // it has no transaction, or its first is not a coinbase
};

// The block `wire` holds in its peer-to-peer serialization, nothing after it.
KND_API std::expected<domain::message::block, block_decode_error> decode_block(byte_span wire);

// What a light submission carries: the solved header and the coinbase, as a
// block that holds at least one transaction. None for anything else.
KND_API std::optional<domain::message::block> decode_light_block(byte_span wire);

// The block a light submission names: the header and coinbase of `solved`,
// then the transactions the node keeps under `job_id`. None when `jobs` has no
// such job: it was never given out, or it expired.
KND_API std::optional<domain::message::block> assemble_light_block(
    domain::message::block const& solved, mining::job_store const& jobs,
    std::string const& job_id);

// What came of a block the node judged. BIP22 answers each of them as a
// result, not as an error.
enum class block_verdict {
    accepted,                // valid, and new to the node
    duplicate,               // the node already had it, valid
    duplicate_invalid,       // the node already had it, invalid
    duplicate_inconclusive,  // the node already had it, not judged
    inconclusive,            // kept without a verdict: it does not extend the most-work chain
    rejected,                // refused; the reason says why
};

struct block_outcome {
    block_verdict verdict;
    // BIP22's result string: "duplicate", "inconclusive", "high-hash",
    // "rejected", ... Empty when the block was accepted.
    std::string reason;
};

// Why the node has no verdict on a submitted block.
enum class block_submit_error {
    stopping,    // the node is shutting down
    unanswered,  // the node could not judge it: its store failed, or the refusal names no reason
};

struct block_submit_failure {
    block_submit_error kind;
    std::string reason;
};

// What a submission came to, from block_chain::submit_block's answer.
// `version` is the block's, for BIP22's "bad-version(0x...)". Pure.
KND_API std::expected<block_outcome, block_submit_failure> judge_block_submission(
    blockchain::block_submission_result const& result, uint32_t version);

// Validates `block` and connects it through block_chain::submit_block, then
// judges the answer.
KND_API ::asio::awaitable<std::expected<block_outcome, block_submit_failure>>
submit_mined_block(blockchain::block_chain& chain, block_const_ptr block);

// Published chain and mempool state for detecting when mining work moved.
struct work_snapshot {
    hash_digest tip;
    uint64_t height;
    uint64_t mempool_generation;
};

enum class work_change {
    none,
    tip,
    mempool,
};

// Classify what moved between two snapshots; a tip change takes precedence
// even if the mempool generation also changed. Pure.
KND_API work_change classify_work_change(
    work_snapshot const& previous, work_snapshot const& current) noexcept;

// Read the current tip and mempool generation from `chain`. While a block is
// being connected the answer is mining_error::transition: the mempool may have
// changed for a tip not published yet.
KND_API std::expected<work_snapshot, mining_failure>
read_work_snapshot(blockchain::block_chain const& chain);

enum class solution_decode_error {
    undecodable,
    not_coinbase,
};

// Build a complete block from a template's fixed parameters, a solved header's
// mutable fields, and the miner's serialized coinbase transaction.
KND_API std::expected<domain::message::block, solution_decode_error>
assemble_solution(hash_digest const& previous_block_hash, uint32_t bits,
    hash_list const& merkle_branch, std::vector<transaction_const_ptr> const& job_txs,
    uint32_t version, uint32_t timestamp, uint32_t nonce, byte_span coinbase_wire);

} // namespace kth::node::rpc

#endif // KTH_NODE_RPC_MINING_WORK_HPP
