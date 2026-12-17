// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// This file is named .cpp solely so it can use Catch2 (which is C++).
// Everything inside the test bodies is plain C: no namespaces, no
// templates, no <chrono>, no std::*, no auto, no references, no constexpr.
// Only Catch2's TEST_CASE / REQUIRE macros are C++. The point is that
// these tests must exercise the C-API exactly the way a C consumer would.

#include <catch2/catch_test_macros.hpp>

#include <stdint.h>
#include <string.h>

#include <kth/capi/chain/script_flags.h>
#include <kth/capi/domain/chain/input.h>
#include <kth/capi/domain/chain/input_list.h>
#include <kth/capi/domain/chain/output.h>
#include <kth/capi/domain/chain/output_list.h>
#include <kth/capi/domain/chain/output_point.h>
#include <kth/capi/domain/chain/script.h>
#include <kth/capi/domain/chain/sighash_cache.h>
#include <kth/capi/domain/chain/transaction.h>
#include <kth/capi/primitives.h>
#include <kth/capi/vm/program.h>

#include "../test_helpers.hpp"

// ---------------------------------------------------------------------------
// Fixtures
// ---------------------------------------------------------------------------

// SIGHASH_ALL | SIGHASH_FORKID: the signature hash that commits to the
// outpoints, the sequences and the outputs of the whole transaction.
static uint8_t const kSighashAllForkId = 0x41;

// Two inputs and two OP_RETURN outputs. Each input carries the output it
// spends, as a transaction under validation does: the signature hash of the
// BCH algorithm reads it.
static kth_transaction_mut_t make_transaction(void) {
    uint8_t const op_return[1] = { 0x6a };
    kth_script_mut_t data_script = NULL;
    REQUIRE(kth_domain_chain_script_construct_from_data(op_return, 1, 0, &data_script) == kth_ec_success);
    kth_script_mut_t empty_script = kth_domain_chain_script_construct_default();

    kth_input_list_mut_t inputs = kth_domain_chain_input_list_construct_default();
    for (uint8_t index = 0; index < 2; ++index) {
        kth_hash_t previous;
        memset(previous.hash, 0x11 * (index + 1), sizeof(previous.hash));
        kth_output_point_mut_t point = kth_domain_chain_output_point_construct_from_hash_index(&previous, index);
        kth_output_mut_t spent = kth_domain_chain_output_construct(5000 + index, data_script, NULL);
        kth_domain_chain_output_point_set_cached_output(point, spent);
        kth_input_mut_t input = kth_domain_chain_input_construct(point, empty_script, 0xffffffff);
        kth_domain_chain_input_list_push_back(inputs, input);
        kth_domain_chain_input_destruct(input);
        kth_domain_chain_output_destruct(spent);
        kth_domain_chain_output_point_destruct(point);
    }

    kth_output_list_mut_t outputs = kth_domain_chain_output_list_construct_default();
    for (uint8_t index = 0; index < 2; ++index) {
        kth_output_mut_t output = kth_domain_chain_output_construct(100 + index, data_script, NULL);
        kth_domain_chain_output_list_push_back(outputs, output);
        kth_domain_chain_output_destruct(output);
    }

    kth_transaction_mut_t tx = kth_domain_chain_transaction_construct(2, 0, inputs, outputs);
    REQUIRE(tx != NULL);
    // The transaction kept, with each input, the output it spends.
    kth_input_list_const_t const kept = kth_domain_chain_transaction_inputs(tx);
    for (kth_size_t index = 0; index < 2; ++index) {
        kth_output_point_const_t const point =
            kth_domain_chain_input_previous_output(kth_domain_chain_input_list_nth(kept, index));
        REQUIRE(kth_domain_chain_output_is_valid(kth_domain_chain_output_point_cached_output(point)) != 0);
    }
    kth_domain_chain_output_list_destruct(outputs);
    kth_domain_chain_input_list_destruct(inputs);
    kth_domain_chain_script_destruct(empty_script);
    kth_domain_chain_script_destruct(data_script);
    return tx;
}

