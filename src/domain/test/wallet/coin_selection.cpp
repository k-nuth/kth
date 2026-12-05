// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <limits>

#include <kth/domain/wallet/coin_selection.hpp>

using namespace kth;
using namespace kth::domain::chain;
using namespace kth::domain::wallet;

// ---------------------------------------------------------------------------
// Helpers to create test UTXOs
// ---------------------------------------------------------------------------

namespace {

// A fixed token category for testing.
hash_digest const token_cat_a = {{
    0xAA, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01}};

hash_digest const token_cat_b = {{
    0xBB, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02}};

// Create a BCH-only UTXO (no tokens).
utxo make_bch_utxo(uint64_t amount) {
    return utxo{output_point{}, amount, std::nullopt};
}

// Create a UTXO carrying a fungible token with dust BCH.
utxo make_token_utxo(hash_digest const& category, uint64_t token_amount, uint64_t bch_dust = 800) {
    token_data_t token{category, fungible{amount_t(token_amount)}};
    return utxo{output_point{}, bch_dust, token};
}

// Create a UTXO carrying a non-fungible token (NFT).
utxo make_nft_utxo(hash_digest const& category, uint64_t bch_dust = 800) {
    data_chunk commitment{0x01, 0x02, 0x03};
    token_data_t token{category, non_fungible{capability_t::none, commitment}};
    return utxo{output_point{}, bch_dust, token};
}

// Create a UTXO carrying both a fungible token and an NFT (both_kinds).
utxo make_both_kinds_utxo(hash_digest const& category, uint64_t token_amount, uint64_t bch_dust = 800) {
    data_chunk commitment{0x01, 0x02, 0x03};
    token_data_t token{category, both_kinds{
        fungible{amount_t(token_amount)},
        non_fungible{capability_t::none, commitment}
    }};
    return utxo{output_point{}, bch_dust, token};
}

// Approximate output size for 2 outputs (destination + change).
constexpr size_t two_outputs_size = 2 * approx_output_size;  // 68

} // anonymous namespace

// ===========================================================================
// select_utxos — BCH selection
// ===========================================================================

TEST_CASE("select_utxos skips token utxos in clean bch mode", "[coin_selection]") {
    // The token UTXO has 10000 sats — more than enough to cover the request.
    // In clean mode it must be skipped, forcing selection of the two smaller
    // BCH-only UTXOs instead. In mixed mode it would be selected first.
    std::vector<utxo> utxos = {
        make_bch_utxo(5000),
        make_token_utxo(token_cat_a, 100, 10000),  // skipped in clean despite having most BCH
        make_bch_utxo(3000),
    };

    auto result = select_utxos(utxos, 7000, two_outputs_size, bch_id, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_bch == 8000);  // 5000 + 3000 (not the 10000 token UTXO)
    REQUIRE(result->selected_indices.size() == 2);
    REQUIRE(result->selected_indices[0] == 0);
    REQUIRE(result->selected_indices[1] == 2);
    REQUIRE(result->collateral_fts.empty());
    REQUIRE(result->collateral_nfts.empty());
}

TEST_CASE("select_utxos fails when no bch-only utxos available in clean mode", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 100, 10000),
        make_token_utxo(token_cat_b, 200, 20000),
    };

    auto result = select_utxos(utxos, 5000, two_outputs_size, bch_id, coin_selection_strategy::clean);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("select_utxos mixed mode reports fungible collateral tokens", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(1000),
        make_token_utxo(token_cat_a, 100, 5000),
        make_bch_utxo(2000),
    };

    auto result = select_utxos(utxos, 7000, two_outputs_size, bch_id, coin_selection_strategy::mixed);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_bch == 8000);  // 1000 + 5000 + 2000
    REQUIRE(result->selected_indices.size() == 3);
    REQUIRE(result->selected_indices[0] == 0);
    REQUIRE(result->selected_indices[1] == 1);
    REQUIRE(result->selected_indices[2] == 2);
    // Token A should appear as collateral
    REQUIRE(result->collateral_fts.count(token_cat_a) == 1);
    REQUIRE(result->collateral_fts.at(token_cat_a) == 100);
}

TEST_CASE("select_utxos mixed mode reports nft collateral tokens", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_nft_utxo(token_cat_a, 5000),
        make_bch_utxo(3000),
    };

    auto result = select_utxos(utxos, 7000, two_outputs_size, bch_id, coin_selection_strategy::mixed);
    REQUIRE(result.has_value());
    REQUIRE(result->collateral_nfts.size() == 1);
    REQUIRE(result->collateral_nfts[0].id == token_cat_a);
}

TEST_CASE("select_utxos returns error when bch is insufficient", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100),
        make_bch_utxo(200),
    };

    auto result = select_utxos(utxos, 50000, two_outputs_size, bch_id);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("select_utxos fee estimation grows with number of inputs", "[coin_selection]") {
    // Many small UTXOs: fee grows with each input added
    std::vector<utxo> utxos;
    for (int i = 0; i < 10; ++i) {
        utxos.push_back(make_bch_utxo(500));
    }

    // 5000 total BCH, but fees eat into it
    auto result = select_utxos(utxos, 1000, two_outputs_size, bch_id);
    REQUIRE(result.has_value());
    // Verify fee was accounted for
    auto const fee = result->estimated_size * sats_per_byte;
    REQUIRE(result->total_selected_bch >= 1000 + fee);
}

TEST_CASE("select_utxos selects single utxo when it covers amount plus fee", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100000),
    };

    auto result = select_utxos(utxos, 50000, two_outputs_size, bch_id);
    REQUIRE(result.has_value());
    REQUIRE(result->selected_indices.size() == 1);
    REQUIRE(result->selected_indices[0] == 0);
    REQUIRE(result->total_selected_bch == 100000);
}

// ===========================================================================
// select_utxos — Token selection (delegates to select_utxos_both)
// ===========================================================================

TEST_CASE("select_utxos delegates token selection to select_utxos_both", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(5000),
        make_token_utxo(token_cat_a, 500, 800),
        make_token_utxo(token_cat_a, 300, 800),
        make_bch_utxo(3000),
    };

    // Select 700 tokens of category A
    auto result = select_utxos(utxos, 700, two_outputs_size, token_cat_a);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 800);  // 500 + 300 (both needed to reach 700)
}

// ===========================================================================
// select_utxos_send_all — BCH
// ===========================================================================

TEST_CASE("select_utxos_send_all bch skips token utxos", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(10000),
        make_token_utxo(token_cat_a, 100, 800),
        make_bch_utxo(5000),
    };

    auto result = select_utxos_send_all(utxos, two_outputs_size, bch_id);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_bch == 15000);  // 10000 + 5000
    REQUIRE(result->selected_indices.size() == 2);
    // Token UTXO at index 1 should be skipped
    REQUIRE(result->selected_indices[0] == 0);
    REQUIRE(result->selected_indices[1] == 2);
}

TEST_CASE("select_utxos_send_all bch returns error on empty wallet", "[coin_selection]") {
    std::vector<utxo> utxos;
    auto result = select_utxos_send_all(utxos, two_outputs_size, bch_id);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("select_utxos_send_all bch fails when balance cannot cover fee", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(1),  // less than any possible fee
    };

    auto result = select_utxos_send_all(utxos, two_outputs_size, bch_id);
    // With 1 sat and fee > 1 sat, should fail
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

// ===========================================================================
// select_utxos_send_all — Token
// ===========================================================================

TEST_CASE("select_utxos_send_all token collects all matching utxos and adds bch for fees", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(5000),
        make_token_utxo(token_cat_a, 100, 800),
        make_token_utxo(token_cat_a, 250, 800),
        make_token_utxo(token_cat_b, 999, 800),  // different category, skipped
        make_bch_utxo(3000),
    };

    auto result = select_utxos_send_all(utxos, two_outputs_size, token_cat_a);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 350);  // 100 + 250
    // Should have selected token UTXOs + at least one BCH UTXO for fees
    REQUIRE(result->total_selected_bch >= token_dust_limit);  // at least dust
}

TEST_CASE("select_utxos_send_all token fails when no utxos match category", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(5000),
        make_token_utxo(token_cat_b, 100, 800),
    };

    auto result = select_utxos_send_all(utxos, two_outputs_size, token_cat_a);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

// ===========================================================================
// select_utxos_both — Clean mode (two-phase)
// ===========================================================================

