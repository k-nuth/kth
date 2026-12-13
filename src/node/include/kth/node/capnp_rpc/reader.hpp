// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_CAPNP_RPC_READER_HPP
#define KTH_NODE_CAPNP_RPC_READER_HPP

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <asio/awaitable.hpp>

#include <kth/domain/message/transaction.hpp>
#include <kth/infrastructure/hash_define.hpp>
#include <kth/node/define.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/node/mining/job_store.hpp>
#include <kth/node/mining/work_changes.hpp>
#include <kth/node/rpc/chain_progress.hpp>
#include <kth/node/settings.hpp>

namespace kth::blockchain {
class block_chain;
} // namespace kth::blockchain

// The node-side contract of the Cap'n Proto RPC backend (schema:
// kth/rpc/v1/chain.capnp). These are plain values: nothing here mentions Cap'n
// Proto or KJ, and every function runs on the RPC owner's asio strand. A
// reader is the only thing the transport calls to touch chain state: the three
// reads, the submission of a transaction to the mempool, and mining.

namespace kth::node::capnp_rpc {

// Mirrors kth.rpc.v1.ErrorCode (except unauthenticated, which is the
// transport's own).
enum class status {
    invalid_argument,
    not_found,
    resource_exhausted,
    unavailable,
    internal,
    // submit_transaction only: why the mempool does not hold the transaction.
    missing_inputs,
    already_in_chain,
    mempool_conflict,
    rejected,
};

// Mirrors kth.rpc.v1.BlockVerdict.
enum class block_verdict {
    accepted,
    duplicate,
    duplicate_invalid,
    duplicate_inconclusive,
    inconclusive,
    rejected,
};

struct failure {
    status code;
    std::string message;
};

template <typename T>
using result = std::expected<T, failure>;

struct chain_info {
    uint64_t block_height;
    uint64_t header_height;
    hash_digest best_block_hash;   // internal byte order
};

struct block_data {
    uint64_t height;
    data_chunk wire;               // peer-to-peer block serialization
};

struct transaction_data {
    data_chunk wire;               // peer-to-peer transaction serialization
    // Absent: the transaction is unconfirmed (mempool).
    struct confirmed_position {
        uint64_t block_height;
        uint64_t index;
    };
    std::optional<confirmed_position> confirmed;
};

// A transaction the mempool holds after a submission.
struct submitted_transaction {
    hash_digest hash;              // internal byte order
};

// What the next block must be (kth.rpc.v1.BlockTemplate).
struct next_block {
    uint32_t version;
    hash_digest previous_block_hash;   // internal byte order
    uint64_t height;
    uint32_t bits;
    hash_digest target;                // internal byte order
    uint32_t min_time;
    uint32_t current_time;
    uint64_t coinbase_value;
    uint64_t size_limit;
    uint64_t sigchecks_limit;
    // The block's progress under CHIP-2025-03. None in a build without it.
    std::optional<rpc::chain_progress> progress;
};

struct template_transaction {
    data_chunk wire;                   // peer-to-peer transaction serialization
    hash_digest hash;                  // internal byte order
    std::vector<uint64_t> depends;     // 1-based, earlier in the template
    uint64_t fee;
    uint64_t sigchecks;
};

struct full_template {
    next_block block;
    std::vector<template_transaction> transactions;
};

struct light_template {
    next_block block;
    std::string job_id;
    std::vector<hash_digest> merkle_branch;    // internal byte order
};

// A block the node judged.
struct submitted_block {
    hash_digest hash;                  // internal byte order
    block_verdict verdict;
    std::string reason;                // BIP22's; empty when accepted
};

// A template held on the node behind a MiningTemplate capability.
struct created_template {
    uint64_t id{0};
    next_block block{};
    std::vector<hash_digest> merkle_branch;    // internal byte order
};

struct wait_next_options {
    uint64_t timeout_ms{0};
    uint64_t min_mempool_wait_ms{60000};
    uint64_t fee_threshold{0};
};

// Result of wait_next_template: a new template, or nullopt for timedOut.
struct wait_next_outcome {
    std::optional<created_template> next;
};

struct template_transactions {
    std::vector<template_transaction> transactions;
};

struct solution_submission {
    uint32_t version{0};
    uint32_t timestamp{0};
    uint32_t nonce{0};
    data_chunk coinbase;
};

// The element order of what block_chain::fetch_transaction returns on success:
// (transaction, index within its block, block height). It is the order the C API
// relies on (kth_chain_sync_transaction); `index` and `height` are both size_t, so
// swapping them compiles silently. This is the one place that maps the tuple.
KND_API transaction_data to_transaction_data(
    std::tuple<std::shared_ptr<domain::message::transaction const>, size_t, size_t> const& confirmed);

// Typed asynchronous handlers. Implementations must honor asio cancellation
// where they await it; whatever they cannot interrupt finishes and its result is
// discarded, and the operation keeps its admission slot until then.
struct reader {
    virtual ~reader() = default;

