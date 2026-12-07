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
#include <kth/capi/domain/chain/transaction.h>
#include <kth/capi/error.h>
#include <kth/capi/domain/chain/point.h>
#include <kth/capi/hash.h>
#include <kth/capi/primitives.h>
#include <kth/capi/vm/number.h>
#include <kth/capi/vm/program.h>

#include "../test_helpers.hpp"

// ---------------------------------------------------------------------------
// Fixtures
// ---------------------------------------------------------------------------

static kth_hash_t const kHash = {{
    0x6f, 0xe2, 0x8c, 0x0a, 0xb6, 0xf1, 0xb3, 0x72,
    0xc1, 0xa6, 0xa2, 0x46, 0xae, 0x63, 0xf7, 0x4f,
    0x93, 0x1e, 0x83, 0x65, 0xe1, 0x5a, 0x08, 0x9c,
    0x68, 0xd6, 0x19, 0x00, 0x00, 0x00, 0x00, 0x00
}};

static kth_hash_t const kAllOnes = {{
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
}};

// ---------------------------------------------------------------------------
// Constructors
// ---------------------------------------------------------------------------

// output_point is valid-by-construction (no `is_valid`); the default
// ctor still exists for ABI continuity but it produces a zeroed-but-valid
// point. Tests only assert structural fields (hash + index).

TEST_CASE("C-API OutputPoint - default construct yields zeroed point", "[C-API OutputPoint]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_default();
    REQUIRE(op != NULL);
    kth_domain_chain_output_point_destruct(op);
}

TEST_CASE("C-API OutputPoint - construct from hash and index", "[C-API OutputPoint]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kHash, 1234u);
    REQUIRE(kth_domain_chain_output_point_index(op) == 1234u);
    REQUIRE(kth_hash_equal(kth_domain_chain_output_point_hash(op), kHash) != 0);
    kth_domain_chain_output_point_destruct(op);
}

TEST_CASE("C-API OutputPoint - construct from point preserves fields", "[C-API OutputPoint]") {
    kth_point_mut_t pt = kth_domain_chain_point_construct(&kHash, 42u);
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_point(pt);

    REQUIRE(kth_domain_chain_output_point_index(op) == 42u);
    REQUIRE(kth_hash_equal(kth_domain_chain_output_point_hash(op), kHash) != 0);

    kth_domain_chain_output_point_destruct(op);
    kth_domain_chain_point_destruct(pt);
}

// ---------------------------------------------------------------------------
// from_data / to_data round-trip
// ---------------------------------------------------------------------------

TEST_CASE("C-API OutputPoint - from_data insufficient bytes fails", "[C-API OutputPoint]") {
    uint8_t data[10];
    memset(data, 0, sizeof(data));
    kth_output_point_mut_t out = NULL;
    kth_error_code_t ec = kth_domain_chain_output_point_construct_from_data(data, 10, 1, &out);
    REQUIRE(ec != kth_ec_success);
    REQUIRE(out == NULL);
}

TEST_CASE("C-API OutputPoint - to_data / from_data roundtrip", "[C-API OutputPoint]") {
    kth_output_point_mut_t expected =
        kth_domain_chain_output_point_construct_from_hash_index(&kHash, 53213u);

    kth_size_t size = 0;
    uint8_t* raw = kth_domain_chain_output_point_to_data(expected, 1, &size);
    REQUIRE(size == 36u);
    REQUIRE(raw != NULL);

    // The factory we just exposed wraps point::from_data through the
    // output_point(point const&) conversion ctor, so the resulting handle
    // is genuinely an output_point and the round-trip preserves the wire
    // bytes (the layout matches because output_point has no extra wire
    // members on top of point).
    kth_output_point_mut_t parsed = NULL;
    kth_error_code_t ec = kth_domain_chain_output_point_construct_from_data(raw, size, 1, &parsed);
    REQUIRE(ec == kth_ec_success);
    REQUIRE(parsed != NULL);

    REQUIRE(kth_domain_chain_output_point_index(parsed) == 53213u);
    REQUIRE(kth_hash_equal(kth_domain_chain_output_point_hash(parsed), kHash) != 0);

    kth_core_destruct_array(raw);
    kth_domain_chain_output_point_destruct(parsed);
    kth_domain_chain_output_point_destruct(expected);
}

TEST_CASE("C-API OutputPoint - construct_from_data NULL data with zero size returns error",
          "[C-API OutputPoint]") {
    // (NULL, 0) is a valid empty input — no abort. The parser will fail
    // because zero bytes are insufficient, but it must do so gracefully.
    kth_output_point_mut_t out = NULL;
    kth_error_code_t ec =
        kth_domain_chain_output_point_construct_from_data(NULL, 0, 1, &out);
    REQUIRE(ec != kth_ec_success);
    REQUIRE(out == NULL);
}