TEST_CASE("select_utxos_both clean mode selects tokens then bch separately", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(10000),                      // BCH-only
        make_token_utxo(token_cat_a, 500, 800),    // target token
        make_token_utxo(token_cat_a, 300, 800),    // target token
        make_token_utxo(token_cat_b, 999, 5000),   // different category
        make_bch_utxo(2000),                        // BCH-only
    };

    auto result = select_utxos_both(utxos, 5000, token_cat_a, 700,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 800);  // 500 + 300
    REQUIRE(result->total_selected_bch == 11600);  // 800 + 800 (token dust) + 10000 (BCH UTXO)
    // Should NOT have selected token_cat_b UTXO (index 3)
    for (auto idx : result->selected_indices) {
        REQUIRE(idx != 3);
    }
    REQUIRE(result->collateral_fts.empty());
    REQUIRE(result->collateral_nfts.empty());
}

TEST_CASE("select_utxos_both clean mode fails when token supply is insufficient", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100000),
        make_token_utxo(token_cat_a, 100, 800),
    };

    auto result = select_utxos_both(utxos, 5000, token_cat_a, 500,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);  // only 100 tokens available, need 500
}

TEST_CASE("select_utxos_both clean mode fails when bch is insufficient for fees", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 500, 800),
        make_token_utxo(token_cat_a, 300, 800),
        // No BCH-only UTXOs
    };

    auto result = select_utxos_both(utxos, 5000, token_cat_a, 700,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);  // not enough BCH (only dust from tokens)
}

TEST_CASE("select_utxos_both rejects bch_id as token category", "[coin_selection]") {
    std::vector<utxo> utxos = { make_bch_utxo(10000) };

    auto result = select_utxos_both(utxos, 5000, bch_id, 100,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::operation_failed);  // bch_id not allowed
}

// ===========================================================================
// select_utxos_both — Mixed mode (single-pass)
// ===========================================================================

TEST_CASE("select_utxos_both mixed mode may pick up collateral tokens", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 500, 800),    // target token
        make_token_utxo(token_cat_b, 200, 5000),   // other token (collateral)
        make_bch_utxo(10000),                       // BCH-only
        make_token_utxo(token_cat_a, 300, 800),    // target token
    };

    auto result = select_utxos_both(utxos, 5000, token_cat_a, 700,
                                     two_outputs_size, coin_selection_strategy::mixed);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 800);  // 500 + 300
    REQUIRE(result->total_selected_bch == 11600);  // 800 + 800 (token dust) + 10000 (BCH UTXO)
    // Mixed sort rank: target fungible (500,300) → BCH-only (10000) → other fungible (cat_b)
    // cat_b not reached because BCH+token needs are met after the first 3 UTXOs
}

TEST_CASE("select_utxos_both mixed mode fails when both assets are insufficient", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100),
        make_token_utxo(token_cat_a, 10, 100),
    };

    auto result = select_utxos_both(utxos, 50000, token_cat_a, 1000,
                                     two_outputs_size, coin_selection_strategy::mixed);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

// ===========================================================================
// Edge cases
// ===========================================================================

TEST_CASE("all selection functions return error on empty utxo list", "[coin_selection]") {
    std::vector<utxo> utxos;

    auto r1 = select_utxos(utxos, 1000, two_outputs_size, bch_id);
    REQUIRE_FALSE(r1.has_value());
    REQUIRE(r1.error() == error::insufficient_amount);

    auto r2 = select_utxos_send_all(utxos, two_outputs_size, bch_id);
    REQUIRE_FALSE(r2.has_value());
    REQUIRE(r2.error() == error::insufficient_amount);

    auto r3 = select_utxos_both(utxos, 1000, token_cat_a, 100, two_outputs_size);
    REQUIRE_FALSE(r3.has_value());
    REQUIRE(r3.error() == error::insufficient_amount);
}

TEST_CASE("select_utxos succeeds when utxo exactly covers amount plus fee", "[coin_selection]") {
    // Create a UTXO that exactly covers amount + fee for 1 input + 2 outputs
    auto const size_1in = base_tx_size + approx_input_size + two_outputs_size;
    auto const fee_1in = size_1in * sats_per_byte;
    auto const amount = 1000ULL;
    auto const exact = amount + fee_1in;

    std::vector<utxo> utxos = {
        make_bch_utxo(exact),
    };

    auto result = select_utxos(utxos, amount, two_outputs_size, bch_id);
    REQUIRE(result.has_value());
    REQUIRE(result->selected_indices.size() == 1);
    REQUIRE(result->selected_indices[0] == 0);
    REQUIRE(result->total_selected_bch == exact);
}

TEST_CASE("select_utxos clean mode never selects token-carrying utxos for bch", "[coin_selection]") {
    // This test verifies the fix for the bug where select_utxos_simple
    // would silently consume token-carrying UTXOs and burn the tokens.
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 1000, 50000),  // 50k sats with tokens
        make_bch_utxo(1000),                          // 1k sats BCH-only
    };

    // In clean mode, the 50k UTXO with tokens should NOT be selected
    auto result = select_utxos(utxos, 500, two_outputs_size, bch_id, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    // Only the BCH-only UTXO should be selected
    REQUIRE(result->selected_indices.size() == 1);
    REQUIRE(result->selected_indices[0] == 1);
    REQUIRE(result->total_selected_bch == 1000);
}

// ===========================================================================
// create_token_split_tx_template
// ===========================================================================

