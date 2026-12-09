// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <limits>
#include <optional>
#include <string>

#include <kth/domain/wallet/cashtoken_minting.hpp>
#include <kth/domain/wallet/payment_address.hpp>

using namespace kth;
using namespace kth::domain::chain;
using namespace kth::domain::machine;
using namespace kth::domain::wallet;
using namespace kth::domain::wallet::cashtoken;

// ---------------------------------------------------------------------------
// Test fixtures
// ---------------------------------------------------------------------------

namespace {

hash_digest const category_a = {{
    0xAA, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01}};

hash_digest const parent_tx_a = {{
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88}};

hash_digest const parent_tx_b = {{
    0xCC, 0xDD, 0xEE, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};

// Deterministic fake address. payment_address constructed from a short_hash
// never validates on-chain but round-trips cleanly through the wallet API,
// which is all these unit tests need (they exercise the transaction-builder
// logic, not address derivation).
payment_address make_addr(uint8_t fill) {
    short_hash h{};
    h.fill(fill);
    return payment_address::from_shorthash(h, payment_address::mainnet_p2kh).value();
}

utxo make_bch_utxo(hash_digest const& parent, uint32_t index, uint64_t amount) {
    return utxo{output_point{parent, index}, amount, std::nullopt};
}

utxo make_ft_utxo(hash_digest const& parent, uint32_t index,
                  hash_digest const& cat, uint64_t ft, uint64_t sats = 800) {
    return utxo{
        output_point{parent, index},
        sats,
        token_data_t{cat, fungible{amount_t(ft)}}
    };
}

utxo make_nft_utxo(hash_digest const& parent, uint32_t index,
                   hash_digest const& cat,
                   capability_t cap,
                   data_chunk commitment,
                   uint64_t sats = 800) {
    return utxo{
        output_point{parent, index},
        sats,
        token_data_t{cat, non_fungible{cap, std::move(commitment)}}
    };
}

utxo make_both_utxo(hash_digest const& parent, uint32_t index,
                    hash_digest const& cat, uint64_t ft,
                    capability_t cap, data_chunk commitment,
                    uint64_t sats = 800) {
    return utxo{
        output_point{parent, index},
        sats,
        token_data_t{cat, both_kinds{
            fungible{amount_t(ft)},
            non_fungible{cap, std::move(commitment)}
        }}
    };
}

} // anonymous namespace

// ===========================================================================
// Commitment helper — tested against the reference vectors from
// Bitcoin Cash Node's `scriptnum_tests.cpp`.
// ===========================================================================

TEST_CASE("encode_nft_number: BCHN reference vectors", "[cashtoken_minting]") {
    // Sourced from bitcoin-cash-node/src/test/scriptnum_tests.cpp,
    // the canonical CScriptNum serialization suite.
    REQUIRE(encode_nft_number(0).value()    == data_chunk{});
    REQUIRE(encode_nft_number(1).value()    == data_chunk{0x01});
    REQUIRE(encode_nft_number(-1).value()   == data_chunk{0x81});
    REQUIRE(encode_nft_number(127).value()  == data_chunk{0x7f});
    REQUIRE(encode_nft_number(128).value()  == (data_chunk{0x80, 0x00}));
    REQUIRE(encode_nft_number(256).value()  == (data_chunk{0x00, 0x01}));
    REQUIRE(encode_nft_number(-255).value() == (data_chunk{0xff, 0x80}));
}

TEST_CASE("encode_nft_number: power-of-two boundaries", "[cashtoken_minting]") {
    // Just-under / just-over boundaries where the encoded length grows
    // by one byte. These are the exact transitions BCHN exercises in
    // its `offsets` loop.
    REQUIRE(encode_nft_number(0x7f)->size()   == 1);   // 127 = 7-bit max positive
    REQUIRE(encode_nft_number(0x80)->size()   == 2);   // 128 forces a new byte
    REQUIRE(encode_nft_number(0x7fff)->size() == 2);   // 15-bit max positive
    REQUIRE(encode_nft_number(0x8000)->size() == 3);   // 32768 forces a new byte
    REQUIRE(encode_nft_number(0xffff)->size() == 3);
    REQUIRE(encode_nft_number(0x10000)->size() == 3);
}

TEST_CASE("encode_nft_number: realistic NFT counter sizes", "[cashtoken_minting]") {
    // A counter commitment for a 10k-NFT collection fits in 2 bytes;
    // a 1M-NFT collection in 3 bytes — well under the 40-byte Descartes
    // cap and the 128-byte Leibniz cap.
    REQUIRE(encode_nft_number(500)->size()       == 2);
    REQUIRE(encode_nft_number(9999)->size()      == 2);
    REQUIRE(encode_nft_number(1'000'000)->size() == 3);
}

TEST_CASE("encode_nft_number: round-trip sanity for negatives", "[cashtoken_minting]") {
    // NFT counters are positive in practice, but the encoder must
    // preserve the full script-number range so callers can use it for
    // any commitment value they can derive from an integer.
    REQUIRE(encode_nft_number(-128).value() == (data_chunk{0x80, 0x80}));
    REQUIRE(encode_nft_number(-256).value() == (data_chunk{0x00, 0x81}));
}

TEST_CASE("encode_nft_number: INT64_MIN rejected with distinct error", "[cashtoken_minting]") {
    // `INT64_MIN` cannot be negated in two's complement and therefore
    // has no valid VM-number encoding. The function must surface this
    // as an error, NOT collide with the empty-chunk encoding of `0`.
    auto const r = encode_nft_number(std::numeric_limits<int64_t>::min());
    REQUIRE( ! r.has_value());
}

TEST_CASE("encode_nft_number: INT64_MAX encodes to a valid 8-byte vector", "[cashtoken_minting]") {
    // The upper bound of the VM-number range must round-trip.
    auto const r = encode_nft_number(std::numeric_limits<int64_t>::max());
    REQUIRE(r.has_value());
    REQUIRE(r->size() == 8);
}

// ===========================================================================
// Output factories
// ===========================================================================

TEST_CASE("create_ft_output produces a fungible-only token output", "[cashtoken_minting]") {
    auto out = create_ft_output(make_addr(0xAB), category_a, 1000, 1500);
    REQUIRE(out.token_data().has_value());
    auto const& td = out.token_data().value();
    REQUIRE(td.id == category_a);
    REQUIRE(is_fungible_only(td));
    REQUIRE(get_amount(td) == 1000);
    REQUIRE(out.value() == 1500);
}

TEST_CASE("create_nft_output produces an NFT output with capability", "[cashtoken_minting]") {
    data_chunk commitment{0xDE, 0xAD, 0xBE, 0xEF};
    auto out = create_nft_output(
        make_addr(0xCD), category_a, capability_t::mut, commitment, 1000);
    REQUIRE(out.token_data().has_value());
    auto const& td = out.token_data().value();
    REQUIRE(td.id == category_a);
    REQUIRE(has_nft(td));
    REQUIRE(get_nft(td).capability == capability_t::mut);
    REQUIRE(get_nft(td).commitment == commitment);
}

TEST_CASE("create_combined_token_output carries both FT and NFT in one output", "[cashtoken_minting]") {
    data_chunk commitment{0x01};
    auto out = create_combined_token_output(
        make_addr(0x01), category_a, 5000, capability_t::minting, commitment, 1000);
    REQUIRE(out.token_data().has_value());
    auto const& td = out.token_data().value();
    REQUIRE(get_amount(td) == 5000);
    REQUIRE(has_nft(td));
    REQUIRE(get_nft(td).capability == capability_t::minting);
}

// ===========================================================================
// prepare_genesis_utxo
// ===========================================================================

TEST_CASE("prepare_genesis_utxo produces a TX with output 0 at the requested amount", "[cashtoken_minting]") {
    prepare_genesis_params params{.destination = make_addr(0x11)};
    params.utxo = make_bch_utxo(parent_tx_a, 3, 50000);
    params.satoshis = 10000;

    auto result = prepare_genesis_utxo(params);
    REQUIRE(result.has_value());
    REQUIRE(result->signing_indices.size() == 1);
    REQUIRE(result->signing_indices[0] == 0);

    auto const& outs = result->transaction.outputs();
    REQUIRE(outs.size() >= 1);
    REQUIRE(outs[0].value() == 10000);
    REQUIRE( ! outs[0].token_data().has_value());
}

TEST_CASE("prepare_genesis_utxo rejects dust-level requested amount", "[cashtoken_minting]") {
    prepare_genesis_params params{.destination = make_addr(0x11)};
    params.utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.satoshis = 100;                // below bch_dust_limit

    auto result = prepare_genesis_utxo(params);
    REQUIRE( ! result.has_value());
}

TEST_CASE("prepare_genesis_utxo rejects insufficient input funds", "[cashtoken_minting]") {
    prepare_genesis_params params{.destination = make_addr(0x11)};
    params.utxo = make_bch_utxo(parent_tx_a, 0, 1000);   // barely above the request
    params.satoshis = 10000;

    auto result = prepare_genesis_utxo(params);
    REQUIRE( ! result.has_value());
}

// ===========================================================================
// create_token_genesis
// ===========================================================================

TEST_CASE("create_token_genesis requires the genesis UTXO to spend output index 0", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, /*index=*/3, 50000);
    params.ft_amount = 1000;