static kth_script_mut_t make_script_code(void) {
    uint8_t const raw[1] = { 0x6a };
    kth_script_mut_t script = NULL;
    REQUIRE(kth_domain_chain_script_construct_from_data(raw, 1, 0, &script) == kth_ec_success);
    REQUIRE(script != NULL);
    return script;
}

static int is_zero(kth_hash_t hash) {
    for (kth_size_t i = 0; i < sizeof(hash.hash); ++i) {
        if (hash.hash[i] != 0) return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

TEST_CASE("C-API SighashCache - is created for a transaction and names it", "[C-API SighashCache]") {
    kth_transaction_mut_t tx = make_transaction();
    kth_sighash_cache_mut_t cache = kth_domain_chain_sighash_cache_construct(tx);
    REQUIRE(cache != NULL);
    REQUIRE(kth_domain_chain_sighash_cache_tx(cache) == tx);
    kth_domain_chain_sighash_cache_destruct(cache);
    kth_domain_chain_transaction_destruct(tx);
}

TEST_CASE("C-API SighashCache - destruct of null is a no-op", "[C-API SighashCache]") {
    kth_domain_chain_sighash_cache_destruct(NULL);
}

TEST_CASE("C-API SighashCache - keeps the hashes of the transaction", "[C-API SighashCache]") {
    kth_transaction_mut_t tx = make_transaction();
    kth_sighash_cache_mut_t cache = kth_domain_chain_sighash_cache_construct(tx);

    kth_hash_t const inpoints = kth_domain_chain_sighash_cache_inpoints_hash(cache);
    kth_hash_t const sequences = kth_domain_chain_sighash_cache_sequences_hash(cache);
    kth_hash_t const outputs = kth_domain_chain_sighash_cache_outputs_hash(cache);
    REQUIRE( ! is_zero(inpoints));
    REQUIRE( ! is_zero(sequences));
    REQUIRE( ! is_zero(outputs));
    REQUIRE(memcmp(inpoints.hash, outputs.hash, sizeof(inpoints.hash)) != 0);

    // Asking again answers from the cache.
    kth_hash_t const again = kth_domain_chain_sighash_cache_inpoints_hash(cache);
    REQUIRE(memcmp(inpoints.hash, again.hash, sizeof(inpoints.hash)) == 0);

    kth_domain_chain_sighash_cache_destruct(cache);
    kth_domain_chain_transaction_destruct(tx);
}

// ---------------------------------------------------------------------------
// Signature hash with a cache
// ---------------------------------------------------------------------------

TEST_CASE("C-API SighashCache - the signature hash is the same with and without a cache",
          "[C-API SighashCache]") {
    kth_transaction_mut_t tx = make_transaction();
    kth_script_mut_t script_code = make_script_code();
    kth_sighash_cache_mut_t cache = kth_domain_chain_sighash_cache_construct(tx);
    kth_script_flags_t const flags = kth_script_flags_bch_sighash_forkid;

    for (uint32_t input = 0; input < 2; ++input) {
        kth_size_t alone_size = 0;
        kth_size_t cached_size = 0;
        kth_size_t null_size = 0;
        kth_hash_t const alone = kth_domain_chain_script_generate_signature_hash(
            tx, input, script_code, kSighashAllForkId, flags, 5000 + input, &alone_size);
        kth_hash_t const cached = kth_domain_chain_script_generate_signature_hash_with_cache(
            tx, input, script_code, kSighashAllForkId, flags, 5000 + input, cache, &cached_size);
        // A null cache is valid: the hashes are computed for this call alone.
        kth_hash_t const without = kth_domain_chain_script_generate_signature_hash_with_cache(
            tx, input, script_code, kSighashAllForkId, flags, 5000 + input, NULL, &null_size);

        REQUIRE( ! is_zero(alone));
        REQUIRE(memcmp(alone.hash, cached.hash, sizeof(alone.hash)) == 0);
        REQUIRE(memcmp(alone.hash, without.hash, sizeof(alone.hash)) == 0);
        REQUIRE(alone_size == cached_size);
        REQUIRE(alone_size == null_size);
    }

    kth_domain_chain_sighash_cache_destruct(cache);
    kth_domain_chain_script_destruct(script_code);
    kth_domain_chain_transaction_destruct(tx);
}

TEST_CASE("C-API SighashCache - check_signature answers the same with and without a cache",
          "[C-API SighashCache]") {
    kth_transaction_mut_t tx = make_transaction();
    kth_script_mut_t script_code = make_script_code();
    kth_sighash_cache_mut_t cache = kth_domain_chain_sighash_cache_construct(tx);
    kth_script_flags_t const flags = kth_script_flags_bch_sighash_forkid;

    kth_longhash_t signature;
    memset(&signature, 0x01, sizeof(signature));
    uint8_t public_key[33];
    memset(public_key, 0x02, sizeof(public_key));

    kth_size_t alone_size = 0;
    kth_size_t cached_size = 0;
    kth_size_t null_size = 0;
    kth_bool_t const alone = kth_domain_chain_script_check_signature(
        &signature, kSighashAllForkId, public_key, sizeof(public_key), script_code, tx, 0, flags, 5000, &alone_size);
    kth_bool_t const cached = kth_domain_chain_script_check_signature_with_cache(
        &signature, kSighashAllForkId, public_key, sizeof(public_key), script_code, tx, 0, flags, 5000, cache, &cached_size);
    kth_bool_t const without = kth_domain_chain_script_check_signature_with_cache(
        &signature, kSighashAllForkId, public_key, sizeof(public_key), script_code, tx, 0, flags, 5000, NULL, &null_size);

    REQUIRE(alone == cached);
    REQUIRE(alone == without);
    REQUIRE(alone_size != 0);
    REQUIRE(alone_size == cached_size);
    REQUIRE(alone_size == null_size);

    kth_domain_chain_sighash_cache_destruct(cache);
    kth_domain_chain_script_destruct(script_code);
    kth_domain_chain_transaction_destruct(tx);
}

TEST_CASE("C-API SighashCache - a program takes a cache and gives it up", "[C-API SighashCache]") {
    kth_transaction_mut_t tx = make_transaction();
    kth_sighash_cache_mut_t cache = kth_domain_chain_sighash_cache_construct(tx);
    kth_program_mut_t program = kth_vm_program_construct_default();

    kth_vm_program_set_sighash_cache(program, cache);
    kth_vm_program_set_sighash_cache(program, NULL);

    kth_vm_program_destruct(program);
    kth_domain_chain_sighash_cache_destruct(cache);
    kth_domain_chain_transaction_destruct(tx);
}

// ---------------------------------------------------------------------------
// Preconditions
// ---------------------------------------------------------------------------

TEST_CASE("C-API SighashCache - construct null transaction aborts", "[C-API SighashCache][precondition]") {
    KTH_EXPECT_ABORT(kth_domain_chain_sighash_cache_construct(NULL));
}

TEST_CASE("C-API SighashCache - hashes of a null cache abort", "[C-API SighashCache][precondition]") {
    KTH_EXPECT_ABORT(kth_domain_chain_sighash_cache_inpoints_hash(NULL));
    KTH_EXPECT_ABORT(kth_domain_chain_sighash_cache_sequences_hash(NULL));
    KTH_EXPECT_ABORT(kth_domain_chain_sighash_cache_outputs_hash(NULL));
    KTH_EXPECT_ABORT(kth_domain_chain_sighash_cache_utxos_hash(NULL));
    KTH_EXPECT_ABORT(kth_domain_chain_sighash_cache_tx(NULL));
}

TEST_CASE("C-API SighashCache - signature hash with a cache checks its other arguments",
          "[C-API SighashCache][precondition]") {
    kth_transaction_mut_t tx = make_transaction();
    kth_script_mut_t script_code = make_script_code();
    kth_size_t out_size = 0;
    KTH_EXPECT_ABORT(kth_domain_chain_script_generate_signature_hash_with_cache(
        NULL, 0, script_code, kSighashAllForkId, 0, 0, NULL, &out_size));
    KTH_EXPECT_ABORT(kth_domain_chain_script_generate_signature_hash_with_cache(
        tx, 0, script_code, kSighashAllForkId, 0, 0, NULL, NULL));
    kth_domain_chain_script_destruct(script_code);
    kth_domain_chain_transaction_destruct(tx);
}