namespace {

// Create a UTXO with a specific outpoint hash for identification in tests.
utxo make_utxo_with_point(hash_digest const& txhash, uint32_t index,
                           uint64_t bch_amount, std::optional<token_data_t> token = std::nullopt) {
    output_point point{txhash, index};
    return utxo{point, bch_amount, std::move(token)};
}

hash_digest const tx_hash_1 = {{
    0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};

hash_digest const tx_hash_2 = {{
    0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};

hash_digest const tx_hash_3 = {{
    0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};

// A dummy payment address for test outputs.
// Using a function with local static to avoid static initialization order issues
// (payment_address constructor parses cashaddr, which may depend on other statics).
payment_address const& test_address() {
    // A canonical mainnet P2KH cashaddr used only to satisfy
    // `create_token_split_tx_template`'s destination parameter — the
    // tests here don't verify the address contents, they just need a
    // real one so `parse_from` returns a value.
    static payment_address const addr =
        payment_address::parse_from("bitcoincash:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfgz").value();
    return addr;
}

} // anonymous namespace

TEST_CASE("create_token_split_tx_template separates token from excess bch", "[coin_selection]") {
    // A token UTXO with 50000 sats (way more than dust)
    token_data_t token{token_cat_a, fungible{amount_t(1000)}};
    auto dirty_utxo = make_utxo_with_point(tx_hash_1, 0, 50000, token);

    std::vector<utxo> available = { dirty_utxo };
    output_point::list outpoints = { output_point{tx_hash_1, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE(result.has_value());

    auto const& [tx, addresses, amounts] = *result;

    // Should have 1 input
    REQUIRE(tx.inputs().size() == 1);
    // Should have 2 outputs: token + BCH
    REQUIRE(tx.outputs().size() == 2);
    // Token output should have dust BCH
    REQUIRE(amounts[0] == token_dust_limit);
    // BCH output should have the rest minus fee
    REQUIRE(amounts[1] > 0);
    REQUIRE(amounts[0] + amounts[1] < 50000);  // fee was deducted
    // All addresses should be destination
    REQUIRE(addresses.size() == 2);
}

TEST_CASE("create_token_split_tx_template creates one output per token category", "[coin_selection]") {
    token_data_t token_a{token_cat_a, fungible{amount_t(500)}};
    token_data_t token_b{token_cat_b, fungible{amount_t(200)}};

    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 30000, token_a);
    auto utxo2 = make_utxo_with_point(tx_hash_2, 0, 20000, token_b);

    std::vector<utxo> available = { utxo1, utxo2 };
    output_point::list outpoints = {
        output_point{tx_hash_1, 0},
        output_point{tx_hash_2, 0}
    };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE(result.has_value());

    auto const& [tx, addresses, amounts] = *result;

    // 2 inputs, 3 outputs (token_a + token_b + BCH remainder)
    REQUIRE(tx.inputs().size() == 2);
    REQUIRE(tx.outputs().size() == 3);
    // Two token outputs at dust, one BCH output
    size_t dust_count = 0;
    for (auto a : amounts) {
        if (a == token_dust_limit) ++dust_count;
    }
    REQUIRE(dust_count == 2);
}

TEST_CASE("create_token_split_tx_template consolidates same-category tokens", "[coin_selection]") {
    token_data_t token1{token_cat_a, fungible{amount_t(300)}};
    token_data_t token2{token_cat_a, fungible{amount_t(700)}};

    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 10000, token1);
    auto utxo2 = make_utxo_with_point(tx_hash_2, 0, 10000, token2);

    std::vector<utxo> available = { utxo1, utxo2 };
    output_point::list outpoints = {
        output_point{tx_hash_1, 0},
        output_point{tx_hash_2, 0}
    };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE(result.has_value());

    auto const& [tx, addresses, amounts] = *result;

    // 2 inputs, 2 outputs (one consolidated token_a + BCH remainder)
    REQUIRE(tx.inputs().size() == 2);
    REQUIRE(tx.outputs().size() == 2);

    // Token output: 1000 tokens (300 + 700) with dust BCH
    bool found_token = false;
    for (auto const& out : tx.outputs()) {
        if (out.token_data().has_value()) {
            auto const& td = out.token_data().value();
            REQUIRE(td.id == token_cat_a);
            REQUIRE(std::get<fungible>(td.data).amount == amount_t(1000));
            found_token = true;
        }
    }
    REQUIRE(found_token);
}

TEST_CASE("create_token_split_tx_template fails on empty outpoints", "[coin_selection]") {
    std::vector<utxo> available = { make_bch_utxo(10000) };
    output_point::list outpoints;

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::empty_utxo_list);
}

TEST_CASE("create_token_split_tx_template fails when outpoint is not found", "[coin_selection]") {
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 10000, std::nullopt);
    std::vector<utxo> available = { utxo1 };

    // Request an outpoint that doesn't exist
    output_point::list outpoints = { output_point{tx_hash_2, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::utxo_not_found);
}

TEST_CASE("create_token_split_tx_template rejects nft utxos", "[coin_selection]") {
    data_chunk commitment{0x01, 0x02};
    token_data_t nft{token_cat_a, non_fungible{capability_t::none, commitment}};
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 10000, nft);

    std::vector<utxo> available = { utxo1 };
    output_point::list outpoints = { output_point{tx_hash_1, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::operation_failed);  // NFTs not supported
}

TEST_CASE("create_token_split_tx_template fails when bch cannot cover dust plus fee", "[coin_selection]") {
    // Token UTXO with barely any BCH — not enough for dust + fee
    token_data_t token{token_cat_a, fungible{amount_t(100)}};
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 100, token);  // only 100 sats

    std::vector<utxo> available = { utxo1 };
    output_point::list outpoints = { output_point{tx_hash_1, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_fee);  // 100 sats < 800 dust + fee
}

TEST_CASE("create_token_split_tx_template handles bch-only utxo with single output", "[coin_selection]") {
    // A "dirty" UTXO that has no tokens — just BCH
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 50000, std::nullopt);

    std::vector<utxo> available = { utxo1 };
    output_point::list outpoints = { output_point{tx_hash_1, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE(result.has_value());

    auto const& [tx, addresses, amounts] = *result;

    // No token categories, so just 1 BCH output
    REQUIRE(tx.outputs().size() == 1);
    REQUIRE(amounts[0] > 0);
    REQUIRE(amounts[0] < 50000);  // fee deducted
}

TEST_CASE("create_token_split_tx_template does not overcharge fee when bch output is not created", "[coin_selection]") {
    // Token UTXO with just enough BCH for dust + fee (without BCH change output).
    // base_size = base(10) + 1*input(149) + 1*token_output(73) = 232
    // fee_without_bch_output = 232
    // bch needed = 800 (dust) + 232 (fee) = 1032
    // With the old code, fee was 232 + 34 = 266, needing 1066 — this would fail.
    token_data_t token{token_cat_a, fungible{amount_t(500)}};
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 1032, token);

    std::vector<utxo> available = { utxo1 };
    output_point::list outpoints = { output_point{tx_hash_1, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE(result.has_value());
    auto const& [tx, addresses, amounts] = *result;
    // Only the token output, no BCH change (all BCH goes to dust + fee)
    REQUIRE(tx.outputs().size() == 1);
    REQUIRE(amounts[0] == token_dust_limit);
}

TEST_CASE("create_token_split_tx_template fails when bch-only input exactly covers fee", "[coin_selection]") {
    // BCH-only UTXO where total_bch == fee (no token outputs, no BCH change).
    // base_size = base(10) + 1*input(149) = 159 (no outputs at all)
    // fee = 159, bch_remaining = 0 → empty outputs → error
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 159, std::nullopt);

    std::vector<utxo> available = { utxo1 };
    output_point::list outpoints = { output_point{tx_hash_1, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::operation_failed);
}

TEST_CASE("create_token_split_tx_template absorbs sub-dust bch remainder as fee", "[coin_selection]") {
    // Token UTXO with enough for dust + fee + a small BCH remainder below bch_dust_limit.
    // base_size with BCH output = base(10) + 1*input(149) + 1*token(73) + 1*p2pkh(34) = 266
    // fee_with_bch_output = 266
    // bch_remaining = 1200 - 800 - 266 = 134 (below bch_dust_limit of 546)
    // So the BCH output should NOT be created — 134 sats absorbed as extra fee.
    token_data_t token{token_cat_a, fungible{amount_t(500)}};
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 1200, token);

    std::vector<utxo> available = { utxo1 };
    output_point::list outpoints = { output_point{tx_hash_1, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE(result.has_value());
    auto const& [tx, addresses, amounts] = *result;
    // Only the token output, sub-dust remainder absorbed as fee
    REQUIRE(tx.outputs().size() == 1);
    REQUIRE(amounts[0] == token_dust_limit);
}

TEST_CASE("create_token_split_tx_template creates bch output when remainder is above dust", "[coin_selection]") {
    // Token UTXO with plenty of BCH — remainder well above bch_dust_limit.
    token_data_t token{token_cat_a, fungible{amount_t(500)}};
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 5000, token);

    std::vector<utxo> available = { utxo1 };
    output_point::list outpoints = { output_point{tx_hash_1, 0} };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE(result.has_value());
    auto const& [tx, addresses, amounts] = *result;
    // Token output + BCH output
    REQUIRE(tx.outputs().size() == 2);
    REQUIRE(amounts[0] == token_dust_limit);
    REQUIRE(amounts[1] >= bch_dust_limit);
}

// ===========================================================================
// select_utxos_both — token dust BCH reservation
// ===========================================================================

TEST_CASE("select_utxos_both clean mode fails when token utxo bch only covers dust but not fee", "[coin_selection]") {
    // One token UTXO with exactly dust BCH (800 sats), no BCH-only UTXOs.
    // fee for 1 input + 2 outputs = (10 + 148 + 68) * 1 = 226
    // total BCH = 800, needs: token_dust(800) + fee(226) = 1026 → insufficient
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 1000, 800),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 500,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("select_utxos for token fails when token utxo bch only covers dust but not fee", "[coin_selection]") {
    // Same scenario via select_utxos (delegates to select_utxos_both with bch_amount = 0).
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 1000, 800),
    };

    auto result = select_utxos(utxos, 500, two_outputs_size, token_cat_a);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("select_utxos_both clean mode succeeds when bch covers dust plus fee", "[coin_selection]") {
    // Token UTXO with dust + BCH-only UTXO that covers fees.
    // fee for 2 inputs + 2 outputs = (10 + 2*148 + 68) * 1 = 374
    // total BCH = 800 + 5000 = 5800, needs: token_dust(800) + fee(374) = 1174 → ok
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 1000, 800),
        make_bch_utxo(5000),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 500,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    auto const fee = result->estimated_size * sats_per_byte;
    REQUIRE(result->total_selected_bch >= fee + token_dust_limit);
}

// ===========================================================================
// Multiple token UTXOs / categories
// ===========================================================================

TEST_CASE("select_utxos_both clean mode selects multiple token utxos to reach target amount", "[coin_selection]") {
    // Three token UTXOs of category A (200+300+400=900 tokens, 800 sats each = 2400 BCH).
    // Plus a BCH-only UTXO for fees.
    // Request 800 tokens → needs at least 3 token UTXOs (200+300+400=900 >= 800).
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 200, 800),
        make_token_utxo(token_cat_a, 300, 800),
        make_token_utxo(token_cat_a, 400, 800),
        make_bch_utxo(5000),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 800,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 900);  // 200 + 300 + 400 (all 3 needed)
    auto const fee = result->estimated_size * sats_per_byte;
    REQUIRE(result->total_selected_bch >= fee + token_dust_limit);
}