    auto result = create_token_genesis(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_invalid_category);
}

TEST_CASE("create_token_genesis requires at least one payload kind", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    // neither ft_amount nor nft set

    auto result = create_token_genesis(params);
    REQUIRE( ! result.has_value());
}

TEST_CASE("create_token_genesis creates a pure-fungible genesis output", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.ft_amount = 1'000'000;

    auto result = create_token_genesis(params);
    REQUIRE(result.has_value());
    REQUIRE(result->category_id == parent_tx_a);
    REQUIRE(result->transaction.outputs().size() >= 1);

    auto const& o0 = result->transaction.outputs()[0];
    REQUIRE(o0.token_data().has_value());
    auto const& td = o0.token_data().value();
    REQUIRE(td.id == parent_tx_a);
    REQUIRE(is_fungible_only(td));
    REQUIRE(get_amount(td) == 1'000'000);
}

TEST_CASE("create_token_genesis creates a minting NFT (nft-only, minting capability)", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.nft = nft_spec{capability_t::minting, data_chunk{0x00}};

    auto result = create_token_genesis(params);
    REQUIRE(result.has_value());
    auto const& td = result->transaction.outputs()[0].token_data().value();
    REQUIRE(has_nft(td));
    REQUIRE(is_minting_nft(td));
}