// ---------------------------------------------------------------------------
// Serialization
// ---------------------------------------------------------------------------

TEST_CASE("C-API OutputPoint - serialized_size is fixed 36", "[C-API OutputPoint]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kHash, 7u);
    REQUIRE(kth_domain_chain_output_point_serialized_size(op, 1) == 36u);
    kth_domain_chain_output_point_destruct(op);
}

TEST_CASE("C-API OutputPoint - to_data fixed-size payload", "[C-API OutputPoint]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kHash, 7u);

    kth_size_t size = 0;
    uint8_t* raw = kth_domain_chain_output_point_to_data(op, 1, &size);
    REQUIRE(raw != NULL);
    REQUIRE(size == 36u);

    // Last 4 bytes are the index in little-endian.
    REQUIRE(raw[32] == 0x07);
    REQUIRE(raw[33] == 0x00);
    REQUIRE(raw[34] == 0x00);
    REQUIRE(raw[35] == 0x00);

    kth_core_destruct_array(raw);
    kth_domain_chain_output_point_destruct(op);
}

// ---------------------------------------------------------------------------
// Getters
// ---------------------------------------------------------------------------

TEST_CASE("C-API OutputPoint - construct exposes hash", "[C-API OutputPoint]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kHash, 0u);
    REQUIRE(kth_hash_equal(kth_domain_chain_output_point_hash(op), kHash) != 0);
    kth_domain_chain_output_point_destruct(op);
}

TEST_CASE("C-API OutputPoint - construct exposes index", "[C-API OutputPoint]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kHash, 9999u);
    REQUIRE(kth_domain_chain_output_point_index(op) == 9999u);
    kth_domain_chain_output_point_destruct(op);
}

// ---------------------------------------------------------------------------
// Copy / equals
// ---------------------------------------------------------------------------

TEST_CASE("C-API OutputPoint - copy preserves fields", "[C-API OutputPoint]") {
    kth_output_point_mut_t original = kth_domain_chain_output_point_construct_from_hash_index(&kHash, 524342u);
    kth_output_point_mut_t copy = kth_domain_chain_output_point_copy(original);

    REQUIRE(kth_domain_chain_output_point_equals(original, copy) != 0);
    REQUIRE(kth_domain_chain_output_point_index(copy) == 524342u);

    kth_domain_chain_output_point_destruct(copy);
    kth_domain_chain_output_point_destruct(original);
}

TEST_CASE("C-API OutputPoint - equals duplicates", "[C-API OutputPoint]") {
    kth_output_point_mut_t a = kth_domain_chain_output_point_construct_from_hash_index(&kHash, 524342u);
    kth_output_point_mut_t b = kth_domain_chain_output_point_construct_from_hash_index(&kHash, 524342u);
    kth_output_point_mut_t c = kth_domain_chain_output_point_construct_default();

    REQUIRE(kth_domain_chain_output_point_equals(a, b) != 0);
    REQUIRE(kth_domain_chain_output_point_equals(a, c) == 0);

    kth_domain_chain_output_point_destruct(a);
    kth_domain_chain_output_point_destruct(b);
    kth_domain_chain_output_point_destruct(c);
}

// ---------------------------------------------------------------------------
// Checksum
// ---------------------------------------------------------------------------

TEST_CASE("C-API OutputPoint - checksum all ones", "[C-API OutputPoint]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kAllOnes, 0xffffffffu);
    REQUIRE(kth_domain_chain_output_point_checksum(op) == 0xffffffffffffffffull);
    kth_domain_chain_output_point_destruct(op);
}

TEST_CASE("C-API OutputPoint - checksum all zeros", "[C-API OutputPoint]") {
    kth_hash_t zero;
    memset(zero.hash, 0, sizeof(zero.hash));
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&zero, 0u);
    REQUIRE(kth_domain_chain_output_point_checksum(op) == 0ull);
    kth_domain_chain_output_point_destruct(op);
}

// ---------------------------------------------------------------------------
// Static utilities
// ---------------------------------------------------------------------------

TEST_CASE("C-API OutputPoint - satoshi_fixed_size is 36", "[C-API OutputPoint]") {
    REQUIRE(kth_domain_chain_output_point_satoshi_fixed_size() == 36u);
}