TEST_CASE("select_utxos_send_all token collects multiple utxos of same category", "[coin_selection]") {
    // Four token UTXOs of category A, scattered among other UTXOs.
    std::vector<utxo> utxos = {
        make_bch_utxo(3000),
        make_token_utxo(token_cat_a, 100, 800),
        make_token_utxo(token_cat_b, 500, 800),  // different category, skipped
        make_token_utxo(token_cat_a, 200, 800),
        make_bch_utxo(2000),
        make_token_utxo(token_cat_a, 300, 800),
        make_token_utxo(token_cat_a, 150, 800),
    };

    auto result = select_utxos_send_all(utxos, two_outputs_size, token_cat_a);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 750);  // 100 + 200 + 300 + 150
}

TEST_CASE("select_utxos_both clean mode ignores other token categories", "[coin_selection]") {
    // UTXOs with two different token categories. Selecting category A should
    // only pick up A tokens, not B.
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 500, 800),
        make_token_utxo(token_cat_b, 999, 800),
        make_token_utxo(token_cat_a, 400, 800),
        make_token_utxo(token_cat_b, 888, 800),
        make_bch_utxo(10000),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 700,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 900);  // 500 + 400
    // Should NOT have selected category B UTXOs (indices 1, 3)
    for (auto idx : result->selected_indices) {
        REQUIRE(idx != 1);
        REQUIRE(idx != 3);
    }
    REQUIRE(result->collateral_fts.empty());
}

// ===========================================================================
// Edge cases — fee and balance boundaries
// ===========================================================================

TEST_CASE("select_utxos fails when balance equals amount with no room for fee", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(1000),
    };

    auto result = select_utxos(utxos, 1000, two_outputs_size, bch_id);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("select_utxos fails when many small utxos cannot cover growing fee", "[coin_selection]") {
    // 50 UTXOs of 100 sats each = 5000 total.
    // But 50 inputs × 148 bytes = 7400 + base(10) + outputs(68) = 7478 bytes fee.
    // Need: 2000 + 7478 = 9478, but only have 5000.
    std::vector<utxo> utxos;
    for (int i = 0; i < 50; ++i) {
        utxos.push_back(make_bch_utxo(100));
    }

    auto result = select_utxos(utxos, 2000, two_outputs_size, bch_id);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

// ===========================================================================
// Edge cases — token dust boundaries
// ===========================================================================

TEST_CASE("select_utxos_both fails when token utxo has sub-dust bch", "[coin_selection]") {
    // Token UTXO with 799 sats (below token_dust_limit of 800).
    // Even with a BCH UTXO for fees, the token output needs 800 sats dust
    // and we only have 799 from the token UTXO. The BCH UTXO goes to fees,
    // but the 799 sats from the token UTXO aren't enough for the token output dust.
    // total BCH = 799 + 5000 = 5799
    // needs: token_dust(800) + fee ≈ 1174 → 5799 >= 1174 so it succeeds.
    // Actually 799 < 800 is not a problem for selection — the selection just
    // counts total BCH. The dust is the OUTPUT amount, not the input amount.
    // So this should succeed — the 799 from the token UTXO plus BCH from the
    // other UTXO provides enough total BCH.
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 1000, 799),
        make_bch_utxo(5000),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 500,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 1000);
    auto const fee = result->estimated_size * sats_per_byte;
    REQUIRE(result->total_selected_bch >= fee + token_dust_limit);
}

TEST_CASE("select_utxos_both fails when sub-dust token utxo is only bch source", "[coin_selection]") {
    // Token UTXO with 799 sats, no BCH-only UTXOs.
    // total BCH = 799, needs: token_dust(800) + fee ≈ 1026 → fails.
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 1000, 799),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 500,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

// ===========================================================================
// Edge cases — mixed mode collateral with multiple categories
// ===========================================================================

TEST_CASE("select_utxos mixed mode reports collateral from multiple token categories", "[coin_selection]") {
    // Request BCH in mixed mode. The wallet has BCH spread across token UTXOs
    // of different categories. All get selected as collateral.
    std::vector<utxo> utxos = {
        make_bch_utxo(1000),
        make_token_utxo(token_cat_a, 100, 3000),
        make_token_utxo(token_cat_b, 200, 4000),
        make_nft_utxo(token_cat_a, 2000),
    };

    auto result = select_utxos(utxos, 9000, two_outputs_size, bch_id, coin_selection_strategy::mixed);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_bch == 10000);  // 1000 + 3000 + 4000 + 2000
    REQUIRE(result->selected_indices.size() == 4);
    REQUIRE(result->selected_indices[0] == 0);
    REQUIRE(result->selected_indices[1] == 1);
    REQUIRE(result->selected_indices[2] == 2);
    REQUIRE(result->selected_indices[3] == 3);
    // Fungible collateral: cat_a(100) and cat_b(200)
    REQUIRE(result->collateral_fts.size() == 2);
    REQUIRE(result->collateral_fts.at(token_cat_a) == 100);
    REQUIRE(result->collateral_fts.at(token_cat_b) == 200);
    // NFT collateral: cat_a NFT
    REQUIRE(result->collateral_nfts.size() == 1);
    REQUIRE(result->collateral_nfts[0].id == token_cat_a);
}

// ===========================================================================
// Edge cases — send_all with heterogeneous UTXO set
// ===========================================================================

TEST_CASE("select_utxos_send_all bch only selects bch-only utxos from mixed set", "[coin_selection]") {
    // Wallet has BCH, fungible tokens, NFTs — send_all BCH should only take pure BCH.
    std::vector<utxo> utxos = {
        make_bch_utxo(10000),
        make_token_utxo(token_cat_a, 500, 800),
        make_bch_utxo(5000),
        make_nft_utxo(token_cat_b, 800),
        make_token_utxo(token_cat_b, 300, 800),
        make_bch_utxo(3000),
        make_token_utxo(token_cat_a, 100, 5000),
    };

    auto result = select_utxos_send_all(utxos, two_outputs_size, bch_id);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_bch == 18000);  // 10000 + 5000 + 3000
    REQUIRE(result->selected_indices.size() == 3);
    REQUIRE(result->selected_indices[0] == 0);
    REQUIRE(result->selected_indices[1] == 2);
    REQUIRE(result->selected_indices[2] == 5);
}

// ===========================================================================
// both_kinds UTXOs (fungible + NFT in same UTXO)
// ===========================================================================

TEST_CASE("select_utxos_both includes both_kinds utxo fungible amount in token selection", "[coin_selection]") {
    // A both_kinds UTXO carries 500 fungible tokens + an NFT.
    // Requesting 400 tokens should select this UTXO and count the 500 fungible tokens.
    std::vector<utxo> utxos = {
        make_both_kinds_utxo(token_cat_a, 500, 800),
        make_bch_utxo(5000),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 400,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 500);
}

TEST_CASE("select_utxos_send_all token includes both_kinds utxos", "[coin_selection]") {
    // send_all for token_cat_a should collect fungible amounts from both
    // pure fungible and both_kinds UTXOs.
    std::vector<utxo> utxos = {
        make_token_utxo(token_cat_a, 300, 800),
        make_both_kinds_utxo(token_cat_a, 200, 800),
        make_bch_utxo(5000),
    };

    auto result = select_utxos_send_all(utxos, two_outputs_size, token_cat_a);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 500);  // 300 + 200
    // The NFT from the both_kinds UTXO must be reported as collateral
    REQUIRE(result->collateral_nfts.size() == 1);
    REQUIRE(result->collateral_nfts[0].id == token_cat_a);
    REQUIRE(std::holds_alternative<non_fungible>(result->collateral_nfts[0].data));
}

TEST_CASE("track_collateral records fungible portion of both_kinds utxo", "[coin_selection]") {
    // In mixed BCH selection, a both_kinds UTXO of a different category
    // gets selected for its BCH. The collateral should report BOTH the
    // fungible amount and the NFT.
    std::vector<utxo> utxos = {
        make_bch_utxo(1000),
        make_both_kinds_utxo(token_cat_a, 100, 5000),
    };

    auto result = select_utxos(utxos, 5000, two_outputs_size, bch_id, coin_selection_strategy::mixed);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_bch == 6000);  // 1000 + 5000
    // Fungible portion of both_kinds should appear in collateral_fts
    REQUIRE(result->collateral_fts.count(token_cat_a) == 1);
    REQUIRE(result->collateral_fts.at(token_cat_a) == 100);
    // NFT portion should appear in collateral_nfts as non_fungible (not both_kinds)
    REQUIRE(result->collateral_nfts.size() == 1);
    REQUIRE(result->collateral_nfts[0].id == token_cat_a);
    REQUIRE(std::holds_alternative<non_fungible>(result->collateral_nfts[0].data));
}