    virtual ::asio::awaitable<result<chain_info>> get_chain_info() = 0;
    virtual ::asio::awaitable<result<block_data>> get_block(hash_digest const& hash) = 0;
    virtual ::asio::awaitable<result<transaction_data>> get_transaction(hash_digest const& hash) = 0;
    // `wire` is what the client sent: the peer-to-peer serialization of one
    // transaction, or bytes that are not one (invalid_argument). Answers once
    // the mempool holds the transaction, also when it already did. Admission
    // cannot be interrupted once it has begun: a call cancelled after that may
    // still leave the transaction in the mempool.
    virtual ::asio::awaitable<result<submitted_transaction>> submit_transaction(data_chunk const& wire) = 0;
    // Mining. A template that cannot be given is unavailable (the node is
    // stopping, behind or stale, or in a transition) or internal. `wire` is
    // what the client sent: a block (submit_block), or the solved header and
    // coinbase (submit_block_light), invalid_argument when it is not. A job
    // the reader does not have is not_found. Admission cannot be interrupted
    // once it has begun, as for a transaction.
    virtual ::asio::awaitable<result<full_template>> get_block_template() {
        co_return std::unexpected(failure{status::unavailable, "mining is not offered by this reader"});
    }
    virtual ::asio::awaitable<result<light_template>> get_block_template_light() {
        co_return std::unexpected(failure{status::unavailable, "mining is not offered by this reader"});
    }
    virtual ::asio::awaitable<result<submitted_block>> submit_block(data_chunk const&) {
        co_return std::unexpected(failure{status::unavailable, "mining is not offered by this reader"});
    }
    virtual ::asio::awaitable<result<submitted_block>> submit_block_light(data_chunk const&,
        std::string const&) {
        co_return std::unexpected(failure{status::unavailable, "mining is not offered by this reader"});
    }
    virtual ::asio::awaitable<result<created_template>> create_new_block() {
        co_return std::unexpected(failure{status::unavailable, "mining is not offered by this reader"});
    }
    virtual ::asio::awaitable<result<template_transactions>> get_template_transactions(uint64_t) {
        co_return std::unexpected(failure{status::unavailable, "mining is not offered by this reader"});
    }
    virtual ::asio::awaitable<result<wait_next_outcome>> wait_next_template(
        uint64_t, wait_next_options const&, mining::work_bell* = nullptr) {
        co_return std::unexpected(failure{status::unavailable, "mining is not offered by this reader"});
    }
    virtual ::asio::awaitable<result<submitted_block>> submit_solution(
        uint64_t, solution_submission const&) {
        co_return std::unexpected(failure{status::unavailable, "mining is not offered by this reader"});
    }
    // Called on the owner strand when the last client capability reference drops.
    virtual void release_template(uint64_t) {}
};

// The production reader: the real blockchain APIs. The chain must outlive it.
// It keeps the transactions of the light templates it gives out, as many and
// for as long as `settings` says (rpc.gbt_cache_size, rpc.gbt_store_time).
struct KND_API chain_reader final : reader {
    explicit chain_reader(blockchain::block_chain& chain, rpc_settings const& settings = {});
    ~chain_reader() override;

    ::asio::awaitable<result<chain_info>> get_chain_info() override;
    ::asio::awaitable<result<block_data>> get_block(hash_digest const& hash) override;
    ::asio::awaitable<result<transaction_data>> get_transaction(hash_digest const& hash) override;
    ::asio::awaitable<result<submitted_transaction>> submit_transaction(data_chunk const& wire) override;
    ::asio::awaitable<result<full_template>> get_block_template() override;
    ::asio::awaitable<result<light_template>> get_block_template_light() override;
    ::asio::awaitable<result<submitted_block>> submit_block(data_chunk const& wire) override;
    ::asio::awaitable<result<submitted_block>> submit_block_light(data_chunk const& wire,
        std::string const& job_id) override;
    ::asio::awaitable<result<created_template>> create_new_block() override;
    ::asio::awaitable<result<template_transactions>> get_template_transactions(uint64_t template_id) override;
    ::asio::awaitable<result<wait_next_outcome>> wait_next_template(
        uint64_t template_id, wait_next_options const& options, mining::work_bell* bell = nullptr) override;
    ::asio::awaitable<result<submitted_block>> submit_solution(
        uint64_t template_id, solution_submission const& solution) override;
    void release_template(uint64_t template_id) override;

private:
    struct held_store;

    blockchain::block_chain& chain_;
    mining::job_store jobs_;
    std::unique_ptr<held_store> held_;
};

} // namespace kth::node::capnp_rpc

#endif // KTH_NODE_CAPNP_RPC_READER_HPP