TEST_CASE("C-API OutputPoint - null factory returns is_null",
          "[C-API OutputPoint]") {
    // `output_point::null()` shadows the inherited `point::null()` so
    // the generated wrapper hands back an `output_point` handle, not
    // a sliced `point`. The sentinel itself is the coinbase marker:
    // a 32-byte null_hash paired with the null-index sentinel
    // (`max_uint32`). Pin both halves so a future regression that
    // preserves only one can't sneak through.
    kth_output_point_mut_t op = kth_domain_chain_output_point_null();
    REQUIRE(op != NULL);
    REQUIRE(kth_domain_chain_output_point_is_null(op) != 0);
    REQUIRE(kth_domain_chain_output_point_index(op) == 0xffffffffu);
    REQUIRE(kth_hash_is_null(kth_domain_chain_output_point_hash(op)) != 0);
    kth_domain_chain_output_point_destruct(op);
}

// ---------------------------------------------------------------------------
// Preconditions (death tests via fork)
// ---------------------------------------------------------------------------

TEST_CASE("C-API OutputPoint - construct_from_data null data with non-zero size aborts",
          "[C-API OutputPoint][precondition]") {
    KTH_EXPECT_ABORT({
        kth_output_point_mut_t out = NULL;
        kth_domain_chain_output_point_construct_from_data(NULL, 1, 1, &out);
    });
}

TEST_CASE("C-API OutputPoint - construct_from_data null out aborts",
          "[C-API OutputPoint][precondition]") {
    uint8_t data[10];
    memset(data, 0, sizeof(data));
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_construct_from_data(data, 10, 1, NULL));
}

// Both `kth_domain_chain_output_point_construct_from_hash_index` (safe, takes
// `kth_hash_t const*`) and its `_unsafe` companion (takes raw
// `uint8_t const*`) enforce the same runtime precondition that the hash
// pointer is non-null.
TEST_CASE("C-API OutputPoint - construct_from_hash_index null hash aborts",
          "[C-API OutputPoint][precondition]") {
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_construct_from_hash_index(NULL, 0));
}

TEST_CASE("C-API OutputPoint - construct_from_hash_index_unsafe null hash aborts",
          "[C-API OutputPoint][precondition]") {
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_construct_from_hash_index_unsafe(NULL, 0));
}

TEST_CASE("C-API OutputPoint - construct from null point aborts",
          "[C-API OutputPoint][precondition]") {
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_construct_from_point(NULL));
}

TEST_CASE("C-API OutputPoint - to_data null out_size aborts",
          "[C-API OutputPoint][precondition]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_default();
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_to_data(op, 1, NULL));
    kth_domain_chain_output_point_destruct(op);
}

TEST_CASE("C-API OutputPoint - copy null self aborts",
          "[C-API OutputPoint][precondition]") {
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_copy(NULL));
}


TEST_CASE("C-API OutputPoint - equals null self aborts",
          "[C-API OutputPoint][precondition]") {
    kth_output_point_mut_t other = kth_domain_chain_output_point_construct_default();
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_equals(NULL, other));
    kth_domain_chain_output_point_destruct(other);
}

// ---------------------------------------------------------------------------
// The cached output: the output the point refers to
// ---------------------------------------------------------------------------

static uint64_t const kSpentValue = 20000;
static uint32_t const kSpentIndex = 3;

// `OP_0 OP_UTXOVALUE`: the value of the output that input 0 spends.
static uint8_t const kUtxoValueOfInputZero[2] = { 0x00, 0xc6 };

static kth_script_mut_t script_from(uint8_t const* data, kth_size_t n) {
    kth_script_mut_t script = NULL;
    REQUIRE(kth_domain_chain_script_construct_from_data(data, n, 0, &script) == kth_ec_success);
    return script;
}

// The upgrade that has the introspection opcodes exists for BCH only.
#if defined(KTH_CURRENCY_BCH)
// Runs `OP_0 OP_UTXOVALUE` in a transaction whose only input spends
// `previous_output`, and reports whether the number it leaves is `expected`.
static int utxo_value_is(kth_output_point_const_t previous_output, int64_t expected) {
    kth_script_mut_t empty = script_from(NULL, 0);
    kth_input_mut_t input = kth_domain_chain_input_construct(previous_output, empty, 0);
    kth_input_list_mut_t inputs = kth_domain_chain_input_list_construct_default();
    kth_domain_chain_input_list_push_back(inputs, input);
    kth_output_list_mut_t outputs = kth_domain_chain_output_list_construct_default();
    kth_transaction_mut_t tx = kth_domain_chain_transaction_construct(2, 0, inputs, outputs);

    kth_script_mut_t script = script_from(kUtxoValueOfInputZero, sizeof(kUtxoValueOfInputZero));
    kth_program_mut_t program = kth_vm_program_construct_from_script_transaction_input_index_flags_value(
        script, tx, 0, kth_upgrade_bch_leibniz, 0);
    REQUIRE(kth_vm_program_evaluate_simple(program) == kth_ec_success);

    kth_number_mut_t top = NULL;
    REQUIRE(kth_vm_program_top_number(program, 8, &top) == kth_ec_success);
    int const same = kth_vm_number_greater_or_equal(top, expected) != 0
                  && kth_vm_number_less_or_equal(top, expected) != 0;

    kth_vm_number_destruct(top);
    kth_vm_program_destruct(program);
    kth_domain_chain_script_destruct(script);
    kth_domain_chain_transaction_destruct(tx);
    kth_domain_chain_output_list_destruct(outputs);
    kth_domain_chain_input_list_destruct(inputs);
    kth_domain_chain_input_destruct(input);
    kth_domain_chain_script_destruct(empty);
    return same;
}