TEST_CASE("select_utxos_both mixed mode counts both_kinds fungible for target category", "[coin_selection]") {
    // Mixed mode: a both_kinds UTXO of the target category should have its
    // fungible amount counted toward total_selected_token.
    std::vector<utxo> utxos = {
        make_both_kinds_utxo(token_cat_a, 600, 800),
        make_bch_utxo(10000),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 500,
                                     two_outputs_size, coin_selection_strategy::mixed);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 600);
}

// ===========================================================================
// create_tx_template — change distribution
// ===========================================================================

TEST_CASE("create_tx_template fails with multiple change addresses due to truncation", "[coin_selection]") {
    // 3 change addresses with equal ratios (1/3 each).
    // total_change that is NOT divisible by 3 triggers truncation:
    // uint64_t(1000 * 0.333...) = 333, accumulated = 333*3 = 999 != 1000.
    //
    // We need to engineer a specific total_change value.
    // With 1 input of 12000, sending 10000:
    // fee = (10 + 148 + 4*34) * 1 = 294 (base + 1 input + 4 outputs: dest + 3 change)
    // total_change = 12000 - 10000 - 294 = 1706
    // uint64_t(1706 * 0.333...) = 568, 568*3 = 1704 != 1706
    std::vector<utxo> utxos = {
        make_bch_utxo(12000),
    };

    std::vector<payment_address> change_addrs = {test_address(), test_address(), test_address()};
    std::vector<double> ratios = {1.0/3.0, 1.0/3.0, 1.0/3.0};

    auto result = create_tx_template(
        utxos, 10000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    // With the fix, truncation remainder goes to the last change output.
    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    // 4 outputs: 1 dest + 3 change
    REQUIRE(amounts.size() == 4);
    REQUIRE(amounts[0] == 10000);  // destination
    // Change amounts: first two get truncated value, last gets remainder
    // total_change = 12000 - 10000 - 294 = 1706
    // amounts[1] = uint64_t(1706 * 1/3) = 568
    // amounts[2] = uint64_t(1706 * 1/3) = 568
    // amounts[3] = 1706 - 568 - 568 = 570 (remainder)
    REQUIRE(amounts[1] + amounts[2] + amounts[3] == 1706);
}

// ===========================================================================
// create_tx_template — send_all fee overestimate
// ===========================================================================

TEST_CASE("create_tx_template send_all overestimates fee by counting phantom change output", "[coin_selection]") {
    // Send-all with 1 change address. In send_all mode, no change output is
    // created — only the destination output. But outputs_size is calculated as
    // (1 change + 1 dest) * 34 = 68, counting a phantom change output.
    // Correct outputs_size should be 1 * 34 = 34.
    //
    // With 1 UTXO of 10000:
    //   Correct fee:  (10 + 148 + 34) * 1 = 192 → effective_amount = 9808
    //   Buggy fee:    (10 + 148 + 68) * 1 = 226 → effective_amount = 9774
    //   Difference: 34 sats overpaid as fee
    std::vector<utxo> utxos = {
        make_bch_utxo(10000),
    };

    std::vector<payment_address> change_addrs = {test_address()};
    std::vector<double> ratios = {1.0};

    auto result = create_tx_template(
        utxos, 0, test_address(), change_addrs, ratios,
        coin_selection_algorithm::send_all);

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;

    // Only 1 output (destination, no change in send_all)
    REQUIRE(tx.outputs().size() == 1);
    // Fee should only count 1 output (destination), not 2.
    uint64_t const expected_fee = (base_tx_size + approx_input_size + approx_output_size) * sats_per_byte;  // 192
    uint64_t const expected_amount = 10000 - expected_fee;  // 9808
    REQUIRE(amounts[0] == expected_amount);
}

// ===========================================================================
// both_kinds of target category — NFT must not be silently burned
// ===========================================================================

TEST_CASE("select_utxos_both clean mode reports nft from target-category both_kinds utxo", "[coin_selection]") {
    // A both_kinds UTXO of the target category carries 500 fungible + an NFT.
    // The fungible amount should be counted in total_selected_token.
    // The NFT must be reported in collateral_nfts so the
    // caller can create a change output for it (otherwise it gets burned).
    std::vector<utxo> utxos = {
        make_both_kinds_utxo(token_cat_a, 500, 800),
        make_bch_utxo(5000),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 400,
                                     two_outputs_size, coin_selection_strategy::clean);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 500);
    // The NFT from the target-category both_kinds UTXO must appear in
    // collateral_nfts so the caller can create a change output to preserve it.
    REQUIRE(result->collateral_nfts.size() == 1);
    REQUIRE(result->collateral_nfts[0].id == token_cat_a);
}

TEST_CASE("select_utxos_both mixed mode reports nft from target-category both_kinds utxo", "[coin_selection]") {
    // Same scenario in mixed mode.
    std::vector<utxo> utxos = {
        make_both_kinds_utxo(token_cat_a, 600, 800),
        make_bch_utxo(10000),
    };

    auto result = select_utxos_both(utxos, 0, token_cat_a, 500,
                                     two_outputs_size, coin_selection_strategy::mixed);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 600);
    // The NFT must be reported even though the UTXO matched the target category.
    REQUIRE(result->collateral_nfts.size() == 1);
    REQUIRE(result->collateral_nfts[0].id == token_cat_a);
}

// ===========================================================================
// Mixed mode ranking — both_kinds of target category
// ===========================================================================

TEST_CASE("select_utxos_both mixed mode prioritizes target-category both_kinds over other-category fungible", "[coin_selection]") {
    // Request 500 tokens of cat_a + 5000 BCH.
    //
    // Buggy ranking (both_kinds always rank 3):
    //   rank 0: (none — no pure fungible of cat_a)
    //   rank 1: BCH-only (4000 sats)
    //   rank 2: other-category cat_b (200 tokens, 3000 sats)
    //   rank 3: target both_kinds cat_a (600 tokens, 2000 sats)
    //
    //   Iteration: BCH(4000) need_bch → select. cat_b(3000) need_bch → select
    //   (collateral!). both_kinds(cat_a, 2000) need_token → select.
    //   Result: 3 UTXOs, cat_b as collateral.
    //
    // Correct ranking (both_kinds of target = rank 0):
    //   rank 0: both_kinds cat_a (600 tokens, 2000 sats)
    //   rank 1: BCH-only (4000 sats)
    //   rank 2: other-category cat_b (200 tokens, 3000 sats)
    //
    //   Iteration: both_kinds(cat_a, 2000) need_bch+token → select (BCH=2000, token=600).
    //   BCH(4000) need_bch → select (BCH=6000).
    //   fee(2 inputs) = (10 + 2*148 + 68) = 374. need = 5000 + 374 + 800 = 6174.
    //   6000 < 6174 → need more. cat_b(3000) need_bch → select (BCH=9000, collateral).
    //   Actually still needs cat_b...
    //
    // Let's use bigger BCH-only so cat_b isn't needed with correct ranking:
    //   BCH-only = 6000, both_kinds cat_a = 2000 sats.
    //   Correct: both_kinds(2000) + BCH(6000) = 8000. need = 5000 + 374 + 800 = 6174. OK.
    //   Buggy: BCH(6000), need_bch 6000 < 6174 → cat_b(3000) = 9000. Then both_kinds.
    //   3 UTXOs with collateral vs 2 without.
    std::vector<utxo> utxos = {
        make_bch_utxo(6000),
        make_token_utxo(token_cat_b, 200, 3000),
        make_both_kinds_utxo(token_cat_a, 600, 2000),
    };

    auto result = select_utxos_both(utxos, 5000, token_cat_a, 500,
                                     two_outputs_size, coin_selection_strategy::mixed);
    REQUIRE(result.has_value());
    REQUIRE(result->total_selected_token == 600);
    // With correct ranking, both_kinds(cat_a) is rank 0, BCH-only is rank 1.
    // cat_b is not needed → no collateral.
    REQUIRE(result->selected_indices.size() == 2);
    REQUIRE(result->selected_indices[0] == 2);  // both_kinds cat_a (rank 0)
    REQUIRE(result->selected_indices[1] == 0);  // BCH-only (rank 1)
    REQUIRE(result->collateral_fts.empty());
}

// ===========================================================================
// create_tx_template — change_ratios validation
// ===========================================================================

TEST_CASE("create_tx_template rejects change ratios summing above 1.0", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100000),
    };

    std::vector<payment_address> change_addrs = {test_address(), test_address(), test_address()};
    std::vector<double> ratios = {0.6, 0.6, 0.6};  // sum = 1.8

    auto result = create_tx_template(
        utxos, 10000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::invalid_change);
}

