// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_BLOCKCHAIN_SETTINGS_HPP
#define KTH_BLOCKCHAIN_SETTINGS_HPP

#include <cstdint>
#include <filesystem>

#include <kth/domain.hpp>
#include <kth/infrastructure/config/endpoint.hpp>

#include <kth/blockchain/define.hpp>

namespace kth::blockchain {

/// Common blockchain configuration settings, properties not thread safe.
struct KB_API settings {
    settings() = default;
    settings(domain::config::network net);

    /// Fork flags combiner.
    domain::script_flags_t enabled_flags() const;

    /// A digest of what decides whether a block is valid here: the network
    /// and the rules these settings turn on, with their dates and parameters.
    /// A verdict on a block holds under the rules it was reached with and
    /// under no others, so a stored one carries this. The version of the node
    /// is no part of it: a release that leaves the rules alone keeps the
    /// verdicts.
    ///
    /// A setting added to the consensus rules has to be added to it.
    [[nodiscard]]
    hash_digest consensus_rules_digest(domain::config::network network) const;

    /// Fill `checkpoints_sorted` and `max_checkpoint_height` from `checkpoints`.
    /// The constructor does it for the network's own list; call it again after
    /// replacing or extending `checkpoints` so the derived fields describe them.
    void derive_checkpoints();

    /// The highest height whose blocks may be connected WITHOUT historical
    /// validation (0 = none: validate from height 1). This is the permission
    /// boundary, and it is not `max_checkpoint_height`, which is the highest
    /// checkpoint anchor and stays the same in either mode.
    size_t trusted_checkpoint_height() const {
        return full_validation ? 0 : max_checkpoint_height;
    }

    /// Properties.
    uint32_t cores = 0;
    bool priority = true;
#if defined(KTH_CURRENCY_BCH)
    // The network's relay floor, BCHN's minrelaytxfee: 1000 satoshis per 1000
    // bytes, by serialized size. Signature work is not priced at this floor;
    // admission bounds it with the SigChecks rules, as BCHN does.
    float byte_fee_satoshis = 1.0f;
    float sigop_fee_satoshis = 0.0f;
#else
    float byte_fee_satoshis = 0.1f;
    float sigop_fee_satoshis = 100.0f;
#endif
    // BCHN -mempoolexpiry: a transaction still unconfirmed this long after the
    // node first saw it leaves the mempool, with its descendants. 0 keeps them.
    uint32_t mempool_expiry_hours = 336;

    // -maxmempool, in MB of estimated memory. 0, the default, is BCHN's on BCH,
    // ten times the network's default block size (320 MB on mainnet), and
    // Bitcoin Core's 300 MB elsewhere.
    uint32_t mempool_max_mb = 0;