TEST_CASE("create_token_genesis creates FT + minting NFT combined output", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.ft_amount = 1000;
    params.nft = nft_spec{capability_t::minting, data_chunk{0x00}};

    auto result = create_token_genesis(params);
    REQUIRE(result.has_value());
    auto const& td = result->transaction.outputs()[0].token_data().value();
    REQUIRE(has_nft(td));
    REQUIRE(is_minting_nft(td));
    REQUIRE(get_amount(td) == 1000);
}

TEST_CASE("create_token_genesis rejects oversized NFT commitment (>40 bytes)", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.nft = nft_spec{
        capability_t::none,
        data_chunk(41, 0xAB)
    };

    auto result = create_token_genesis(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_commitment_oversized);
}

TEST_CASE("create_token_genesis rejects zero fungible amount", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.ft_amount = 0;

    auto result = create_token_genesis(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_amount_overflow);
}

TEST_CASE("create_token_genesis rejects fungible amount above INT64_MAX", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.ft_amount = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1;

    auto result = create_token_genesis(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_amount_overflow);
}

// ===========================================================================
// create_token_mint
// ===========================================================================

TEST_CASE("create_token_mint requires the source UTXO to carry a minting NFT", "[cashtoken_minting]") {
    token_mint_params params{};
    // Give the source UTXO an immutable NFT instead of a minting one.
    params.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::none, data_chunk{0x01});
    params.nfts.push_back({make_addr(0x22), data_chunk{0x02}, capability_t::none, 800});
    params.minting_destination = make_addr(0x11);

    auto result = create_token_mint(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_invalid_category);
}

TEST_CASE("create_token_mint rejects an empty NFT list", "[cashtoken_minting]") {
    token_mint_params params{};
    params.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, 10000);
    params.minting_destination = make_addr(0x11);
    // params.nfts intentionally empty

    auto result = create_token_mint(params);
    REQUIRE( ! result.has_value());
}

TEST_CASE("create_token_mint preserves the minting NFT in output 0 and mints one NFT", "[cashtoken_minting]") {
    token_mint_params params{};
    params.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, 10000);
    params.minting_destination = make_addr(0x11);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.nfts.push_back({make_addr(0x22), data_chunk{0x01}, capability_t::none, 800});

    auto result = create_token_mint(params);
    REQUIRE(result.has_value());
    REQUIRE(result->minted_output_indices.size() == 1);
    REQUIRE(result->minted_output_indices[0] == 1);

    // Output 0: minting NFT preserved
    auto const& o0 = result->transaction.outputs()[0];
    REQUIRE(o0.token_data().has_value());
    REQUIRE(is_minting_nft(o0.token_data().value()));

    // Output 1: the minted NFT (immutable)
    auto const& o1 = result->transaction.outputs()[1];
    REQUIRE(o1.token_data().has_value());
    REQUIRE(is_immutable_nft(o1.token_data().value()));
    REQUIRE(get_nft(o1.token_data().value()).commitment == data_chunk{0x01});
}

TEST_CASE("create_token_mint batches many NFTs into consecutive outputs", "[cashtoken_minting]") {
    token_mint_params params{};
    params.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, 100000);
    params.minting_destination = make_addr(0x11);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 500000));
    for (uint8_t i = 0; i < 10; ++i) {
        params.nfts.push_back({
            make_addr(0xA0 + i),
            data_chunk{uint8_t(i + 1)},
            capability_t::none,
            800
        });
    }

    auto result = create_token_mint(params);
    REQUIRE(result.has_value());
    REQUIRE(result->minted_output_indices.size() == 10);
    // minting NFT at 0, minted NFTs at 1..10
    REQUIRE(result->minted_output_indices.front() == 1);
    REQUIRE(result->minted_output_indices.back() == 10);
}

TEST_CASE("create_token_mint updates the minting NFT commitment when requested", "[cashtoken_minting]") {
    token_mint_params params{};
    params.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, 10000);
    params.minting_destination = make_addr(0x11);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.new_minting_commitment = data_chunk{0x05};
    params.nfts.push_back({make_addr(0x22), data_chunk{0x01}, capability_t::none, 800});

    auto result = create_token_mint(params);
    REQUIRE(result.has_value());
    auto const& o0 = result->transaction.outputs()[0];
    REQUIRE(get_nft(o0.token_data().value()).commitment == data_chunk{0x05});
}

// ===========================================================================
// create_token_transfer
// ===========================================================================

TEST_CASE("create_token_transfer sends a fungible amount and emits token change", "[cashtoken_minting]") {
    token_transfer_params params{.destination = make_addr(0x22)};
    params.token_utxos.push_back(make_ft_utxo(parent_tx_a, 0, category_a, 1000, 800));
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.ft_amount = 300;
    params.token_change_address = make_addr(0x11);
    params.bch_change_address = make_addr(0x11);

    auto result = create_token_transfer(params);
    REQUIRE(result.has_value());

    // output 0: destination with 300 FT
    auto const& o0 = result->transaction.outputs()[0];
    REQUIRE(get_amount(o0.token_data().value()) == 300);

    // output 1: token change with 700 FT (1000 - 300)
    auto const& o1 = result->transaction.outputs()[1];
    REQUIRE(get_amount(o1.token_data().value()) == 700);
}

TEST_CASE("create_token_transfer rejects insufficient fungible supply", "[cashtoken_minting]") {
    token_transfer_params params{.destination = make_addr(0x22)};
    params.token_utxos.push_back(make_ft_utxo(parent_tx_a, 0, category_a, 100));
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.ft_amount = 1000;
    params.token_change_address = make_addr(0x11);

    auto result = create_token_transfer(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_fungible_insufficient);
}