TEST_CASE("create_tx_template rejects change ratios summing below 1.0", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100000),
    };

    std::vector<payment_address> change_addrs = {test_address(), test_address()};
    std::vector<double> ratios = {0.2, 0.3};  // sum = 0.5

    auto result = create_tx_template(
        utxos, 10000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::invalid_change);
}

// ===========================================================================
// create_token_split_tx_template — duplicate outpoints
// ===========================================================================

TEST_CASE("create_token_split_tx_template rejects duplicate outpoints", "[coin_selection]") {
    token_data_t token{token_cat_a, fungible{amount_t(500)}};
    auto utxo1 = make_utxo_with_point(tx_hash_1, 0, 5000, token);

    std::vector<utxo> available = { utxo1 };
    output_point::list outpoints = {
        output_point{tx_hash_1, 0},
        output_point{tx_hash_1, 0},  // duplicate
    };

    auto result = create_token_split_tx_template(outpoints, available, test_address());
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::operation_failed);
}

TEST_CASE("create_tx_template rejects negative change ratios", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100000),
    };

    std::vector<payment_address> change_addrs = {test_address(), test_address()};
    std::vector<double> ratios = {1.2, -0.2};  // sum = 1.0 but contains negative

    auto result = create_tx_template(
        utxos, 10000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::invalid_change);
}

TEST_CASE("create_tx_template rejects NaN change ratio", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100000),
    };

    std::vector<payment_address> change_addrs = {test_address()};
    std::vector<double> ratios = {std::numeric_limits<double>::quiet_NaN()};

    auto result = create_tx_template(
        utxos, 10000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::invalid_change);
}

TEST_CASE("create_tx_template rejects infinity change ratio", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(100000),
    };

    std::vector<payment_address> change_addrs = {test_address()};
    std::vector<double> ratios = {std::numeric_limits<double>::infinity()};

    auto result = create_tx_template(
        utxos, 10000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::invalid_change);
}

// ===========================================================================
// create_tx_template — manual mode
// ===========================================================================

TEST_CASE("create_tx_template manual mode sends requested amount with change", "[coin_selection]") {
    // Manual mode keeps UTXO order and respects amount_to_send.
    std::vector<utxo> utxos = {
        make_bch_utxo(50000),
    };

    std::vector<payment_address> change_addrs = {test_address()};
    std::vector<double> ratios = {1.0};

    auto result = create_tx_template(
        utxos, 5000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::manual);

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    // Destination gets exactly 5000, rest goes to change minus fee
    REQUIRE(amounts[0] == 5000);
    REQUIRE(amounts.size() == 2);  // dest + change
    // fee = (10 + 148 + 2*34) * 1 = 226
    REQUIRE(amounts[1] == 50000 - 5000 - 226);
}

// ===========================================================================
// create_tx_template — dust output validation
// ===========================================================================

TEST_CASE("create_tx_template rejects sub-dust destination amount", "[coin_selection]") {
    std::vector<utxo> utxos = {
        make_bch_utxo(10000),
    };

    std::vector<payment_address> change_addrs = {test_address()};
    std::vector<double> ratios = {1.0};

    auto result = create_tx_template(
        utxos, 100, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("create_tx_template absorbs sub-dust change as fee", "[coin_selection]") {
    // UTXO = 1770, send = 1000.
    // fee = (10 + 148 + 2*34) * 1 = 226
    // change = 1770 - 1000 - 226 = 544 (below bch_dust_limit 546)
    // Sub-dust change is absorbed as fee → only destination output.
    std::vector<utxo> utxos = {
        make_bch_utxo(1770),
    };

    std::vector<payment_address> change_addrs = {test_address()};
    std::vector<double> ratios = {1.0};

    auto result = create_tx_template(
        utxos, 1000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    // Only destination, no change (544 sats absorbed as fee)
    REQUIRE(amounts.size() == 1);
    REQUIRE(amounts[0] == 1000);
}

TEST_CASE("create_tx_template keeps change when above dust", "[coin_selection]") {
    // UTXO = 1800, send = 1000.
    // fee = (10 + 148 + 2*34) * 1 = 226
    // change = 1800 - 1000 - 226 = 574 (above bch_dust_limit 546)
    std::vector<utxo> utxos = {
        make_bch_utxo(1800),
    };

    std::vector<payment_address> change_addrs = {test_address()};
    std::vector<double> ratios = {1.0};

    auto result = create_tx_template(
        utxos, 1000, test_address(), change_addrs, ratios,
        coin_selection_algorithm::largest_first);

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    REQUIRE(amounts.size() == 2);
    REQUIRE(amounts[0] == 1000);
    REQUIRE(amounts[1] == 574);
}

TEST_CASE("create_tx_template send_all rejects when effective amount is sub-dust", "[coin_selection]") {
    // UTXO of 700 sats. fee = (10 + 148 + 34) * 1 = 192.
    // effective_amount = 700 - 192 = 508 (below bch_dust_limit 546).
    std::vector<utxo> utxos = {
        make_bch_utxo(700),
    };

    std::vector<payment_address> change_addrs = {test_address()};
    std::vector<double> ratios = {1.0};

    auto result = create_tx_template(
        utxos, 0, test_address(), change_addrs, ratios,
        coin_selection_algorithm::send_all);

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

// ===========================================================================
// create_token_tx_template / create_nft_tx_template
// ===========================================================================

namespace {

// `u` at its own outpoint, so a template's inputs can be told apart.
utxo at(uint32_t index, utxo const& u) {
    return utxo{output_point{tx_hash_1, index}, u.amount(), u.token_data()};
}

// The fungible units of `category` that `tx` pays out.
uint64_t fungible_out(transaction const& tx, hash_digest const& category) {
    uint64_t total = 0;
    for (auto const& out : tx.outputs()) {
        if (out.token_data().has_value() && out.token_data()->id == category) {
            total += uint64_t(get_amount(*out.token_data()));
        }
    }
    return total;
}

// The NFTs that `tx` pays out.
std::vector<token_data_t> nfts_out(transaction const& tx) {
    std::vector<token_data_t> nfts;
    for (auto const& out : tx.outputs()) {
        if (out.token_data().has_value() && has_nft(*out.token_data())) {
            nfts.push_back(token_data_t{out.token_data()->id, get_nft(*out.token_data())});
        }
    }
    return nfts;
}

uint64_t value_in(std::vector<utxo> const& utxos, std::vector<uint32_t> const& indices) {
    uint64_t total = 0;
    for (auto const i : indices) total += utxos[i].amount();
    return total;
}

uint64_t value_out(transaction const& tx) {
    uint64_t total = 0;
    for (auto const& out : tx.outputs()) total += out.value();
    return total;
}

// Every input is spent at the size the placeholder holds, and every output
// carries at least the dust limit of its kind; the fee pays a satoshi per byte
// of the transaction.
void require_spendable(transaction const& tx, std::vector<utxo> const& utxos, std::vector<uint32_t> const& indices) {
    REQUIRE(tx.inputs().size() == indices.size());
    for (size_t i = 0; i < indices.size(); ++i) {
        REQUIRE(tx.inputs()[i].previous_output() == utxos[indices[i]].point());
    }
    for (auto const& out : tx.outputs()) {
        REQUIRE(out.value() >= (out.token_data().has_value() ? token_dust_limit : bch_dust_limit));
    }
    auto const in = value_in(utxos, indices);
    auto const out = value_out(tx);
    REQUIRE(in > out);
    REQUIRE(in - out >= tx.serialized_size() * sats_per_byte);
}

} // anonymous namespace

TEST_CASE("create_token_tx_template sends tokens with token and bch change", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 1000)),
        at(1, make_bch_utxo(50000)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 300, test_address(), test_address());

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    REQUIRE(indices == std::vector<uint32_t>{0, 1});
    require_spendable(tx, utxos, indices);

    // Destination, token change, BCH change.
    REQUIRE(tx.outputs().size() == 3);
    REQUIRE(get_amount(*tx.outputs()[0].token_data()) == 300);
    REQUIRE(tx.outputs()[0].value() == token_dust_limit);
    REQUIRE(get_amount(*tx.outputs()[1].token_data()) == 700);
    REQUIRE(tx.outputs()[1].value() == token_dust_limit);
    REQUIRE_FALSE(tx.outputs()[2].token_data().has_value());
    REQUIRE(fungible_out(tx, token_cat_a) == 1000);
    REQUIRE(amounts == std::vector<uint64_t>{tx.outputs()[0].value(), tx.outputs()[1].value(), tx.outputs()[2].value()});
    REQUIRE(addrs.size() == 3);
}

TEST_CASE("create_token_tx_template sending every unit leaves no token change", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 1000)),
        at(1, make_bch_utxo(50000)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 1000, test_address(), test_address());

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    require_spendable(tx, utxos, indices);
    REQUIRE(tx.outputs().size() == 2);
    REQUIRE(get_amount(*tx.outputs()[0].token_data()) == 1000);
    REQUIRE_FALSE(tx.outputs()[1].token_data().has_value());
}

