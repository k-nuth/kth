// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <utility>

#include <test_helpers.hpp>

#include <kth/domain/chain/script.hpp>
#include <kth/domain/chain/transaction.hpp>
#include <kth/domain/machine/script_flags.hpp>
#include <kth/domain/machine/signature_schemes.hpp>
#include <kth/infrastructure/error.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/infrastructure/utility/data.hpp>

#if defined(KTH_SIGVERIFY_TURBO_BATCH)
#include <secp256k1_turbo/deferred.hpp>
#include <secp256k1_turbo/gpu_slhdsa128s.hpp>
#endif

using namespace kth;
using namespace kth::domain;
using namespace kth::domain::machine;

namespace {

struct reference_vector {
    char const* name;
    // Whether the rules of the CHIP are on.
    bool active;
    char const* script_sig;
    char const* script_pubkey;
    bool ok;
    // The error of the reference implementation, in its own words.
    char const* reference_error;
    size_t sig_checks;
};

#include "hybrid_signatures_reference_vectors.ipp"
#include "hybrid_signatures_tempnet_tx.ipp"

// The script rules of a chipnet block after the 2027 upgrade, and the same
// with the rules of CHIP-2026-06 on.
constexpr script_flags_t rules_off = script_flags::bip16_rule | script_flags::bip65_rule | script_flags::bip66_rule
    | script_flags::bip68_rule | script_flags::bip112_rule | script_flags::bip113_rule
    | to_flags(upgrade::bch_cantor);
constexpr script_flags_t rules_on = rules_off | script_flags::bch_hybrid_signatures;

constexpr uint8_t sighash_all_forkid = 0x41;

// One signature with a compound key: one check for secp256k1 and 32 for
// SLH-DSA-SHA2-128s.
constexpr size_t hybrid_sig_checks = 33;

data_chunk bytes_of(std::string_view hex) {
    auto decoded = decode_base16(hex);
    REQUIRE(decoded.has_value());
    return std::move(*decoded);
}

data_chunk concat(std::initializer_list<data_chunk> parts) {
    data_chunk out;
    for (auto const& part : parts) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

data_chunk with_bit_flipped(data_chunk data, size_t byte) {
    REQUIRE(byte < data.size());
    data[byte] ^= 0x01;
    return data;
}

chain::transaction transaction_of(std::string_view hex) {
    auto const data = bytes_of(hex);
    byte_reader reader(data);
    auto tx = chain::transaction::from_data(reader, true);
    REQUIRE(tx.has_value());
    return std::move(*tx);
}

// The bytes of a script that pushes one element.
data_chunk push_of(data_chunk const& data) {
    auto const size = data.size();
    REQUIRE(size > 75);
    REQUIRE(size <= 0xffff);
    data_chunk out;
    if (size <= 0xff) {
        out = {0x4c, uint8_t(size)};
    } else {
        out = {0x4d, uint8_t(size & 0xff), uint8_t(size >> 8)};
    }
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

// `tx` with the output its input 0 spends attached to that input, where the
// signature hash and the introspection opcodes read it.
chain::transaction with_spent_output(chain::transaction tx, chain::script const& prevout_script, uint64_t value) {
    tx.inputs()[0].previous_output().validation.cache = chain::output(value, prevout_script, std::nullopt);
    return tx;
}

// Verify input 0 of `tx` with `input_script` as its unlocking script. The
// script is put in the transaction too: the limits of a script run come from
// the size of the unlocking script the transaction carries.
std::pair<code, size_t> run(chain::transaction const& tx, chain::script const& input_script, chain::script const& prevout_script, script_flags_t flags, uint64_t value) {
    auto ins = tx.inputs();
    ins[0].set_script(input_script);
    auto outs = tx.outputs();
    auto const spend = with_spent_output(
        chain::transaction(tx.version(), tx.locktime(), std::move(ins), std::move(outs)), prevout_script, value);
    return chain::verify_with_sigchecks(spend, 0, flags, input_script, prevout_script, value);
}

// The error of this node for each error of the reference implementation.
error::error_code_t error_of(std::string_view reference_error) {
    struct pair {
        std::string_view reference;
        error::error_code_t here;
    };
    static constexpr pair pairs[] = {
        {"No error", error::success},
        {"Malformed compound signature", error::sig_compound},
        {"Non-canonical DER signature", error::invalid_signature_lax_encoding},
        {"Only Schnorr signatures allowed in this operation", error::sig_nonschnorr},
        {"Public key is neither compressed or uncompressed", error::pubkey_type},
        {"Script evaluated without error but finished with a false/empty top stack element", error::stack_false},
        {"Script failed an OP_CHECKDATASIGVERIFY operation", error::invalid_script},
        {"Script failed an OP_EQUALVERIFY operation", error::verify_failed},
        {"Signature hash type missing or not understood", error::sig_hashtype},
        {"Signature must be zero for failed CHECK(MULTI)SIG operation", error::sig_nullfail},
        {"Signature must use SIGHASH_FORKID", error::must_use_forkid},
        {"VM cost limit exceeded", error::op_cost_limit},
    };
    for (auto const& pair : pairs) {
        if (pair.reference == reference_error) {
            return pair.here;
        }
    }
    FAIL("no error here for the reference error: " << reference_error);
    return error::unknown;
}

} // namespace

TEST_CASE("hybrid signatures: verdicts match the reference implementation", "[hybrid_signatures]") {
    auto const tx = transaction_of(reference_vectors_tx_hex);

    size_t valid = 0;
    size_t invalid = 0;
    size_t with_compound_key = 0;
    for (auto const& vector : reference_vectors) {
        chain::script const input_script(bytes_of(vector.script_sig), false);
        chain::script const prevout_script(bytes_of(vector.script_pubkey), false);
        auto const flags = vector.active ? rules_on : rules_off;

        auto const [ec, sig_checks] = run(tx, input_script, prevout_script, flags, reference_vectors_amount);
        INFO(vector.name << " (reference: " << vector.reference_error << ", here: " << ec.message() << ")");
        CHECK((ec == error::success) == vector.ok);
        if (vector.ok && ec == error::success) {
            CHECK(sig_checks == vector.sig_checks);
        }

        // The error is the same one too. The bit-field form of
        // OP_CHECKMULTISIG is the exception: given a signature that is
        // neither a Schnorr one nor well formed, this node names the second
        // fault and the reference the first.
        auto const expected = error_of(vector.reference_error);
        if (expected == error::sig_nonschnorr) {
            CHECK((ec == error::sig_nonschnorr || ec == error::invalid_signature_lax_encoding));
        } else {
            CHECK(ec == expected);
        }

        ++(vector.ok ? valid : invalid);
        with_compound_key += vector.sig_checks >= hybrid_sig_checks ? 1 : 0;
    }
    // Every case of the file, and enough of each kind to mean something.
    REQUIRE(valid == 21);
    REQUIRE(invalid == 105);
    REQUIRE(with_compound_key == 17);
}

#if defined(KTH_SIGVERIFY_TURBO_BATCH)
TEST_CASE("hybrid signatures: deferred checks give the verdicts of inline verification", "[hybrid_signatures][deferred]") {
    // With a threshold the checks of the second scheme are collected whether
    // or not there is a device: without one the collection verifies them with
    // the verifier of this library. The script result with the checks
    // deferred, and then the collection, together equal the inline result.
    struct threshold {
        size_t before = secp256k1_turbo::gpu_slhdsa128s::min_batch();
        threshold() { secp256k1_turbo::gpu_slhdsa128s::set_min_batch(1); }
        ~threshold() { secp256k1_turbo::gpu_slhdsa128s::set_min_batch(before); }
    } const collecting;

    auto const tx = transaction_of(reference_vectors_tx_hex);
    size_t deferred_checks = 0;
    size_t refused_by_the_collection = 0;
    for (auto const& vector : reference_vectors) {
        chain::script const input_script(bytes_of(vector.script_sig), false);
        chain::script const prevout_script(bytes_of(vector.script_pubkey), false);
        auto const flags = vector.active ? rules_on : rules_off;

        auto const inline_ec = run(tx, input_script, prevout_script, flags, reference_vectors_amount).first;

        secp256k1_turbo::deferred::begin();
        auto const deferred_ec = run(tx, input_script, prevout_script, flags, reference_vectors_amount).first;
        auto const collected = secp256k1_turbo::deferred::end();

        INFO(vector.name << " (inline: " << inline_ec.message() << ", deferred: " << deferred_ec.message()
             << ", collection: " << collected.invalid << " invalid of " << collected.total << ")");
        auto const deferred_ok = deferred_ec == error::success && collected.invalid == 0;
        CHECK(deferred_ok == (inline_ec == error::success));
        CHECK(deferred_ok == vector.ok);
        deferred_checks += collected.total;
        refused_by_the_collection += deferred_ec == error::success && collected.invalid != 0 ? 1 : 0;
    }
    // Checks were deferred, and some verdicts were the collection's alone.
    REQUIRE(deferred_checks >= 2 * 17);
    REQUIRE(refused_by_the_collection > 0);
}

TEST_CASE("hybrid signatures: a deferred spend of the PQ-Tempnet puts both its signatures in the collection", "[hybrid_signatures][deferred]") {
    struct threshold {
        size_t before = secp256k1_turbo::gpu_slhdsa128s::min_batch();
        threshold() { secp256k1_turbo::gpu_slhdsa128s::set_min_batch(1); }
        ~threshold() { secp256k1_turbo::gpu_slhdsa128s::set_min_batch(before); }
    } const collecting;

    auto const tx = transaction_of(tempnet_hybrid_tx_hex);
    chain::script const prevout(bytes_of(tempnet_hybrid_prevout_script_hex), false);
    auto const& input_script = tx.inputs()[0].script();
    auto const spend = with_spent_output(tx, prevout, tempnet_hybrid_prevout_value);

    secp256k1_turbo::deferred::begin();
    auto const mined = chain::verify_with_sigchecks(spend, 0, rules_on, input_script, prevout, tempnet_hybrid_prevout_value);
    REQUIRE(mined.first == error::success);
    REQUIRE(secp256k1_turbo::deferred::pending() == 2);
    auto const collected = secp256k1_turbo::deferred::end();
    REQUIRE(collected.total == 2);
    REQUIRE(collected.invalid == 0);

    // Another amount is another signature hash: the script still ends well,
    // and the collection refuses both signatures.
    secp256k1_turbo::deferred::begin();
    auto const other = with_spent_output(tx, prevout, tempnet_hybrid_prevout_value + 1);
    auto const altered = chain::verify_with_sigchecks(other, 0, rules_on, input_script, prevout, tempnet_hybrid_prevout_value + 1);
    REQUIRE(altered.first == error::success);
    auto const refused = secp256k1_turbo::deferred::end();
    REQUIRE(refused.total == 2);
    REQUIRE(refused.invalid == 2);
}
#endif

TEST_CASE("hybrid signatures: a spend mined on the PQ-Tempnet verifies", "[hybrid_signatures]") {
    auto const tx = transaction_of(tempnet_hybrid_tx_hex);
    REQUIRE(encode_hash(tx.hash()) == "baac3bbbcdb4cb07e1a96cbb8f090927aca9ba5ec94fb03e38f3fe4550894c04");
    REQUIRE(tx.inputs().size() == 1);

    chain::script const prevout(bytes_of(tempnet_hybrid_prevout_script_hex), false);
    auto const& input_script = tx.inputs()[0].script();
    auto const& ops = input_script.operations();
    REQUIRE(ops.size() == 2);
    auto const signature = ops[0].data();
    auto const key = ops[1].data();
    REQUIRE(signature.size() == 1 + 64 + slhdsa128s_signature_size + 1);
    REQUIRE(parse_compound_key(key).has_value());
    REQUIRE(signature.back() == sighash_all_forkid);

    auto const verify_as = [&](data_chunk const& sig, script_flags_t flags, uint64_t value = tempnet_hybrid_prevout_value) {
        chain::script const unlocking(concat({push_of(sig), data_chunk{uint8_t(key.size())}, key}), false);
        return run(tx, unlocking, prevout, flags, value);
    };

    SECTION("as mined") {
        auto const spend = with_spent_output(tx, prevout, tempnet_hybrid_prevout_value);
        auto const mined = chain::verify_with_sigchecks(spend, 0, rules_on, input_script, prevout, tempnet_hybrid_prevout_value);
        REQUIRE(mined.first == error::success);
        REQUIRE(mined.second == hybrid_sig_checks);
        REQUIRE(verify_as(signature, rules_on).first == error::success);
    }

    SECTION("with the rules off it is no signature and no key") {
        REQUIRE(verify_as(signature, rules_off).first == error::invalid_signature_lax_encoding);
    }

    SECTION("another amount is another digest") {
        REQUIRE(verify_as(signature, rules_on, tempnet_hybrid_prevout_value + 1).first == error::sig_nullfail);
    }

    SECTION("either signature damaged") {
        // The Schnorr one is bytes 1 to 64, the SLH-DSA one what follows.
        for (auto const byte : {size_t(1), size_t(64), size_t(65), size_t(4000), signature.size() - 2}) {
            INFO("byte " << byte);
            REQUIRE(verify_as(with_bit_flipped(signature, byte), rules_on).first == error::sig_nullfail);
        }
    }

    SECTION("the signature hash type") {
        auto const with_type = [&](uint8_t type) {
            auto sig = signature;
            sig.back() = type;
            return sig;
        };
        // Not a defined one, one without the fork id, and one that signs
        // something else.
        REQUIRE(verify_as(with_type(0x40), rules_on).first == error::sig_hashtype);
        REQUIRE(verify_as(with_type(0x01), rules_on).first == error::must_use_forkid);
        REQUIRE(verify_as(with_type(0xc1), rules_on).first == error::sig_nullfail);
    }

    SECTION("a signature that is not one of each scheme") {
        data_chunk const type{sighash_all_forkid};
        data_chunk const both(signature.begin(), signature.end() - 1);
        // A byte short, a byte long, and a frame longer than it has to be.
        REQUIRE(verify_as(concat({data_chunk(both.begin(), both.end() - 1), type}), rules_on).first == error::sig_compound);
        REQUIRE(verify_as(concat({both, data_chunk{0x00}, type}), rules_on).first == error::sig_compound);
        REQUIRE(verify_as(concat({data_chunk{0x4c}, both, type}), rules_on).first == error::sig_compound);
    }
}