TEST_CASE("create_token_transfer rejects zero fungible amount", "[cashtoken_minting]") {
    token_transfer_params params{.destination = make_addr(0x22)};
    params.token_utxos.push_back(make_ft_utxo(parent_tx_a, 0, category_a, 1000));
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.ft_amount = 0;
    params.token_change_address = make_addr(0x11);

    auto result = create_token_transfer(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_amount_overflow);
}

TEST_CASE("create_token_transfer rejects fungible amount above INT64_MAX", "[cashtoken_minting]") {
    // Values above `INT64_MAX` are outside the VM token-amount range;
    // `make_fungible` would otherwise accept the out-of-range value and
    // the transaction would only fail at broadcast-time token
    // validation — returning a clear API error here is the difference
    // between a loud compile-time-quality rejection and a silent
    // unrelayable TX handed back to the caller.
    token_transfer_params params{.destination = make_addr(0x22)};
    params.token_utxos.push_back(make_ft_utxo(parent_tx_a, 0, category_a, 1000));
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.ft_amount = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1;
    params.token_change_address = make_addr(0x11);

    auto result = create_token_transfer(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_amount_overflow);
}

TEST_CASE("create_token_transfer rejects UTXOs from different categories", "[cashtoken_minting]") {
    hash_digest category_b = {{0xBB, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                               0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02}};

    token_transfer_params params{.destination = make_addr(0x22)};
    params.token_utxos.push_back(make_ft_utxo(parent_tx_a, 0, category_a, 100));
    params.token_utxos.push_back(make_ft_utxo(parent_tx_a, 1, category_b, 100));
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.ft_amount = 50;
    params.token_change_address = make_addr(0x11);

    auto result = create_token_transfer(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_invalid_category);
}

TEST_CASE("create_token_transfer transfers an NFT identified by commitment", "[cashtoken_minting]") {
    data_chunk target{0xDE, 0xAD};
    token_transfer_params params{.destination = make_addr(0x22)};
    params.token_utxos.push_back(make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::none, target));
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.nft = nft_spec{capability_t::none, target};

    auto result = create_token_transfer(params);
    REQUIRE(result.has_value());
    auto const& o0 = result->transaction.outputs()[0];
    REQUIRE(has_nft(o0.token_data().value()));
    REQUIRE(get_nft(o0.token_data().value()).commitment == target);
}

TEST_CASE("create_token_transfer rejects NFT not present in inputs", "[cashtoken_minting]") {
    token_transfer_params params{.destination = make_addr(0x22)};
    params.token_utxos.push_back(make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::none, data_chunk{0x01}));
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.nft = nft_spec{capability_t::none, data_chunk{0xFF}};

    auto result = create_token_transfer(params);
    REQUIRE( ! result.has_value());
}

// ===========================================================================
// create_token_burn
// ===========================================================================

TEST_CASE("create_token_burn destroys all fungible tokens when amount == balance", "[cashtoken_minting]") {
    token_burn_params params{.destination = make_addr(0x22)};
    params.token_utxo = make_ft_utxo(parent_tx_a, 0, category_a, 1000, 800);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.burn_ft_amount = 1000;

    auto result = create_token_burn(params);
    REQUIRE(result.has_value());
    // After burning everything, output 0 has no token payload.
    auto const& o0 = result->transaction.outputs()[0];
    REQUIRE( ! o0.token_data().has_value());
}

TEST_CASE("create_token_burn destroys part of the FT supply and keeps the rest", "[cashtoken_minting]") {
    token_burn_params params{.destination = make_addr(0x22)};
    params.token_utxo = make_ft_utxo(parent_tx_a, 0, category_a, 1000, 800);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.burn_ft_amount = 300;

    auto result = create_token_burn(params);
    REQUIRE(result.has_value());
    auto const& o0 = result->transaction.outputs()[0];
    REQUIRE(o0.token_data().has_value());
    REQUIRE(get_amount(o0.token_data().value()) == 700);
}

TEST_CASE("create_token_burn refuses to burn more FT than the UTXO holds", "[cashtoken_minting]") {
    token_burn_params params{.destination = make_addr(0x22)};
    params.token_utxo = make_ft_utxo(parent_tx_a, 0, category_a, 100, 800);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.burn_ft_amount = 1000;

    auto result = create_token_burn(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_fungible_insufficient);
}

TEST_CASE("create_token_burn burns the NFT while keeping the FT side of a both-kinds UTXO", "[cashtoken_minting]") {
    token_burn_params params{.destination = make_addr(0x22)};
    params.token_utxo = make_both_utxo(
        parent_tx_a, 0, category_a, 500,
        capability_t::minting, data_chunk{0x00}, 10000);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.burn_nft = true;

    auto result = create_token_burn(params);
    REQUIRE(result.has_value());
    auto const& o0 = result->transaction.outputs()[0];
    REQUIRE(o0.token_data().has_value());
    // FT survives, NFT gone
    REQUIRE(is_fungible_only(o0.token_data().value()));
    REQUIRE(get_amount(o0.token_data().value()) == 500);
}

TEST_CASE("create_token_burn refuses a no-op burn request", "[cashtoken_minting]") {
    token_burn_params params{.destination = make_addr(0x22)};
    params.token_utxo = make_ft_utxo(parent_tx_a, 0, category_a, 1000, 800);
    // neither burn_ft_amount nor burn_nft

    auto result = create_token_burn(params);
    REQUIRE( ! result.has_value());
}