#endif // defined(KTH_CURRENCY_BCH)

TEST_CASE("C-API OutputPoint - the cached output is not valid until it is set",
          "[C-API OutputPoint][cached_output]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kHash, kSpentIndex);
    REQUIRE(kth_domain_chain_output_is_valid(kth_domain_chain_output_point_cached_output(op)) == 0);
    kth_domain_chain_output_point_destruct(op);
}

TEST_CASE("C-API OutputPoint - set_cached_output keeps a copy of the output",
          "[C-API OutputPoint][cached_output]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kHash, kSpentIndex);
    kth_script_mut_t script = script_from(kUtxoValueOfInputZero, sizeof(kUtxoValueOfInputZero));
    kth_output_mut_t output = kth_domain_chain_output_construct(kSpentValue, script, NULL);

    kth_domain_chain_output_point_set_cached_output(op, output);
    // The point holds its own copy: the caller's output can go.
    kth_domain_chain_output_destruct(output);
    kth_domain_chain_script_destruct(script);

    kth_output_const_t cached = kth_domain_chain_output_point_cached_output(op);
    REQUIRE(kth_domain_chain_output_is_valid(cached) != 0);
    REQUIRE(kth_domain_chain_output_value(cached) == kSpentValue);
    REQUIRE(kth_domain_chain_script_serialized_size(kth_domain_chain_output_script(cached), 0)
            == sizeof(kUtxoValueOfInputZero));

    // It is no part of the identity of the point, and a copy carries it.
    kth_output_point_mut_t plain = kth_domain_chain_output_point_construct_from_hash_index(&kHash, kSpentIndex);
    REQUIRE(kth_domain_chain_output_point_equals(op, plain) != 0);
    kth_output_point_mut_t copy = kth_domain_chain_output_point_copy(op);
    REQUIRE(kth_domain_chain_output_value(kth_domain_chain_output_point_cached_output(copy)) == kSpentValue);

    kth_domain_chain_output_point_destruct(copy);
    kth_domain_chain_output_point_destruct(plain);
    kth_domain_chain_output_point_destruct(op);
}

#if defined(KTH_CURRENCY_BCH)
TEST_CASE("C-API OutputPoint - a script reads the value of the cached output",
          "[C-API OutputPoint][cached_output]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_from_hash_index(&kHash, kSpentIndex);

    // Nothing set: the script sees the value of an output that is not there.
    REQUIRE(utxo_value_is(op, -1));

    kth_script_mut_t script = script_from(NULL, 0);
    kth_output_mut_t output = kth_domain_chain_output_construct(kSpentValue, script, NULL);
    kth_domain_chain_output_point_set_cached_output(op, output);
    REQUIRE(utxo_value_is(op, int64_t(kSpentValue)));

    kth_domain_chain_output_destruct(output);
    kth_domain_chain_script_destruct(script);
    kth_domain_chain_output_point_destruct(op);
}

#endif // defined(KTH_CURRENCY_BCH)

TEST_CASE("C-API OutputPoint - cached_output null self aborts",
          "[C-API OutputPoint][precondition]") {
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_cached_output(NULL));
}

TEST_CASE("C-API OutputPoint - set_cached_output null arguments abort",
          "[C-API OutputPoint][precondition]") {
    kth_output_point_mut_t op = kth_domain_chain_output_point_construct_default();
    kth_output_mut_t output = kth_domain_chain_output_construct_default();
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_set_cached_output(NULL, output));
    KTH_EXPECT_ABORT(kth_domain_chain_output_point_set_cached_output(op, NULL));
    kth_domain_chain_output_destruct(output);
    kth_domain_chain_output_point_destruct(op);
}