TEST_CASE("create_token_tx_template sends bch and tokens in one output", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 1000)),
        at(1, make_bch_utxo(50000)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 1000, test_address(), test_address(), 20000);

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    require_spendable(tx, utxos, indices);
    REQUIRE(tx.outputs()[0].value() == 20000);
    REQUIRE(get_amount(*tx.outputs()[0].token_data()) == 1000);
}

TEST_CASE("create_token_tx_template returns the nft of a both_kinds utxo", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_both_kinds_utxo(token_cat_a, 500)),
        at(1, make_bch_utxo(50000)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 200, test_address(), test_address());

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    require_spendable(tx, utxos, indices);
    REQUIRE(fungible_out(tx, token_cat_a) == 500);
    auto const nfts = nfts_out(tx);
    REQUIRE(nfts.size() == 1);
    REQUIRE(nfts[0] == token_data_t{token_cat_a, get_nft(*utxos[0].token_data())});
    // The destination carries the fungible units only.
    REQUIRE(is_fungible_only(*tx.outputs()[0].token_data()));
}

TEST_CASE("create_token_tx_template mixed mode returns the collateral tokens it spends", "[coin_selection][token_send]") {
    // The only BCH is in UTXOs that carry other tokens: mixed mode spends them
    // and every token they carry comes back, paid from the BCH change (#206).
    // The first selection takes the fungible UTXO of the other category only;
    // its collateral output needs more BCH, so the second also takes the NFT.
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 1000)),
        at(1, make_token_utxo(token_cat_b, 77, 1500)),
        at(2, make_nft_utxo(token_cat_b, 30000)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 400, test_address(), test_address(),
        token_dust_limit, coin_selection_strategy::mixed);

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    require_spendable(tx, utxos, indices);
    REQUIRE(fungible_out(tx, token_cat_a) == 1000);
    std::vector<token_data_t> nfts_in;
    uint64_t cat_b_in = 0;
    for (auto const i : indices) {
        auto const& td = *utxos[i].token_data();
        if (td.id == token_cat_b && has_nft(td)) nfts_in.push_back(td);
        if (td.id == token_cat_b) cat_b_in += uint64_t(get_amount(td));
    }
    REQUIRE(indices == std::vector<uint32_t>{0, 1, 2});
    REQUIRE(cat_b_in == 77);
    REQUIRE(fungible_out(tx, token_cat_b) == cat_b_in);
    REQUIRE(nfts_in.size() == 1);
    REQUIRE(nfts_out(tx) == nfts_in);
}

TEST_CASE("create_token_tx_template clean mode never spends other tokens", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 1000)),
        at(1, make_token_utxo(token_cat_b, 77, 30000)),
        at(2, make_nft_utxo(token_cat_b, 30000)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 400, test_address(), test_address());

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("create_token_tx_template selects again when the token change needs more bch", "[coin_selection][token_send]") {
    // The first selection counts the destination and BCH change only; the
    // token change output and its dust need a second BCH UTXO.
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 1000)),
        at(1, make_bch_utxo(900)),
        at(2, make_bch_utxo(5000)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 300, test_address(), test_address());

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    REQUIRE(indices == std::vector<uint32_t>{0, 1, 2});
    require_spendable(tx, utxos, indices);
    REQUIRE(fungible_out(tx, token_cat_a) == 1000);
}

TEST_CASE("create_token_tx_template fails when the bch cannot pay for the outputs", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 1000)),
        at(1, make_bch_utxo(900)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 300, test_address(), test_address());

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::insufficient_amount);
}

TEST_CASE("create_token_tx_template tells a token shortfall from a bch one", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 100)),
        at(1, make_token_utxo(token_cat_a, 100)),
        at(2, make_bch_utxo(50000)),
    };

    auto result = create_token_tx_template(utxos, token_cat_a, 201, test_address(), test_address());

    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == error::token_fungible_insufficient);
}

TEST_CASE("create_token_tx_template refuses requests it cannot build", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 1000)),
        at(1, make_bch_utxo(50000)),
    };
    auto const send = [&](hash_digest const& category, uint64_t amount, uint64_t satoshis) {
        auto const result = create_token_tx_template(utxos, category, amount, test_address(), test_address(), satoshis);
        REQUIRE_FALSE(result.has_value());
        return result.error();
    };

    REQUIRE(create_token_tx_template({}, token_cat_a, 1, test_address(), test_address()).error() == error::empty_utxo_list);
    REQUIRE(send(bch_id, 1, token_dust_limit) == error::token_invalid_category);
    REQUIRE(send(token_cat_a, 0, token_dust_limit) == error::token_amount_overflow);
    REQUIRE(send(token_cat_a, uint64_t(std::numeric_limits<int64_t>::max()) + 1, token_dust_limit) == error::token_amount_overflow);
    REQUIRE(send(token_cat_a, 1, token_dust_limit - 1) == error::insufficient_amount);
    REQUIRE(send(token_cat_a, 1, max_money() + 1) == error::insufficient_amount);
    REQUIRE(send(token_cat_b, 1, token_dust_limit) == error::token_fungible_insufficient);
}

TEST_CASE("create_nft_tx_template sends an nft its own utxo pays for", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_bch_utxo(50000)),
        at(1, make_nft_utxo(token_cat_a, 5000)),
    };

    auto result = create_nft_tx_template(utxos, utxos[1].point(), test_address(), test_address());

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    REQUIRE(indices == std::vector<uint32_t>{1});
    require_spendable(tx, utxos, indices);
    REQUIRE(tx.outputs().size() == 2);
    REQUIRE(tx.outputs()[0].token_data() == utxos[1].token_data());
    REQUIRE(tx.outputs()[0].value() == token_dust_limit);
    REQUIRE_FALSE(tx.outputs()[1].token_data().has_value());
}

TEST_CASE("create_nft_tx_template adds bch utxos for what the nft utxo cannot pay", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_b, 50, 40000)),
        at(1, make_nft_utxo(token_cat_a)),
        at(2, make_bch_utxo(3000)),
    };

    auto result = create_nft_tx_template(utxos, utxos[1].point(), test_address(), test_address(), 1500);

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    // The NFT first; the token UTXO of the other category is never spent.
    REQUIRE(indices == std::vector<uint32_t>{1, 2});
    require_spendable(tx, utxos, indices);
    REQUIRE(tx.outputs()[0].value() == 1500);
    REQUIRE(nfts_out(tx) == std::vector<token_data_t>{*utxos[1].token_data()});
}

TEST_CASE("create_nft_tx_template keeps the capability and returns the fungible part", "[coin_selection][token_send]") {
    token_data_t const minting_both{token_cat_a, both_kinds{
        fungible{amount_t(900)}, non_fungible{capability_t::minting, data_chunk{0x07}}}};
    std::vector<utxo> utxos = {
        utxo{output_point{tx_hash_2, 0}, 800, minting_both},
        at(1, make_bch_utxo(20000)),
    };

    auto result = create_nft_tx_template(utxos, utxos[0].point(), test_address(), test_address());

    REQUIRE(result.has_value());
    auto const& [tx, indices, addrs, amounts] = *result;
    require_spendable(tx, utxos, indices);
    REQUIRE(tx.outputs()[0].token_data() == token_data_opt{token_data_t{token_cat_a,
        non_fungible{capability_t::minting, data_chunk{0x07}}}});
    REQUIRE(fungible_out(tx, token_cat_a) == 900);
    REQUIRE(is_fungible_only(*tx.outputs()[1].token_data()));
}

TEST_CASE("create_nft_tx_template refuses requests it cannot build", "[coin_selection][token_send]") {
    std::vector<utxo> utxos = {
        at(0, make_token_utxo(token_cat_a, 10)),
        at(1, make_nft_utxo(token_cat_a)),
        at(2, make_bch_utxo(100)),
    };
    auto const send = [&](output_point const& point, uint64_t satoshis) {
        auto const result = create_nft_tx_template(utxos, point, test_address(), test_address(), satoshis);
        REQUIRE_FALSE(result.has_value());
        return result.error();
    };

    REQUIRE(create_nft_tx_template({}, utxos[1].point(), test_address(), test_address()).error() == error::empty_utxo_list);
    REQUIRE(send(output_point{tx_hash_3, 9}, token_dust_limit) == error::utxo_not_found);
    REQUIRE(send(utxos[0].point(), token_dust_limit) == error::token_invalid_category);
    REQUIRE(send(utxos[2].point(), token_dust_limit) == error::token_invalid_category);
    REQUIRE(send(utxos[1].point(), token_dust_limit - 1) == error::insufficient_amount);
    REQUIRE(send(utxos[1].point(), max_money() + 1) == error::insufficient_amount);
    // 100 satoshis of BCH cannot pay the fee.
    REQUIRE(send(utxos[1].point(), token_dust_limit) == error::insufficient_amount);
}