TEST_CASE("create_token_burn attaches an OP_RETURN message when provided", "[cashtoken_minting]") {
    token_burn_params params{.destination = make_addr(0x22)};
    params.token_utxo = make_ft_utxo(parent_tx_a, 0, category_a, 1000, 800);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.burn_ft_amount = 1000;
    params.message = std::string{"final supply close"};

    auto result = create_token_burn(params);
    REQUIRE(result.has_value());
    REQUIRE(result->transaction.outputs().size() >= 2);
    auto const& op_return = result->transaction.outputs()[1];
    REQUIRE(op_return.value() == 0);
    REQUIRE( ! op_return.token_data().has_value());
}

// ===========================================================================
// High-level: create_ft
// ===========================================================================

TEST_CASE("create_ft builds a simple FT genesis", "[cashtoken_minting]") {
    ft_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.total_supply = 21'000'000;

    auto result = create_ft(params);
    REQUIRE(result.has_value());
    auto const& td = result->transaction.outputs()[0].token_data().value();
    REQUIRE(is_fungible_only(td));
    REQUIRE(get_amount(td) == 21'000'000);
}

TEST_CASE("create_ft with_minting_nft produces both FT and minting NFT", "[cashtoken_minting]") {
    ft_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.total_supply = 1'000'000;
    params.with_minting_nft = true;

    auto result = create_ft(params);
    REQUIRE(result.has_value());
    auto const& td = result->transaction.outputs()[0].token_data().value();
    REQUIRE(is_minting_nft(td));
    REQUIRE(get_amount(td) == 1'000'000);
}

// ===========================================================================
// High-level: create_nft_collection
// ===========================================================================

TEST_CASE("create_nft_collection partitions NFTs into batches and returns a plan", "[cashtoken_minting]") {
    nft_collection_params params{.creator_address = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 1'000'000);
    for (uint8_t i = 0; i < 12; ++i) {
        params.nfts.push_back({data_chunk{uint8_t(i + 1)}, std::nullopt});
    }
    params.batch_size = 5;

    auto result = create_nft_collection(params);
    REQUIRE(result.has_value());
    REQUIRE(result->category_id == parent_tx_a);
    // 12 NFTs / 5 per batch = 3 batches (5 + 5 + 2)
    REQUIRE(result->batches.size() == 3);
    REQUIRE(result->batches[0].mint_requests.size() == 5);
    REQUIRE(result->batches[1].mint_requests.size() == 5);
    REQUIRE(result->batches[2].mint_requests.size() == 2);
    REQUIRE(result->final_burn == true);
}

TEST_CASE("create_nft_collection honours keep_minting_token", "[cashtoken_minting]") {
    nft_collection_params params{.creator_address = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 1'000'000);
    params.nfts.push_back({data_chunk{0x01}, std::nullopt});
    params.keep_minting_token = true;

    auto result = create_nft_collection(params);
    REQUIRE(result.has_value());
    REQUIRE(result->final_burn == false);
}

TEST_CASE("create_nft_collection rejects oversized commitments upfront", "[cashtoken_minting]") {
    nft_collection_params params{.creator_address = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 1'000'000);
    // second NFT has an oversized commitment; the whole plan must be rejected.
    params.nfts.push_back({data_chunk{0x01}, std::nullopt});
    params.nfts.push_back({data_chunk(41, 0xAB), std::nullopt});

    auto result = create_nft_collection(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_commitment_oversized);
}

TEST_CASE("create_nft_collection rejects an empty NFT list", "[cashtoken_minting]") {
    nft_collection_params params{.creator_address = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 1'000'000);

    auto result = create_nft_collection(params);
    REQUIRE( ! result.has_value());
}

// ===========================================================================
// Safety guards added in response to review feedback
// ===========================================================================

TEST_CASE("create_token_genesis rejects token-carrying fee UTXOs (would burn tokens)", "[cashtoken_minting]") {
    token_genesis_params params{.destination = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 50000);
    params.ft_amount = 1000;
    // A token-bearing UTXO in fee_utxos would be silently burned.
    params.fee_utxos.push_back(make_ft_utxo(parent_tx_b, 1, category_a, 500));

    auto result = create_token_genesis(params);
    REQUIRE( ! result.has_value());
}

TEST_CASE("create_token_mint rejects an oversized new_minting_commitment", "[cashtoken_minting]") {
    token_mint_params params{};
    params.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, 10000);
    params.minting_destination = make_addr(0x11);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.new_minting_commitment = data_chunk(41, 0xAB);  // 41 > 40 byte limit
    params.nfts.push_back({make_addr(0x22), data_chunk{0x01}, capability_t::none, 800});

    auto result = create_token_mint(params);
    REQUIRE( ! result.has_value());
    REQUIRE(result.error() == kth::error::token_commitment_oversized);
}

TEST_CASE("create_token_mint accepts commitments above 40 bytes under Leibniz script flags", "[cashtoken_minting]") {
    // The 2026-May Leibniz upgrade raises the NFT commitment cap from
    // 40 to 128 bytes; it is gated by `script_flags::bch_loops`. When
    // the caller opts in via `script_flags`, a commitment that would
    // be rejected under Descartes rules must be accepted.
    token_mint_params params{};
    params.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, 10000);
    params.minting_destination = make_addr(0x11);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.script_flags = script_flags::bch_loops;
    params.nfts.push_back({
        make_addr(0x22),
        data_chunk(80, 0xAA),           // 40 < 80 ≤ 128
        capability_t::none,
        891                             // the dust of this 149-byte output
    });

    auto result = create_token_mint(params);
    REQUIRE(result.has_value());
}