    /// The mempool's memory limit in bytes (mempool_max_mb, or its default).
    [[nodiscard]]
    uint64_t mempool_limit_bytes() const {
        if (mempool_max_mb > 0) {
            return uint64_t(mempool_max_mb) * 1'000'000;
        }
#if defined(KTH_CURRENCY_BCH)
        return 10 * uint64_t(default_consensus_block_size);
#else
        return 300 * uint64_t(1'000'000);
#endif
    }
#if defined(KTH_CURRENCY_BCH)
    uint64_t minimum_output_satoshis = 0;
    domain::policy::transaction_standardness_parameters standardness;
#else
    uint64_t minimum_output_satoshis = 500;
#endif
    // General Knuth policy switch, with -acceptnonstdtxn polarity. It is
    // available on every network and never bypasses consensus validation.
    // BCHN compatibility checks remain independent diagnostics.
    bool accept_non_standard_transactions = false;
    uint32_t notify_limit_hours = 24;
    uint32_t reorganization_limit = 256;
    // Finalization (BCHN parity). A block is finalized once it is `max_reorg_depth`
    // deep and its header is `finalization_delay_seconds` old. Headers forking below
    // the finalized block are rejected, which bounds any reorg to this depth; within
    // it, deep-reorg parking (parking.hpp) governs whether a heavier branch is
    // followed. max_reorg_depth < 0 disables finalization entirely.
    int32_t max_reorg_depth = 10;                       // BCHN -maxreorgdepth
    int64_t finalization_delay_seconds = 2 * 60 * 60;   // BCHN -finalizationdelay (2h)
    // Minimum seconds between block-template rebuilds while the mempool churns
    // (a new tip always rebuilds immediately). Mirrors bitcoind's 5s.
    uint32_t gbt_template_refresh_seconds = 5;
    infrastructure::config::checkpoint::list checkpoints;
    // Derived fields — populated by the settings(network) constructor, and read
    // by validation instead of `checkpoints` above. Nothing re-derives them:
    // changing `checkpoints` afterwards leaves these describing the old list, so
    // set all three together (there is no sort_checkpoints(), despite what this
    // comment used to promise).
    infrastructure::config::checkpoint::list checkpoints_sorted;  // Pre-sorted by height
    size_t max_checkpoint_height = 0;                             // Pre-computed max
    bool fix_checkpoints = true;
    // Withdraws the permission checkpoints give, keeping the checkpoints. By
    // default every block at or below the highest checkpoint is connected
    // merkle-only (no script, signature or UTXO validation, no undo, outputs
    // pruned by the bloom). With this set the checkpoints still pin the header
    // chain -- the list, its sorted copy and `max_checkpoint_height` are exactly
    // what they would otherwise be -- but every block from height 1 is validated
    // in full. Whether blocks may be skipped is `trusted_checkpoint_height()`,
    // never `max_checkpoint_height`.
    bool full_validation = false;
    // How much a batch of fully validated blocks holds. Each batch ends with
    // the stores' durability barriers, which cost the same after a thousand
    // blocks of two hundred bytes as after a thousand full ones, and every page
    // the batch touched is written then; larger batches touch each page once
    // for more blocks and keep more outputs created and spent inside the batch
    // off the store. The batch's parsed blocks and undo data are held in
    // memory until it is applied, and that follows the bytes of its blocks
    // (about ten times them at peak), so the batch is sized by bytes: it takes
    // the blocks that add up to no more than `validation_batch_bytes`, the
    // first one whatever its size, and never more than
    // `validation_batch_blocks` (1..20000). A block that would take the batch
    // past the bytes opens the next one.
    uint32_t validation_batch_blocks = 20'000;
    uint64_t validation_batch_bytes = uint64_t{512} << 20;
    bool allow_collisions = true;
    bool easy_blocks = false;
    bool retarget = true;
    bool bip16 = true;
    bool bip30 = true;
    bool bip34 = true;
    bool bip66 = true;
    bool bip65 = true;
    bool bip90 = true;
    bool bip68 = true;
    bool bip112 = true;
    bool bip113 = true;

#if defined(KTH_CURRENCY_BCH)

    bool bch_uahf = true;
    bool bch_daa_cw144 = true;
    bool bch_pythagoras = true;
    bool bch_euclid = true;
    bool bch_pisano = true;
    bool bch_mersenne = true;
    bool bch_fermat = true;          // 2020-May
    bool bch_euler = true;           // 2020-Nov
                                     // 2021-May (no HF)
    bool bch_gauss = true;           // 2022-May
    bool bch_descartes = true;       // 2023-May
    bool bch_lobachevski = true;     // 2024-May
    bool bch_galois = true;          // 2025-May
    bool bch_leibniz = true;         // 2026-May

    // Those are post-upgrade constants, change them to true when the time comes
    // bool bch_cantor = false;      // 2027-May
    // bool bch_unnamed = false;     // ????-May

    ////2017-Aug-01 network upgrade, defaults to 478559 (Mainnet)
    // size_t uahf_height = 478559;

    ////2017-Nov-13 network upgrade, defaults to 504031 (Mainnet)
    // size_t daa_height = 504031;

    ////2018-May-15 network upgrade, defaults to 1526400000
    // uint64_t pythagoras_activation_time = bch_pythagoras_activation_time;

