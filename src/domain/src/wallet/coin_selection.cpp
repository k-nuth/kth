// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/domain/wallet/coin_selection.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <expected>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <system_error>
#include <utility>
#include <vector>

#include <kth/domain/chain/input.hpp>
#include <kth/domain/chain/output.hpp>
#include <kth/domain/chain/output_point.hpp>
#include <kth/domain/chain/script.hpp>
#include <kth/domain/chain/token_data.hpp>
#include <kth/domain/chain/transaction.hpp>
#include <kth/domain/chain/utxo.hpp>
#include <kth/domain/constants.hpp>
#include <kth/domain/wallet/payment_address.hpp>
#include <kth/infrastructure/error.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>

#include <boost/unordered/unordered_flat_map.hpp>
#include <boost/unordered/unordered_flat_set.hpp>

namespace kth::domain::wallet {

using namespace kth::domain::chain;

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

namespace {

// -- UTXO classification helpers --

// Returns true if the UTXO carries no token data at all.
bool is_bch_only(utxo const& u) {
    return !u.token_data().has_value();
}

// Returns true if the UTXO carries fungible tokens matching `category`.
// Matches both pure `fungible` and `both_kinds` (fungible + NFT) variants.
bool has_target_fungible(utxo const& u, hash_digest const& category) {
    if ( !u.token_data().has_value()) return false;
    auto const& token = u.token_data().value();
    if (token.id != category) return false;
    return std::holds_alternative<fungible>(token.data)
        || std::holds_alternative<both_kinds>(token.data);
}

// Returns the fungible amount of a UTXO's token data.
// Precondition: has_target_fungible(u, category) == true.
uint64_t get_fungible_amount(utxo const& u) {
    return uint64_t(get_amount(u.token_data().value()));
}

// If the UTXO is both_kinds, report its NFT as collateral so the caller
// can create a change output for it. Without this, the NFT would be silently
// burned when the UTXO is consumed as an input.
// Only the NFT portion is stored — the fungible amount is tracked separately
// in collateral_fts or total_selected_token to avoid double-counting.
void track_nft_from_both_kinds(utxo const& u, coin_selection_result& result) {
    if ( !u.token_data().has_value()) return;
    auto const& token = u.token_data().value();
    if (std::holds_alternative<both_kinds>(token.data)) {
        auto const& bk = std::get<both_kinds>(token.data);
        result.collateral_nfts.emplace_back(token_data_t{token.id, bk.non_fungible_part});
    }
}

// Track collateral tokens from a UTXO that was selected for BCH (mixed mode).
// For both_kinds UTXOs, the fungible portion goes to collateral_fts and only
// the NFT portion goes to collateral_nfts (to avoid double-counting).
void track_collateral(utxo const& u, hash_digest const& target_category,
                      coin_selection_result& result) {
    if ( !u.token_data().has_value()) return;
    auto const& token = u.token_data().value();

    if (std::holds_alternative<fungible>(token.data)) {
        if (token.id != target_category) {
            result.collateral_fts[token.id] +=
                uint64_t(std::get<fungible>(token.data).amount);
        }
    } else if (std::holds_alternative<both_kinds>(token.data)) {
        auto const& bk = std::get<both_kinds>(token.data);
        if (token.id != target_category) {
            result.collateral_fts[token.id] += uint64_t(bk.fungible_part.amount);
        }
        result.collateral_nfts.emplace_back(token_data_t{token.id, bk.non_fungible_part});
    } else {
        // pure non_fungible
        result.collateral_nfts.emplace_back(token);
    }
}

// -- Fee estimation --

uint64_t estimate_fee(size_t num_inputs, size_t outputs_size) {
    auto const size = base_tx_size + (num_inputs * approx_input_size) + outputs_size;
    return size * sats_per_byte;
}

// -- Transaction building helpers --

constexpr uint32_t tx_version = 2;
constexpr uint32_t tx_locktime = 0;

chain::input make_placeholder_input(chain::output_point const& point) {
    auto const ops = chain::script::to_pay_public_key_hash_pattern_unlocking_placeholder(71, 33);
    chain::script placeholder_script;
    placeholder_script.from_operations(ops);
    return chain::input{point, std::move(placeholder_script), max_input_sequence};
}

chain::script make_p2pkh_script(payment_address const& addr) {
    auto ops = chain::script::to_pay_public_key_hash_pattern(addr.hash20());
    chain::script s;
    s.from_operations(ops);
    return s;
}

chain::output make_bch_output(uint64_t amount, payment_address const& addr) {
    return chain::output{amount, make_p2pkh_script(addr), std::nullopt};
}

chain::output make_token_output(uint64_t bch_amount, payment_address const& addr, token_data_t token) {
    return chain::output{bch_amount, make_p2pkh_script(addr), std::move(token)};
}

// -- Template planning helpers --

bool is_p2pkh(payment_address const& addr) {
    bool const p2kh_version = addr.version() == payment_address::mainnet_p2kh
                           || addr.version() == payment_address::testnet_p2kh;
    return p2kh_version && addr.hash_span().size() == short_hash_size;
}

// Serialized size of a P2PKH output carrying `td`.
// A token-carrying output holds the token prefix byte and the token payload
// in its script wrapper, which approx_output_size does not count.
size_t output_size(token_data_t const& td) {
    size_t const p2pkh_script_size = 25;
    size_t const wrapper_size = 1 + token::encoding::serialized_size(td) + p2pkh_script_size;
    return 8 + kth::size_variable_integer(wrapper_size) + wrapper_size;
}

size_t output_size(token_data_opt const& td) {
    return td.has_value() ? output_size(*td) : approx_output_size;
}

// Minimum BCH for a P2PKH output carrying `td`: the larger of the wallet
// floor (`token_dust_limit`, 800 sats) and the size-based protocol dust
// threshold `3 * (output_size + approx_input_size)` (BCHN GetDustThreshold
// at dustRelayFee = 1000 sats/kB). Fungible outputs and NFTs with up to
// 49-byte commitments stay at 800 sats; longer commitments scale up (801 at
// 50 bytes, 843 at 64 bytes, 1035 at 128 bytes).
uint64_t token_dust_for(token_data_t const& td) {
    uint64_t const protocol_dust = uint64_t(3) * (output_size(td) + approx_input_size);
    return std::max(token_dust_limit, protocol_dust);
}

// An output of a template before it is built.
struct planned_output {
    uint64_t amount;
    payment_address address;
    token_data_opt token;
};

// The BCH the planned outputs carry and their serialized size.
struct planned_cost {
    uint64_t amount = 0;
    size_t size = 0;
};

planned_cost cost_of(std::vector<planned_output> const& outputs) {
    planned_cost cost;
    for (auto const& out : outputs) {
        cost.amount += out.amount;
        cost.size += output_size(out.token);
    }
    return cost;
}

// One output to `change_address` for each collateral fungible total and each
// collateral NFT of the selection, carrying at least its size-based dust
// minimum. Spending a UTXO without them would burn its tokens.
std::vector<planned_output> plan_collateral(coin_selection_result const& sel,
                                            payment_address const& change_address) {
    std::vector<planned_output> outputs;
    outputs.reserve(sel.collateral_fts.size() + sel.collateral_nfts.size());
    for (auto const& [category, amount] : sel.collateral_fts) {
        token_data_t td{category, fungible{amount_t(amount)}};
        auto const dust = token_dust_for(td);
        outputs.push_back({dust, change_address, std::move(td)});
    }
    for (auto const& token : sel.collateral_nfts) {
        auto const dust = token_dust_for(token);
        outputs.push_back({dust, change_address, token});
    }
    return outputs;
}

// Builds a template that spends the selected UTXOs into the planned outputs,
// adding BCH change to `change_address` when what is left after the fee of
// its own output is not below bch_dust_limit; less is left to the fee.
// Precondition: the selection covers the planned outputs and their fee.
tx_template_result build_template(std::vector<utxo> const& available_utxos,
                                  coin_selection_result const& sel,
                                  std::vector<planned_output> outputs,
                                  payment_address const& change_address) {
    auto const cost = cost_of(outputs);
    size_t const size_with_change = base_tx_size
        + (sel.selected_indices.size() * approx_input_size)
        + cost.size + approx_output_size;
    uint64_t const fee_with_change = size_with_change * sats_per_byte;
    if (sel.total_selected_bch >= cost.amount + fee_with_change + bch_dust_limit) {
        outputs.push_back({sel.total_selected_bch - cost.amount - fee_with_change, change_address, std::nullopt});
    }

    chain::transaction::ins inputs;
    std::vector<uint32_t> selected_utxo_indices;
    for (auto const idx : sel.selected_indices) {
        inputs.push_back(make_placeholder_input(available_utxos[idx].point()));
        selected_utxo_indices.push_back(uint32_t(idx));
    }

    chain::transaction::outs outs;
    payment_address::list output_addresses;
    std::vector<uint64_t> output_amounts;
    for (auto& out : outputs) {
        outs.emplace_back(out.amount, make_p2pkh_script(out.address), std::move(out.token));
        output_addresses.push_back(out.address);
        output_amounts.push_back(out.amount);
    }

    return std::make_tuple(
        chain::transaction(tx_version, tx_locktime, std::move(inputs), std::move(outs)),
        std::move(selected_utxo_indices),
        std::move(output_addresses),
        std::move(output_amounts)
    );
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// 1. select_utxos
// ---------------------------------------------------------------------------

std::expected<coin_selection_result, std::error_code>
select_utxos(
    std::vector<utxo> const& available_utxos,
    uint64_t amount,
    size_t outputs_size,
    hash_digest const& category,
    coin_selection_strategy strategy
) {
    bool const selecting_bch = (category == bch_id);

    if (selecting_bch) {
        // ----- BCH selection -----
        coin_selection_result result{};

        for (size_t i = 0; i < available_utxos.size(); ++i) {
            auto const& u = available_utxos[i];

            auto const fee = estimate_fee(result.selected_indices.size(), outputs_size);
            if (result.total_selected_bch >= amount + fee) {
                result.estimated_size = base_tx_size + (result.selected_indices.size() * approx_input_size) + outputs_size;
                return result;
            }

            if (strategy == coin_selection_strategy::clean) {
                // Clean mode: skip UTXOs that carry tokens.
                if ( !is_bch_only(u)) continue;
            }

            result.total_selected_bch += u.amount();
            result.selected_indices.push_back(i);

            if (strategy == coin_selection_strategy::mixed) {
                track_collateral(u, bch_id, result);
            }
        }

        // Final check after loop
        auto const fee = estimate_fee(result.selected_indices.size(), outputs_size);
        if (result.total_selected_bch >= amount + fee) {
            result.estimated_size = base_tx_size + (result.selected_indices.size() * approx_input_size) + outputs_size;
            return result;
        }
        return std::unexpected(error::insufficient_amount);
    }

    // ----- Token selection (two-phase in clean, single-pass in mixed) -----
    return select_utxos_both(available_utxos, 0, category, amount, outputs_size, strategy);
}

// ---------------------------------------------------------------------------
// 2. select_utxos_send_all
// ---------------------------------------------------------------------------

std::expected<coin_selection_result, std::error_code>
select_utxos_send_all(
    std::vector<utxo> const& available_utxos,
    size_t outputs_size,
    hash_digest const& category
) {
    bool const selecting_bch = (category == bch_id);
    coin_selection_result result{};

    if (selecting_bch) {
        // Send all BCH: select all BCH-only UTXOs (clean behavior).
        for (size_t i = 0; i < available_utxos.size(); ++i) {
            auto const& u = available_utxos[i];
            if ( !is_bch_only(u)) continue;

            result.total_selected_bch += u.amount();
            result.selected_indices.push_back(i);
        }

        if (result.selected_indices.empty()) {
            return std::unexpected(error::insufficient_amount);
        }

        auto const fee = estimate_fee(result.selected_indices.size(), outputs_size);

        if (result.total_selected_bch <= fee) {
            return std::unexpected(error::insufficient_amount);
        }

        // The effective amount is total - fee (caller uses total_selected_bch - fee).
        result.estimated_size = base_tx_size + (result.selected_indices.size() * approx_input_size) + outputs_size;
        return result;
    }

    // Send all of a specific token: select all UTXOs with that token.
    for (size_t i = 0; i < available_utxos.size(); ++i) {
        auto const& u = available_utxos[i];

        if (has_target_fungible(u, category)) {
            result.total_selected_token += get_fungible_amount(u);
            result.total_selected_bch += u.amount();  // dust BCH from token UTXOs
            result.selected_indices.push_back(i);
            track_nft_from_both_kinds(u, result);
        }
    }

    if (result.selected_indices.empty()) {
        return std::unexpected(error::insufficient_amount);
    }

    // We also need BCH-only UTXOs to cover the fee (token UTXOs usually
    // only carry dust amounts).
    for (size_t i = 0; i < available_utxos.size(); ++i) {
        // Skip already selected
        if (std::find(result.selected_indices.begin(),
                      result.selected_indices.end(), i) != result.selected_indices.end()) {
            continue;
        }

        auto const& u = available_utxos[i];
        if ( !is_bch_only(u)) continue;

        auto const fee = estimate_fee(result.selected_indices.size(), outputs_size);
        // We need enough BCH to cover fee + dust for the token output
        if (result.total_selected_bch >= fee + token_dust_limit) break;

        result.total_selected_bch += u.amount();
        result.selected_indices.push_back(i);
    }

    auto const fee = estimate_fee(result.selected_indices.size(), outputs_size);

    if (result.total_selected_bch < fee + token_dust_limit) {
        return std::unexpected(error::insufficient_amount);
    }

    result.estimated_size = base_tx_size + (result.selected_indices.size() * approx_input_size) + outputs_size;
    return result;
}

// ---------------------------------------------------------------------------
// 3. select_utxos_both
// ---------------------------------------------------------------------------

std::expected<coin_selection_result, std::error_code>
select_utxos_both(
    std::vector<utxo> const& available_utxos,
    uint64_t bch_amount,
    hash_digest const& token_category,
    uint64_t token_amount,
    size_t outputs_size,
    coin_selection_strategy strategy
) {
    // precondition: token_category must not be bch_id
    if (token_category == bch_id) {
        return std::unexpected(error::operation_failed);
    }

    coin_selection_result result{};

    if (strategy == coin_selection_strategy::clean) {
        // ----- CLEAN: two-phase selection -----

        // Phase 1: Select UTXOs with ONLY the target fungible token.
        size_t token_inputs_size = 0;

        for (size_t i = 0; i < available_utxos.size(); ++i) {
            if (result.total_selected_token >= token_amount) break;

            auto const& u = available_utxos[i];
            if ( !has_target_fungible(u, token_category)) continue;

            result.total_selected_token += get_fungible_amount(u);
            result.total_selected_bch += u.amount();  // dust BCH
            result.selected_indices.push_back(i);
            token_inputs_size += approx_input_size;
            track_nft_from_both_kinds(u, result);
        }

        if (result.total_selected_token < token_amount) {
            return std::unexpected(error::insufficient_amount);
        }

        // Phase 2: Select BCH-only UTXOs for remaining BCH needs + fees.
        size_t num_bch_inputs = 0;

        for (size_t i = 0; i < available_utxos.size(); ++i) {
            // Skip already selected
            if (std::find(result.selected_indices.begin(),
                          result.selected_indices.end(), i) != result.selected_indices.end()) {
                continue;
            }

            auto const& u = available_utxos[i];

            auto const bch_inputs_size = num_bch_inputs * approx_input_size;
            auto const estimated_size = base_tx_size + token_inputs_size + bch_inputs_size + outputs_size;
            auto const estimated_fee = estimated_size * sats_per_byte;
            // Reserve token_dust_limit for the token output (dust BCH that must accompany it).
            auto const total_bch_needed = bch_amount + estimated_fee + token_dust_limit;

            if (result.total_selected_bch >= total_bch_needed) break;

            // Clean mode: only BCH-only UTXOs
            if ( !is_bch_only(u)) continue;

            result.total_selected_bch += u.amount();
            result.selected_indices.push_back(i);
            ++num_bch_inputs;
        }

        // Final fee check
        auto const bch_inputs_size = num_bch_inputs * approx_input_size;
        auto const estimated_size = base_tx_size + token_inputs_size + bch_inputs_size + outputs_size;
        auto const estimated_fee = estimated_size * sats_per_byte;
        auto const total_bch_needed = bch_amount + estimated_fee + token_dust_limit;

        if (result.total_selected_bch < total_bch_needed) {
            return std::unexpected(error::insufficient_amount);
        }

        result.estimated_size = estimated_size;
        return result;
    }

    // ----- MIXED: single-pass selection -----
    // Sort a copy of indices by ranking:
    //   0: target category with fungible amount (pure fungible or both_kinds)
    //   1: BCH-only (by BCH amount descending)
    //   2: other-category fungible
    //   3: other-category both_kinds
    //   4: NFT (pure non-fungible)
    std::vector<size_t> indices(available_utxos.size());
    std::iota(indices.begin(), indices.end(), 0);

    std::sort(indices.begin(), indices.end(),
        [&](size_t a_idx, size_t b_idx) {
            auto const& a = available_utxos[a_idx];
            auto const& b = available_utxos[b_idx];

            auto rank = [&](utxo const& u) -> int {
                if ( !u.token_data().has_value()) return 1;
                auto const& token = u.token_data().value();
                if (std::holds_alternative<fungible>(token.data)) {
                    return (token.id == token_category) ? 0 : 2;
                }
                if (std::holds_alternative<both_kinds>(token.data)) {
                    return (token.id == token_category) ? 0 : 3;
                }
                return 4;  // pure NFT
            };

            auto const ra = rank(a);
            auto const rb = rank(b);
            if (ra != rb) return ra < rb;

            // Within target fungible, sort by token amount descending
            if (ra == 0) {
                return get_fungible_amount(a) > get_fungible_amount(b);
            }
            // Otherwise sort by BCH amount descending
            return a.amount() > b.amount();
        });

    for (auto const i : indices) {
        auto const& u = available_utxos[i];

        auto const estimated_size = base_tx_size
            + (result.selected_indices.size() * approx_input_size)
            + outputs_size;
        auto const estimated_fee = estimated_size * sats_per_byte;
        // Reserve token_dust_limit for the token output (dust BCH that must accompany it).
        auto const total_bch_needed = bch_amount + estimated_fee + token_dust_limit;

        bool const need_more_bch = result.total_selected_bch < total_bch_needed;
        bool const need_more_token = result.total_selected_token < token_amount;

        if ( !need_more_bch && !need_more_token) break;

        if (need_more_bch) {
            // Need BCH: take this UTXO regardless of what it carries
            result.total_selected_bch += u.amount();
            result.selected_indices.push_back(i);

            if (has_target_fungible(u, token_category)) {
                result.total_selected_token += get_fungible_amount(u);
                track_nft_from_both_kinds(u, result);
            } else {
                track_collateral(u, token_category, result);
            }
        } else if (need_more_token) {
            // Only need tokens: only take if it has the target token
            if (has_target_fungible(u, token_category)) {
                result.total_selected_token += get_fungible_amount(u);
                result.total_selected_bch += u.amount();
                result.selected_indices.push_back(i);
                track_nft_from_both_kinds(u, result);
            }
        }
    }

    // Final check
    auto const estimated_size = base_tx_size
        + (result.selected_indices.size() * approx_input_size)
        + outputs_size;
    auto const estimated_fee = estimated_size * sats_per_byte;
    auto const total_bch_needed = bch_amount + estimated_fee + token_dust_limit;

    if (result.total_selected_bch < total_bch_needed || result.total_selected_token < token_amount) {
        return std::unexpected(error::insufficient_amount);
    }

    result.estimated_size = estimated_size;
    return result;
}

// ---------------------------------------------------------------------------
// 4. create_token_split_tx_template
// ---------------------------------------------------------------------------

// Size estimates specific to token split transactions.
constexpr size_t split_approx_input_size = 149;
constexpr size_t split_approx_output_size_p2pkh = 34;
constexpr size_t split_approx_output_size_token = 73;

std::expected<token_split_result, std::error_code>
create_token_split_tx_template(
    chain::output_point::list const& outpoints_to_split,
    std::vector<chain::utxo> const& available_utxos,
    payment_address const& destination_address
) {
    // precondition: outpoints_to_split must not be empty
    if (outpoints_to_split.empty()) {
        return std::unexpected(error::empty_utxo_list);
    }

    // precondition: outpoints_to_split must not contain duplicates
    {
        boost::unordered_flat_set<chain::point> seen;
        for (auto const& outpoint : outpoints_to_split) {
            if ( !seen.insert(outpoint).second) {
                return std::unexpected(error::operation_failed);
            }
        }
    }

    // precondition: all outpoints in outpoints_to_split must be present in available_utxos (checked during processing)

    // Build a map of outpoints -> UTXOs for fast lookup.
    boost::unordered_flat_map<chain::point, utxo> utxo_map;
    for (auto const& u : available_utxos) {
        utxo_map[u.point()] = u;
    }

    // Collect the UTXOs to split and accumulate totals.
    std::vector<utxo> utxos_to_split;
    uint64_t total_bch = 0;
    boost::unordered_flat_map<hash_digest, uint64_t> token_amounts;  // category -> total amount

    for (auto const& outpoint : outpoints_to_split) {
        auto it = utxo_map.find(outpoint);
        if (it == utxo_map.end()) {
            return std::unexpected(error::utxo_not_found);
        }

        auto const& u = it->second;
        utxos_to_split.push_back(u);
        total_bch += u.amount();

        if (u.token_data()) {
            auto const& token = u.token_data().value();
            if (std::holds_alternative<fungible>(token.data)) {
                token_amounts[token.id] += uint64_t(std::get<fungible>(token.data).amount);
            } else {
                // NFT/both-kinds tokens are not supported yet.
                return std::unexpected(error::operation_failed);
            }
        }
    }

    // Create inputs with placeholder scripts.
    chain::transaction::ins inputs;
    for (auto const& u : utxos_to_split) {
        inputs.push_back(make_placeholder_input(u.point()));
    }

    // Estimate transaction size and fee.
    // First estimate without BCH change output, then add it if there's excess.
    size_t const base_estimated_size = base_tx_size
        + (inputs.size() * split_approx_input_size)
        + (token_amounts.size() * split_approx_output_size_token);

    uint64_t const bch_for_tokens = token_amounts.size() * token_dust_limit;

    // Try with BCH change output included.
    size_t const size_with_bch_output = base_estimated_size + split_approx_output_size_p2pkh;
    uint64_t const fee_with_bch_output = size_with_bch_output * sats_per_byte;

    uint64_t bch_remaining;
    uint64_t estimated_fee;

    if (total_bch >= bch_for_tokens + fee_with_bch_output &&
        total_bch - bch_for_tokens - fee_with_bch_output > 0) {
        // There's excess BCH — include the change output in the fee estimate.
        estimated_fee = fee_with_bch_output;
        bch_remaining = total_bch - bch_for_tokens - estimated_fee;
    } else {
        // No excess BCH — don't count the change output in the fee.
        estimated_fee = base_estimated_size * sats_per_byte;
        if (total_bch < bch_for_tokens + estimated_fee) {
            return std::unexpected(error::insufficient_fee);
        }
        bch_remaining = total_bch - bch_for_tokens - estimated_fee;
    }

    // Create outputs.
    chain::transaction::outs outputs;
    payment_address::list output_addresses;
    std::vector<uint64_t> output_amounts;

    // One output per token category: consolidated tokens + dust BCH.
    for (auto const& [category, amount] : token_amounts) {
        token_data_t td{category, fungible{amount_t(amount)}};
        outputs.push_back(make_token_output(token_dust_limit, destination_address, std::move(td)));
        output_addresses.push_back(destination_address);
        output_amounts.push_back(token_dust_limit);
    }

    // BCH-only output with the freed excess BCH.
    // If below dust threshold, absorb as extra fee instead of creating
    // a non-standard output that nodes would reject.
    if (bch_remaining >= bch_dust_limit) {
        outputs.push_back(make_bch_output(bch_remaining, destination_address));
        output_addresses.push_back(destination_address);
        output_amounts.push_back(bch_remaining);
    }

    if (outputs.empty()) {
        return std::unexpected(error::operation_failed);
    }

    return std::make_tuple(
        chain::transaction(tx_version, tx_locktime, std::move(inputs), std::move(outputs)),
        std::move(output_addresses),
        std::move(output_amounts)
    );
}

// ---------------------------------------------------------------------------
// 5. create_tx_template
// ---------------------------------------------------------------------------

std::vector<double> make_change_ratios(size_t change_count) {
    std::vector<double> ratios(change_count, 0.0);
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_real_distribution<> dis(0, 1);
    std::generate(ratios.begin(), ratios.end(), [&gen, &dis]() { return dis(gen); });
    double const sum = std::accumulate(ratios.begin(), ratios.end(), 0.0);
    std::transform(ratios.begin(), ratios.end(), ratios.begin(), [sum](double v) { return v / sum; });
    return ratios;
}

namespace {

struct planned_change {
    payment_address address;
    uint64_t amount;
};

struct change_candidate {
    payment_address address;
    double ratio;
};

// Fee of one destination output plus `n_change` change outputs.
// base_tx_size already holds the one-byte compact sizes.
uint64_t fee_for_change(size_t input_count, size_t n_change) {
    return (base_tx_size
        + input_count * approx_input_size
        + (n_change + 1) * approx_output_size) * sats_per_byte;
}

// Change outputs for the BCH left after `amount_to_send`.
//
// The fee counts only outputs this plan keeps. A share below bch_dust_limit
// is dropped and the fee is estimated again, so those satoshis are not left
// on an output the transaction does not create. Addresses come off the end
// while the selected inputs cannot pay the fee. When no share stays at or
// above the dust limit, one output goes to the first change address if that
// output clears the limit. The last share is what the earlier shares did not
// take. If those shares already exceed the change, the result is invalid_change.
std::expected<std::vector<planned_change>, std::error_code> plan_change(
    uint64_t selected_bch,
    size_t input_count,
    uint64_t amount_to_send,
    std::vector<payment_address> const& change_addresses,
    std::vector<double> const& change_ratios
) {
    std::vector<change_candidate> active;
    active.reserve(change_addresses.size());
    for (size_t i = 0; i < change_addresses.size(); ++i) {
        active.push_back(change_candidate{change_addresses[i], change_ratios[i]});
    }

    while (true) {
        uint64_t fee = fee_for_change(input_count, active.size());
        while (selected_bch < amount_to_send + fee) {
            if (active.empty()) {
                return std::unexpected(error::insufficient_amount);
            }
            active.pop_back();
            fee = fee_for_change(input_count, active.size());
        }
        if (active.empty()) {
            return std::vector<planned_change>{};
        }

        uint64_t const total_change = selected_bch - amount_to_send - fee;
        if (active.size() == 1) {
            if (total_change < bch_dust_limit) {
                return std::vector<planned_change>{};
            }
            return std::vector<planned_change>{
                planned_change{active.front().address, total_change}
            };
        }

        double ratio_sum = 0.0;
        for (auto const& candidate : active) {
            ratio_sum += candidate.ratio;
        }

        struct drafted_share {
            change_candidate candidate;
            uint64_t amount;
        };
        std::vector<drafted_share> kept;
        if (ratio_sum > 0.0) {
            uint64_t accumulated = 0;
            for (size_t i = 0; i < active.size(); ++i) {
                uint64_t change_amount = uint64_t(total_change * (active[i].ratio / ratio_sum));
                if (i + 1 == active.size()) {
                    if (accumulated > total_change) {
                        return std::unexpected(error::invalid_change);
                    }
                    change_amount = total_change - accumulated;
                }
                if (change_amount >= bch_dust_limit) {
                    kept.push_back(drafted_share{active[i], change_amount});
                }
                accumulated += change_amount;
            }
        }

        if (kept.size() == active.size()) {
            std::vector<planned_change> planned;
            planned.reserve(kept.size());
            for (auto const& share : kept) {
                planned.push_back(planned_change{share.candidate.address, share.amount});
            }
            return planned;
        }
        if ( !kept.empty()) {
            // Estimate the fee again for the shares that cleared the dust limit.
            active.clear();
            active.reserve(kept.size());
            for (auto const& share : kept) {
                active.push_back(share.candidate);
            }
            continue;
        }

        // No proportional share stayed payable. One output to the first
        // change address if that output clears the dust limit.
        uint64_t const one_fee = fee_for_change(input_count, 1);
        if (selected_bch < amount_to_send + one_fee) {
            return std::vector<planned_change>{};
        }
        uint64_t const one_change = selected_bch - amount_to_send - one_fee;
        if (one_change < bch_dust_limit) {
            return std::vector<planned_change>{};
        }
        return std::vector<planned_change>{
            planned_change{change_addresses.front(), one_change}
        };
    }
}

} // namespace

std::expected<tx_template_result, std::error_code>
create_tx_template(
    std::vector<chain::utxo> available_utxos,
    uint64_t amount_to_send,
    payment_address const& destination_address,
    std::vector<payment_address> const& change_addresses,
    std::vector<double> const& change_ratios,
    coin_selection_algorithm selection_algo
) {
    if (available_utxos.empty()) {
        return std::unexpected(error::empty_utxo_list);
    }
    if (change_addresses.empty()) {
        return std::unexpected(error::invalid_change);
    }
    if (change_ratios.size() != change_addresses.size()) {
        return std::unexpected(error::invalid_change);
    }
    for (auto const r : change_ratios) {
        if ( !std::isfinite(r) || r < 0.0) {
            return std::unexpected(error::invalid_change);
        }
    }
    auto const ratios_sum = std::accumulate(change_ratios.begin(), change_ratios.end(), 0.0);
    if (ratios_sum < 0.999 || ratios_sum > 1.001) {
        return std::unexpected(error::invalid_change);
    }

    bool const send_all = amount_to_send == 0 ||
        selection_algo == coin_selection_algorithm::send_all;

    if ( !send_all && amount_to_send < bch_dust_limit) {
        return std::unexpected(error::insufficient_amount);
    }

    if (send_all && change_addresses.size() > 1) {
        return std::unexpected(error::invalid_change);
    }

    // Remember original positions before sorting.
    boost::unordered_flat_map<chain::point, uint32_t> utxo_positions;
    for (size_t i = 0; i < available_utxos.size(); ++i) {
        utxo_positions[available_utxos[i].point()] = uint32_t(i);
    }

    // Sort UTXOs if needed.
    if (selection_algo == coin_selection_algorithm::smallest_first) {
        std::sort(available_utxos.begin(), available_utxos.end(),
            [](chain::utxo const& a, chain::utxo const& b) { return a.amount() < b.amount(); });
    } else if (selection_algo == coin_selection_algorithm::largest_first) {
        std::sort(available_utxos.begin(), available_utxos.end(),
            [](chain::utxo const& a, chain::utxo const& b) { return a.amount() > b.amount(); });
    }

    // Select UTXOs for BCH only, using clean mode (never touches token UTXOs).
    // WARNING: if category is changed from bch_id to a token, or if strategy
    // is changed to mixed, collateral token outputs will be created but their
    // BCH cost (token_dust_limit each) is not deducted from the change
    // calculation, producing an invalid transaction.
    // See: https://github.com/k-nuth/kth/issues/206
    //
    // Send-all pays one destination output. A send that also asked for change
    // is retried with one fewer change output when the inputs cannot pay that
    // fee, down to the destination alone.
    size_t fee_outputs = send_all ? 0 : change_addresses.size();
    std::expected<coin_selection_result, std::error_code> selection{
        std::unexpected(error::insufficient_amount)};
    while (true) {
        size_t const output_count = fee_outputs + 1;
        size_t const outputs_size = output_count * approx_output_size;
        selection = send_all
            ? select_utxos_send_all(available_utxos, outputs_size, bch_id)
            : select_utxos(available_utxos, amount_to_send, outputs_size, bch_id, coin_selection_strategy::clean);
        if (selection) {
            break;
        }
        if (send_all || fee_outputs == 0) {
            return std::unexpected(selection.error());
        }
        --fee_outputs;
    }

    auto const& sel = *selection;
    auto const estimated_fee = sel.estimated_size * sats_per_byte;

    // In send_all mode, the effective amount is total - fee.
    uint64_t const effective_amount = send_all
        ? sel.total_selected_bch - estimated_fee
        : amount_to_send;

    if (effective_amount < bch_dust_limit) {
        return std::unexpected(error::insufficient_amount);
    }

    // Build inputs and track original indices.
    chain::transaction::ins inputs;
    std::vector<uint32_t> selected_utxo_indices;

    for (auto const idx : sel.selected_indices) {
        auto const& u = available_utxos[idx];
        inputs.push_back(make_placeholder_input(u.point()));

        auto const it = utxo_positions.find(u.point());
        if (it != utxo_positions.end()) {
            selected_utxo_indices.push_back(it->second);
        }
    }

    // Build outputs.
    chain::transaction::outs outputs;
    payment_address::list output_addresses;
    std::vector<uint64_t> output_amounts;

    // Destination output.
    outputs.push_back(make_bch_output(effective_amount, destination_address));
    output_addresses.push_back(destination_address);
    output_amounts.push_back(effective_amount);

    // Change outputs (only when not send_all). The fee is the one plan_change
    // computes for the outputs it keeps, not the fee selection assumed.
    if ( !send_all) {
        auto const planned = plan_change(
            sel.total_selected_bch,
            sel.selected_indices.size(),
            amount_to_send,
            change_addresses,
            change_ratios);
        if ( !planned) {
            return std::unexpected(planned.error());
        }
        for (auto const& change : *planned) {
            outputs.push_back(make_bch_output(change.amount, change.address));
            output_addresses.push_back(change.address);
            output_amounts.push_back(change.amount);
        }
    }

    // Collateral token change outputs (tokens picked up incidentally).
    if ( !sel.collateral_fts.empty() || !sel.collateral_nfts.empty()) {
        auto const& change_address = change_addresses[0];

        for (auto const& [category, amount] : sel.collateral_fts) {
            token_data_t td{category, fungible{amount_t(amount)}};
            outputs.push_back(make_token_output(token_dust_limit, change_address, std::move(td)));
            output_addresses.push_back(change_address);
            output_amounts.push_back(token_dust_limit);
        }

        for (auto const& token : sel.collateral_nfts) {
            outputs.push_back(make_token_output(token_dust_limit, change_address, token));
            output_addresses.push_back(change_address);
            output_amounts.push_back(token_dust_limit);
        }
    }

    return std::make_tuple(
        chain::transaction(tx_version, tx_locktime, std::move(inputs), std::move(outputs)),
        std::move(selected_utxo_indices),
        std::move(output_addresses),
        std::move(output_amounts)
    );
}

std::expected<tx_template_result, std::error_code>
create_tx_template(
    std::vector<chain::utxo> available_utxos,
    uint64_t amount_to_send,
    payment_address const& destination_address,
    std::vector<payment_address> const& change_addresses,
    coin_selection_algorithm selection_algo
) {
    return create_tx_template(
        std::move(available_utxos),
        amount_to_send,
        destination_address,
        change_addresses,
        make_change_ratios(change_addresses.size()),
        selection_algo
    );
}

// ---------------------------------------------------------------------------
// 6. create_token_tx_template
// ---------------------------------------------------------------------------

std::expected<tx_template_result, std::error_code>
create_token_tx_template(
    std::vector<chain::utxo> const& available_utxos,
    hash_digest const& token_category,
    uint64_t token_amount,
    payment_address const& destination_address,
    payment_address const& change_address,
    uint64_t destination_satoshis,
    coin_selection_strategy strategy
) {
    if (available_utxos.empty()) {
        return std::unexpected(error::empty_utxo_list);
    }
    if ( ! is_p2pkh(destination_address) || ! is_p2pkh(change_address)) {
        return std::unexpected(error::address_unsupported_type);
    }
    if (token_category == bch_id) {
        return std::unexpected(error::token_invalid_category);
    }
    if (token_amount == 0) {
        return std::unexpected(error::token_fungible_only_amount_zero);
    }
    // A fungible amount is a VM number: 1 to INT64_MAX.
    if (token_amount > uint64_t(std::numeric_limits<int64_t>::max())) {
        return std::unexpected(error::token_amount_overflow);
    }
    token_data_t const sent{token_category, fungible{amount_t(token_amount)}};
    if (destination_satoshis < token_dust_for(sent)) {
        return std::unexpected(error::dusty_transaction);
    }
    if (destination_satoshis > max_money()) {
        return std::unexpected(error::out_of_range);
    }

    // Tell a wallet short of the token from one short of BCH.
    uint64_t available_tokens = 0;
    for (auto const& u : available_utxos) {
        if (available_tokens >= token_amount) break;
        if (has_target_fungible(u, token_category)) {
            available_tokens += get_fungible_amount(u);
        }
    }
    if (available_tokens < token_amount) {
        return std::unexpected(error::token_fungible_insufficient);
    }

    // The selection reserves token_dust_limit for one token output and counts
    // `outputs_size` bytes of outputs, without requiring room for BCH change.
    // The outputs depend on the UTXOs selected (token change, both_kinds NFTs,
    // and in mixed mode collateral), so selection repeats for the planned
    // outputs and their fee until the inputs cover them.
    uint64_t bch_amount = destination_satoshis - token_dust_limit;
    size_t outputs_size = output_size(sent);

    for (size_t round = 0; round <= available_utxos.size(); ++round) {
        auto const selection = select_utxos_both(
            available_utxos, bch_amount, token_category, token_amount, outputs_size, strategy);
        if ( ! selection) {
            return std::unexpected(selection.error());
        }
        auto const& sel = *selection;

        std::vector<planned_output> outputs;
        outputs.push_back({destination_satoshis, destination_address, sent});
        if (sel.total_selected_token > token_amount) {
            token_data_t change_token{token_category, fungible{amount_t(sel.total_selected_token - token_amount)}};
            auto const dust = token_dust_for(change_token);
            outputs.push_back({dust, change_address, std::move(change_token)});
        }
        auto collateral = plan_collateral(sel, change_address);
        outputs.insert(outputs.end(),
            std::make_move_iterator(collateral.begin()),
            std::make_move_iterator(collateral.end()));

        auto const cost = cost_of(outputs);
        size_t const size_without_change = base_tx_size
            + (sel.selected_indices.size() * approx_input_size) + cost.size;
        if (sel.total_selected_bch >= cost.amount + (size_without_change * sats_per_byte)) {
            return build_template(available_utxos, sel, std::move(outputs), change_address);
        }

        // Ask for the planned outputs without requiring room for BCH change.
        bch_amount = cost.amount - token_dust_limit;
        outputs_size = cost.size;
    }
    return std::unexpected(error::insufficient_amount);
}

// ---------------------------------------------------------------------------
// 7. create_nft_tx_template
// ---------------------------------------------------------------------------

std::expected<tx_template_result, std::error_code>
create_nft_tx_template(
    std::vector<chain::utxo> const& available_utxos,
    chain::output_point const& nft_outpoint,
    payment_address const& destination_address,
    payment_address const& change_address,
    std::optional<uint64_t> destination_satoshis
) {
    if (available_utxos.empty()) {
        return std::unexpected(error::empty_utxo_list);
    }
    if ( ! is_p2pkh(destination_address) || ! is_p2pkh(change_address)) {
        return std::unexpected(error::address_unsupported_type);
    }

    auto const nft_utxo = std::find_if(available_utxos.begin(), available_utxos.end(),
        [&](utxo const& u) { return u.point() == nft_outpoint; });
    if (nft_utxo == available_utxos.end()) {
        return std::unexpected(error::utxo_not_found);
    }
    if ( ! nft_utxo->token_data().has_value() || ! has_nft(*nft_utxo->token_data())) {
        return std::unexpected(error::token_missing_nft);
    }
    auto const& token = *nft_utxo->token_data();
    token_data_t const nft_output{token.id, get_nft(token)};
    uint64_t const min_satoshis = token_dust_for(nft_output);
    uint64_t const dest_sats = destination_satoshis.value_or(min_satoshis);
    if (dest_sats < min_satoshis) {
        return std::unexpected(error::dusty_transaction);
    }
    if (dest_sats > max_money()) {
        return std::unexpected(error::out_of_range);
    }

    // The NFT goes to the destination alone; the fungible amount of a
    // both_kinds UTXO goes back as token change, or it would be burned.
    std::vector<planned_output> outputs;
    outputs.push_back({dest_sats, destination_address, nft_output});
    if (std::holds_alternative<both_kinds>(token.data)) {
        token_data_t change_token{token.id, std::get<both_kinds>(token.data).fungible_part};
        auto const dust = token_dust_for(change_token);
        outputs.push_back({dust, change_address, std::move(change_token)});
    }
    auto const cost = cost_of(outputs);

    coin_selection_result sel{};
    sel.selected_indices.push_back(size_t(nft_utxo - available_utxos.begin()));
    sel.total_selected_bch = nft_utxo->amount();

    // BCH-only UTXOs pay only what the NFT UTXO cannot cover of the planned
    // outputs and the fee without BCH change; build_template still adds BCH
    // change when the selected inputs leave enough.
    auto const needed_bch = [&]() {
        size_t const tx_size = base_tx_size
            + (sel.selected_indices.size() * approx_input_size)
            + cost.size;
        return cost.amount + (tx_size * sats_per_byte);
    };

    for (size_t i = 0; i < available_utxos.size() && sel.total_selected_bch < needed_bch(); ++i) {
        auto const& u = available_utxos[i];
        if ( ! is_bch_only(u)) continue;
        if (u.amount() <= approx_input_size * sats_per_byte) continue;
        sel.total_selected_bch += u.amount();
        sel.selected_indices.push_back(i);
    }

    if (sel.total_selected_bch < needed_bch()) {
        return std::unexpected(error::insufficient_amount);
    }

    return build_template(available_utxos, sel, std::move(outputs), change_address);
}

} // namespace kth::domain::wallet