TEST_CASE("create_token_mint rejects a minting UTXO below the token dust limit", "[cashtoken_minting]") {
    token_mint_params params{};
    // Carrier BCH below token_dust_limit (800) would produce an
    // unrelayable preserved-minting output.
    params.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, 500);
    params.minting_destination = make_addr(0x11);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.nfts.push_back({make_addr(0x22), data_chunk{0x01}, capability_t::none, 800});

    auto result = create_token_mint(params);
    REQUIRE( ! result.has_value());
}

TEST_CASE("create_token_burn rejects a message above the OP_RETURN standardness limit", "[cashtoken_minting]") {
    token_burn_params params{.destination = make_addr(0x22)};
    params.token_utxo = make_ft_utxo(parent_tx_a, 0, category_a, 1000, 800);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.burn_ft_amount = 1000;
    params.message = std::string(max_op_return_payload_size + 1, 'X');

    auto result = create_token_burn(params);
    REQUIRE( ! result.has_value());
}

TEST_CASE("create_token_burn accepts a message at the OP_RETURN standardness boundary", "[cashtoken_minting]") {
    token_burn_params params{.destination = make_addr(0x22)};
    params.token_utxo = make_ft_utxo(parent_tx_a, 0, category_a, 1000, 800);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.burn_ft_amount = 1000;
    params.message = std::string(max_op_return_payload_size, 'X');

    auto result = create_token_burn(params);
    REQUIRE(result.has_value());
}

// ===========================================================================
// Token outputs carry the dust of their own size
// ===========================================================================
//
// BCHN refuses to relay an output below 3 * (serialized size + 148) satoshis
// (policy.cpp, GetDustThreshold, at its default dust relay fee). For a P2PKH
// output with an NFT whose commitment is L bytes, 1 to 128, that is
// 651 + 3 * L: 798 at 49 bytes, 801 at 50 and 1035 at 128. The figures below
// were read off a BCHN 29.2.1 node with testmempoolaccept, not computed with
// the library.

namespace {

uint64_t relay_dust(output const& out) {
    return uint64_t(3) * (out.serialized_size(true) + 148);
}

// The error of a call that must have been refused.
std::error_code refusal(auto const& result) {
    REQUIRE_FALSE(result.has_value());
    return result.error();
}

bool clears_relay_dust(transaction const& tx) {
    for (auto const& out : tx.outputs()) {
        if (out.value() < relay_dust(out)) {
            return false;
        }
    }
    return true;
}

} // anonymous namespace

TEST_CASE("create_token_genesis refuses a token output below the dust of its size", "[cashtoken_minting]") {
    auto const genesis = [](size_t commitment, uint64_t satoshis, std::optional<uint64_t> ft = std::nullopt) {
        token_genesis_params params{.destination = make_addr(0x22)};
        params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 100000);
        params.ft_amount = ft;
        params.nft = nft_spec{capability_t::none, data_chunk(commitment, 0xAB)};
        params.satoshis = satoshis;
        params.script_flags = script_flags::bch_loops;
        return create_token_genesis(params);
    };

    // Up to 49 bytes token_dust_limit is the larger of the two.
    REQUIRE(genesis(49, 800).has_value());
    REQUIRE(refusal(genesis(49, 799)) == kth::error::insufficient_amount);

    // From 50 bytes the size decides.
    REQUIRE(refusal(genesis(50, 800)) == kth::error::insufficient_amount);
    REQUIRE(genesis(50, 801).has_value());

    auto const at_limit = genesis(128, 1035);
    REQUIRE(at_limit.has_value());
    REQUIRE(at_limit->transaction.outputs()[0].value() == 1035);
    REQUIRE(relay_dust(at_limit->transaction.outputs()[0]) == 1035);
    REQUIRE(refusal(genesis(128, 1034)) == kth::error::insufficient_amount);

    // A fungible amount in the same output adds its own bytes: nine for the
    // largest amount, 206 bytes in all.
    uint64_t const largest = uint64_t(std::numeric_limits<int64_t>::max());
    auto const both = genesis(128, 1062, largest);
    REQUIRE(both.has_value());
    REQUIRE(relay_dust(both->transaction.outputs()[0]) == 1062);
    REQUIRE(refusal(genesis(128, 1061, largest)) == kth::error::insufficient_amount);
}

TEST_CASE("create_token_mint refuses a minted nft below the dust of its size", "[cashtoken_minting]") {
    auto const mint = [](uint64_t satoshis) {
        token_mint_params params{};
        params.minting_utxo = make_nft_utxo(
            parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, 1000);
        params.minting_destination = make_addr(0x11);
        params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
        params.script_flags = script_flags::bch_loops;
        params.nfts.push_back({make_addr(0x22), data_chunk(128, 0xAB), capability_t::none, satoshis});
        return create_token_mint(params);
    };

    auto const at_limit = mint(1035);
    REQUIRE(at_limit.has_value());
    REQUIRE(at_limit->transaction.outputs()[1].value() == 1035);
    REQUIRE(relay_dust(at_limit->transaction.outputs()[1]) == 1035);
    REQUIRE(clears_relay_dust(at_limit->transaction));

    REQUIRE(refusal(mint(1034)) == kth::error::insufficient_amount);
}