    ////2018-Nov-15 network upgrade, defaults to 1542300000
    // uint64_t euclid_activation_time = bch_euclid_activation_time;

    // //2019-May-15 network upgrade, defaults to 1557921600: Wed, 15 May 2019 12:00:00 UTC protocol upgrade
    // uint64_t pisano_activation_time = bch_pisano_activation_time;

    // //2019-May-15 network upgrade, defaults to 1573819200: Nov 15, 2019 12:00:00 UTC protocol upgrade
    // uint64_t mersenne_activation_time = bch_mersenne_activation_time;

    // //2020-May-15 network upgrade, defaults to 1589544000: May 15, 2020 12:00:00 UTC protocol upgrade
    // uint64_t fermat_activation_time = std::to_underlying(bch_fermat_activation_time);

    // //2020-Nov-15 network upgrade, defaults to 1605441600: Nov 15, 2020 12:00:00 UTC protocol upgrade
    // uint64_t euler_activation_time = std::to_underlying(bch_euler_activation_time);

    // 2021-May-15: No network upgrade on May 15, 2021.

    // //2022-May-15 network upgrade, defaults to 1652616000: May 15, 2022 12:00:00 UTC protocol upgrade
    // uint64_t gauss_activation_time = std::to_underlying(bch_gauss_activation_time);

    // //2023-May-15 network upgrade, defaults to 1684152000: May 15, 2023 12:00:00 UTC protocol upgrade
    // uint64_t descartes_activation_time = std::to_underlying(bch_descartes_activation_time);

    // //2024-May-15 network upgrade, defaults to 1715774400: May 15, 2024 12:00:00 UTC protocol upgrade
    // uint64_t lobachevski_activation_time = std::to_underlying(bch_lobachevski_activation_time);

    // // 2025-May-15 network upgrade, defaults to 1747310400: May 15, 2025 12:00:00 UTC protocol upgrade
    // uint64_t galois_activation_time = std::to_underlying(bch_galois_activation_time);

    // 2026-May-15 network upgrade, defaults to 1778846400: May 15, 2026 12:00:00 UTC protocol upgrade
    uint64_t leibniz_activation_time = std::to_underlying(bch_leibniz_activation_time);

    // Cantor: Faster Blocks activation MTP (2027-May-15 12:00 UTC by default).
    // Chipnet activates 2026-Nov-15; tempnet activates 2026-Oct-15.
    uint64_t cantor_activation_time = std::to_underlying(bch_cantor_activation_time);

    // Peano: proposed for 2028-May-15 and not scheduled, so no network has a
    // date for it. It would carry CHIP-2026-06 "Post-Quantum and Hybrid
    // Signatures", a draft: from this median time past a public key may be a
    // compound one, and only a build with the option hybrid_signatures and
    // without the consensus library takes a date.
    uint64_t peano_activation_time = std::to_underlying(bch_peano_activation_time);

    // //????-???-?? network upgrade, defaults to 9999999999: ??? ??, ???? 12:00:00 UTC protocol upgrade
    // uint64_t unnamed_activation_time = std::to_underlying(bch_unnamed_activation_time);

    // The half life for the ASERTi3-2d DAA. For every (asert_half_life) seconds behind schedule the blockchain gets, difficulty is cut in half.
    // Doubled if blocks are ahead of schedule.
    uint64_t asert_half_life = 2ull * 24 * 60 * 60;   //two days

    // Mainnet's until settings(network) sets the network's: a default-built
    // settings must not leave it indeterminate, since the mempool limit and
    // the ABLA defaults are derived from it.
    uint64_t default_consensus_block_size = max_block_size::mainnet_new;
    kth::domain::chain::abla::config abla_config {};

#else
    // Just for Segwit coins
    bool bip141 = true;
    bool bip143 = true;
    bool bip147 = true;
#endif //KTH_CURRENCY_BCH


};

} // namespace kth::blockchain

#endif