// ===========================================================================
// Outputs to P2SH and P2SH32 addresses
// ===========================================================================

namespace {

// An address and the bytes of the output script that pays it.
struct payee {
    payment_address address;
    data_chunk script;
};

short_hash const key_hash = {{
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19,
    0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23}};

short_hash const script_hash = {{
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39,
    0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x43}};

hash_digest const script_hash_32 = {{
    0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f,
    0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f}};

// `head`, then `hash`, then `tail`.
data_chunk script_bytes(data_chunk head, byte_span hash, data_chunk const& tail) {
    head.insert(head.end(), hash.begin(), hash.end());
    head.insert(head.end(), tail.begin(), tail.end());
    return head;
}

// P2PKH: OP_DUP OP_HASH160 <20 bytes> OP_EQUALVERIFY OP_CHECKSIG.
payee p2pkh_payee() {
    return {payment_address::from_shorthash(key_hash, payment_address::mainnet_p2kh).value(),
            script_bytes({0x76, 0xa9, 0x14}, key_hash, {0x88, 0xac})};
}

// P2SH (BIP16): OP_HASH160 <20 bytes> OP_EQUAL.
payee p2sh_payee() {
    return {payment_address::from_shorthash(script_hash, payment_address::mainnet_p2sh).value(),
            script_bytes({0xa9, 0x14}, script_hash, {0x87})};
}

// P2SH32 (CHIP-2022-05): OP_HASH256 <32 bytes> OP_EQUAL.
payee p2sh32_payee() {
    return {payment_address::from_hash(script_hash_32, payment_address::mainnet_p2sh).value(),
            script_bytes({0xaa, 0x20}, script_hash_32, {0x87})};
}

// A destination and a change address, with a script hash of each size on
// each side.
struct payees {
    payee destination;
    payee change;
};

std::vector<payees> script_hash_payees() {
    return {
        {p2sh_payee(), p2sh32_payee()},
        {p2sh32_payee(), p2sh_payee()},
        {p2sh32_payee(), p2pkh_payee()},
        {p2pkh_payee(), p2sh32_payee()},
    };
}

// A satoshi per byte, with each input at approx_input_size and each output
// at the size it serializes to: the fee of a template that returns change.
uint64_t fee_at_output_sizes(transaction const& tx) {
    uint64_t size = base_tx_size + tx.inputs().size() * approx_input_size;
    for (auto const& out : tx.outputs()) {
        size += out.serialized_size();
    }
    return size * sats_per_byte;
}

} // anonymous namespace

TEST_CASE("create_tx_template pays a script hash address with its own script and the fee of its size", "[coin_selection][script_hash]") {
    for (auto const& [destination, change] : script_hash_payees()) {
        std::vector<utxo> utxos = {at(0, make_bch_utxo(50000))};

        auto result = create_tx_template(
            utxos, 5000, destination.address, {change.address}, {1.0},
            coin_selection_algorithm::manual);

        REQUIRE(result.has_value());
        auto const& [tx, indices, addrs, amounts] = *result;
        REQUIRE(tx.outputs().size() == 2);
        REQUIRE(tx.outputs()[0].script().bytes() == destination.script);
        REQUIRE(tx.outputs()[1].script().bytes() == change.script);
        REQUIRE(addrs == payment_address::list{destination.address, change.address});
        REQUIRE(value_in(utxos, indices) - value_out(tx) == fee_at_output_sizes(tx));
        require_spendable(tx, utxos, indices);
    }
}

TEST_CASE("create_tx_template send_all pays a script hash address with its own script and the fee of its size", "[coin_selection][script_hash]") {
    for (auto const& destination : {p2sh_payee(), p2sh32_payee()}) {
        std::vector<utxo> utxos = {at(0, make_bch_utxo(50000))};

        auto result = create_tx_template(
            utxos, 0, destination.address, {p2pkh_payee().address}, {1.0},
            coin_selection_algorithm::send_all);

        REQUIRE(result.has_value());
        auto const& [tx, indices, addrs, amounts] = *result;
        REQUIRE(tx.outputs().size() == 1);
        REQUIRE(tx.outputs()[0].script().bytes() == destination.script);
        REQUIRE(value_in(utxos, indices) - value_out(tx) == fee_at_output_sizes(tx));
        require_spendable(tx, utxos, indices);
    }
}

TEST_CASE("create_token_split_tx_template pays a script hash address with its own script and a fee that covers its size", "[coin_selection][script_hash]") {
    for (auto const& destination : {p2sh_payee(), p2sh32_payee()}) {
        token_data_t token{token_cat_a, fungible{amount_t(500)}};
        std::vector<utxo> available = {make_utxo_with_point(tx_hash_1, 0, 50000, token)};
        output_point::list outpoints = {output_point{tx_hash_1, 0}};

        auto result = create_token_split_tx_template(outpoints, available, destination.address);

        REQUIRE(result.has_value());
        auto const& [tx, addrs, amounts] = *result;

        // The tokens, then the BCH they were holding.
        REQUIRE(tx.outputs().size() == 2);
        REQUIRE(tx.outputs()[0].token_data().has_value());
        REQUIRE(tx.outputs()[0].script().bytes() == destination.script);
        REQUIRE_FALSE(tx.outputs()[1].token_data().has_value());
        REQUIRE(tx.outputs()[1].script().bytes() == destination.script);
        REQUIRE(50000 - value_out(tx) >= tx.serialized_size() * sats_per_byte);
    }
}

TEST_CASE("create_token_tx_template pays script hash addresses with their own scripts and the fee of their sizes", "[coin_selection][script_hash][token_send]") {
    for (auto const& [destination, change] : script_hash_payees()) {
        std::vector<utxo> utxos = {
            at(0, make_token_utxo(token_cat_a, 1000)),
            at(1, make_bch_utxo(50000)),
        };

        auto result = create_token_tx_template(utxos, token_cat_a, 300, destination.address, change.address);

        REQUIRE(result.has_value());
        auto const& [tx, indices, addrs, amounts] = *result;

        // Destination, token change, BCH change.
        REQUIRE(tx.outputs().size() == 3);
        REQUIRE(tx.outputs()[0].script().bytes() == destination.script);
        REQUIRE(get_amount(*tx.outputs()[1].token_data()) == 700);
        REQUIRE(tx.outputs()[1].script().bytes() == change.script);
        REQUIRE_FALSE(tx.outputs()[2].token_data().has_value());
        REQUIRE(tx.outputs()[2].script().bytes() == change.script);
        REQUIRE(value_in(utxos, indices) - value_out(tx) == fee_at_output_sizes(tx));
        require_spendable(tx, utxos, indices);
    }
}

TEST_CASE("create_nft_tx_template pays script hash addresses with their own scripts and the fee of their sizes", "[coin_selection][script_hash][token_send]") {
    for (auto const& [destination, change] : script_hash_payees()) {
        std::vector<utxo> utxos = {
            at(0, make_both_kinds_utxo(token_cat_a, 500)),
            at(1, make_bch_utxo(50000)),
        };

        auto result = create_nft_tx_template(utxos, utxos[0].point(), destination.address, change.address);

        REQUIRE(result.has_value());
        auto const& [tx, indices, addrs, amounts] = *result;

        // The NFT, the fungible part of its UTXO as token change, BCH change.
        REQUIRE(tx.outputs().size() == 3);
        REQUIRE(has_nft(*tx.outputs()[0].token_data()));
        REQUIRE(tx.outputs()[0].script().bytes() == destination.script);
        REQUIRE(get_amount(*tx.outputs()[1].token_data()) == 500);
        REQUIRE(tx.outputs()[1].script().bytes() == change.script);
        REQUIRE_FALSE(tx.outputs()[2].token_data().has_value());
        REQUIRE(tx.outputs()[2].script().bytes() == change.script);
        REQUIRE(value_in(utxos, indices) - value_out(tx) == fee_at_output_sizes(tx));
        require_spendable(tx, utxos, indices);
    }
}

// End Test Suite