TEST_CASE("create_token_mint refuses a longer minting commitment its utxo cannot carry", "[cashtoken_minting]") {
    // Output 0 keeps the BCH of the minting UTXO, whatever the commitment.
    auto const mint = [](uint64_t carrier) {
        token_mint_params params{};
        params.minting_utxo = make_nft_utxo(
            parent_tx_a, 0, category_a, capability_t::minting, data_chunk{0x00}, carrier);
        params.new_minting_commitment = data_chunk(128, 0xCD);
        params.minting_destination = make_addr(0x11);
        params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
        params.script_flags = script_flags::bch_loops;
        params.nfts.push_back({make_addr(0x22), data_chunk{0x01}, capability_t::none, 800});
        return create_token_mint(params);
    };

    auto const at_limit = mint(1035);
    REQUIRE(at_limit.has_value());
    REQUIRE(at_limit->transaction.outputs()[0].value() == 1035);
    REQUIRE(relay_dust(at_limit->transaction.outputs()[0]) == 1035);
    REQUIRE(clears_relay_dust(at_limit->transaction));

    REQUIRE(refusal(mint(1034)) == kth::error::insufficient_amount);
}

TEST_CASE("create_token_mint counts the fungible amount of the minting utxo in its dust", "[cashtoken_minting]") {
    // A 128-byte commitment beside 100 fungible units: 198 bytes.
    auto const mint = [](uint64_t carrier) {
        token_mint_params params{};
        params.minting_utxo = make_both_utxo(
            parent_tx_a, 0, category_a, 100, capability_t::minting, data_chunk{0x00}, carrier);
        params.new_minting_commitment = data_chunk(128, 0xCD);
        params.minting_destination = make_addr(0x11);
        params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
        params.script_flags = script_flags::bch_loops;
        params.nfts.push_back({make_addr(0x22), data_chunk{0x01}, capability_t::none, 800});
        return create_token_mint(params);
    };

    auto const at_limit = mint(1038);
    REQUIRE(at_limit.has_value());
    REQUIRE(at_limit->transaction.outputs()[0].value() == 1038);
    REQUIRE(relay_dust(at_limit->transaction.outputs()[0]) == 1038);

    REQUIRE(refusal(mint(1037)) == kth::error::insufficient_amount);
}

TEST_CASE("create_token_mint reports a corrupted fungible amount before the dust of the minting utxo", "[cashtoken_minting]") {
    // A stored amount above INT64_MAX, on a minting UTXO of 500 satoshis.
    token_mint_params params{};
    params.minting_utxo = make_both_utxo(
        parent_tx_a, 0, category_a, uint64_t(std::numeric_limits<int64_t>::max()) + 1,
        capability_t::minting, data_chunk{0x00}, 500);
    params.minting_destination = make_addr(0x11);
    params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    params.nfts.push_back({make_addr(0x22), data_chunk{0x01}, capability_t::none, 800});

    REQUIRE(refusal(create_token_mint(params)) == kth::error::token_amount_overflow);
}

TEST_CASE("create_token_transfer refuses a destination nft below the dust of its size", "[cashtoken_minting]") {
    data_chunk const commitment(128, 0xAB);
    auto const transfer = [&](uint64_t satoshis) {
        token_transfer_params params{.destination = make_addr(0x22)};
        params.token_utxos.push_back(make_nft_utxo(
            parent_tx_a, 0, category_a, capability_t::none, commitment, 1035));
        params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
        params.nft = nft_spec{capability_t::none, commitment};
        params.satoshis = satoshis;
        return create_token_transfer(params);
    };

    auto const at_limit = transfer(1035);
    REQUIRE(at_limit.has_value());
    REQUIRE(at_limit->transaction.outputs()[0].value() == 1035);
    REQUIRE(relay_dust(at_limit->transaction.outputs()[0]) == 1035);

    REQUIRE(refusal(transfer(1034)) == kth::error::insufficient_amount);
}

TEST_CASE("create_token_transfer returns each carried nft with the dust of its size", "[cashtoken_minting]") {
    // Three NFTs of the category go in, with 7 fungible units on the second.
    // The first is sent; the others and the units come back as token change.
    data_chunk const sent(3, 0x01);
    data_chunk const carried_128(128, 0x02);
    data_chunk const carried_64(64, 0x03);

    // Outputs: destination 800 (72 bytes), fungible change 800 (69 bytes),
    // carried NFTs 1035 (197 bytes) and 843 (133 bytes). Fee without BCH
    // change: 10 + 4 * 148 + 72 + 69 + 197 + 133 = 1073.
    // Inputs: 1000 + 1035 + 843 + the fee UTXO.
    uint64_t const exact_fee_utxo = 800 + 800 + 1035 + 843 + 1073 - 1000 - 1035 - 843;

    auto const transfer = [&](uint64_t fee_utxo) {
        token_transfer_params params{.destination = make_addr(0x22)};
        params.token_utxos.push_back(make_nft_utxo(
            parent_tx_a, 0, category_a, capability_t::none, sent, 1000));
        params.token_utxos.push_back(make_both_utxo(
            parent_tx_a, 1, category_a, 7, capability_t::none, carried_128, 1035));
        params.token_utxos.push_back(make_nft_utxo(
            parent_tx_a, 2, category_a, capability_t::none, carried_64, 843));
        params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, fee_utxo));
        params.nft = nft_spec{capability_t::none, sent};
        params.token_change_address = make_addr(0x33);
        params.satoshis = 800;
        return create_token_transfer(params);
    };

    auto const exact = transfer(exact_fee_utxo);
    REQUIRE(exact.has_value());
    auto const& outs = exact->transaction.outputs();
    REQUIRE(outs.size() == 4);
    REQUIRE(outs[0].value() == 800);
    REQUIRE(outs[1].value() == 800);                    // fungible change
    REQUIRE(get_amount(outs[1].token_data().value()) == 7);
    REQUIRE(outs[2].value() == 1035);
    REQUIRE(get_nft(outs[2].token_data().value()).commitment == carried_128);
    REQUIRE(relay_dust(outs[2]) == 1035);
    REQUIRE(outs[3].value() == 843);
    REQUIRE(get_nft(outs[3].token_data().value()).commitment == carried_64);
    REQUIRE(relay_dust(outs[3]) == 843);
    REQUIRE(clears_relay_dust(exact->transaction));

    // One satoshi less does not pay for the outputs and their fee.
    REQUIRE(refusal(transfer(exact_fee_utxo - 1)) == kth::error::insufficient_amount);
}

