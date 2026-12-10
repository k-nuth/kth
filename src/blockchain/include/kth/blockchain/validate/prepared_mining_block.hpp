// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_BLOCKCHAIN_VALIDATE_PREPARED_MINING_BLOCK_HPP
#define KTH_BLOCKCHAIN_VALIDATE_PREPARED_MINING_BLOCK_HPP

#include <boost/smart_ptr/shared_ptr.hpp>

#include <kth/blockchain/utxo_builder.hpp>

namespace kth::blockchain {

struct mining_template;

// A locally validated selection and its non-coinbase UTXO changes. The
// publication identifies the UTXO view against which the proof was built.
struct prepared_mining_block {
    uint64_t generation;
    hash_digest parent;
    uint32_t height;
    uint32_t median_time_past;
    domain::script_flags_t flags;
    domain::chain::block_ticks ticks;
    uint64_t fees;
    uint64_t sigchecks;
    uint32_t placeholder_coinbase_size;
    hash_list transactions;
    utxo_raw_delta delta;
    database::block_undo undo;
};

KB_API boost::shared_ptr<prepared_mining_block const> prepare_mining_block(
    block_chain const& chain, mining_template const& work);

// Returns false on any difference: the caller then runs ordinary validation.
// The header must already have been accepted by the header pipeline.
KB_API bool matches_prepared_mining_block(block_chain const& chain,
    prepared_mining_block const& prepared, domain::chain::block const& block,
    std::span<hash_digest const> txids, uint32_t height);

// Add the solved coinbase and, in reference mode, relocate outputs from the
// provisional block offsets to the stored block. Use the ordinary path if the
// location cannot be represented.
KB_API std::optional<utxo_raw_delta> materialize_prepared_mining_delta(
    prepared_mining_block const& prepared, utxo_compact_block const& block,
    hash_digest const& block_hash, uint32_t coinbase_size, uint32_t median_time_past,
    domain::config::network network, int16_t file_number, uint32_t block_data_pos);

} // namespace kth::blockchain

#endif