TEST_CASE("create_token_burn refuses a remaining nft below the dust of its size", "[cashtoken_minting]") {
    // Every fungible unit is burned; the NFT with its 128-byte commitment stays.
    auto const burn = [](uint64_t satoshis) {
        token_burn_params params{.destination = make_addr(0x22)};
        params.token_utxo = make_both_utxo(
            parent_tx_a, 0, category_a, 1000, capability_t::none, data_chunk(128, 0xAB), 1035);
        params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
        params.burn_ft_amount = 1000;
        params.satoshis = satoshis;
        return create_token_burn(params);
    };

    auto const at_limit = burn(1035);
    REQUIRE(at_limit.has_value());
    REQUIRE(at_limit->transaction.outputs()[0].value() == 1035);
    REQUIRE(relay_dust(at_limit->transaction.outputs()[0]) == 1035);

    REQUIRE(refusal(burn(1034)) == kth::error::insufficient_amount);
}

TEST_CASE("create_token_burn counts the fungible amount that remains beside the nft", "[cashtoken_minting]") {
    // 900 of 1000 units are burned; 100 stay beside the 128-byte NFT: 198 bytes.
    auto const burn = [](uint64_t satoshis) {
        token_burn_params params{.destination = make_addr(0x22)};
        params.token_utxo = make_both_utxo(
            parent_tx_a, 0, category_a, 1000, capability_t::none, data_chunk(128, 0xAB), 1038);
        params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
        params.burn_ft_amount = 900;
        params.satoshis = satoshis;
        return create_token_burn(params);
    };

    auto const at_limit = burn(1038);
    REQUIRE(at_limit.has_value());
    REQUIRE(at_limit->transaction.outputs()[0].value() == 1038);
    REQUIRE(relay_dust(at_limit->transaction.outputs()[0]) == 1038);

    REQUIRE(refusal(burn(1037)) == kth::error::insufficient_amount);
}

TEST_CASE("create_token_burn holds an output with no token left to bch_dust_limit", "[cashtoken_minting]") {
    auto const burn = [](uint64_t satoshis) {
        token_burn_params params{.destination = make_addr(0x22)};
        params.token_utxo = make_ft_utxo(parent_tx_a, 0, category_a, 1000, 800);
        params.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
        params.burn_ft_amount = 1000;
        params.satoshis = satoshis;
        return create_token_burn(params);
    };

    auto const at_limit = burn(546);
    REQUIRE(at_limit.has_value());
    REQUIRE(at_limit->transaction.outputs()[0].value() == 546);
    REQUIRE_FALSE(at_limit->transaction.outputs()[0].token_data().has_value());

    REQUIRE(refusal(burn(545)) == kth::error::insufficient_amount);
}

TEST_CASE("create_nft_collection gives each nft the dust of its size", "[cashtoken_minting]") {
    nft_collection_params params{.creator_address = make_addr(0x11)};
    params.genesis_utxo = make_bch_utxo(parent_tx_a, 0, 100000);
    params.script_flags = script_flags::bch_loops;
    params.nfts.push_back({data_chunk(49, 0x01), std::nullopt});
    params.nfts.push_back({data_chunk(50, 0x02), std::nullopt});
    params.nfts.push_back({data_chunk(128, 0x03), std::nullopt});

    auto const plan = create_nft_collection(params);
    REQUIRE(plan.has_value());
    REQUIRE(plan->batches.size() == 1);
    auto const& requests = plan->batches[0].mint_requests;
    REQUIRE(requests.size() == 3);
    REQUIRE(requests[0].satoshis == 800);
    REQUIRE(requests[1].satoshis == 801);
    REQUIRE(requests[2].satoshis == 1035);

    // The batch mints as planned, and every output it builds can be relayed.
    token_mint_params mint{};
    mint.minting_utxo = make_nft_utxo(
        parent_tx_a, 0, plan->category_id, capability_t::minting, data_chunk{0x00}, 1000);
    mint.minting_destination = make_addr(0x11);
    mint.fee_utxos.push_back(make_bch_utxo(parent_tx_b, 0, 50000));
    mint.script_flags = script_flags::bch_loops;
    mint.nfts = requests;
    auto const minted = create_token_mint(mint);
    REQUIRE(minted.has_value());
    REQUIRE(minted->transaction.outputs()[3].value() == 1035);
    REQUIRE(clears_relay_dust(minted->transaction));
}
