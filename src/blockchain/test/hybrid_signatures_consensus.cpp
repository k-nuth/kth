// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The signatures of two schemes at once (CHIP-2026-06) as the consensus
// library validates them: the path a node built with the option `consensus`
// takes for every script. The cases and their verdicts are those of the
// reference implementation of the CHIP, the same the native interpreter is
// held to.

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include <kth/blockchain/validate/validate_input.hpp>
#include <kth/domain.hpp>
#include <kth/domain/machine/signature_schemes.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/utility/data.hpp>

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

// One signature with a compound key: one check for secp256k1 and 32 for
// SLH-DSA-SHA2-128s.
constexpr size_t hybrid_sig_checks = 33;

data_chunk bytes_of(std::string_view hex) {
    auto decoded = decode_base16(hex);
    REQUIRE(decoded.has_value());
    return std::move(*decoded);
}

chain::transaction transaction_of(std::string_view hex) {
    auto const data = bytes_of(hex);
    byte_reader reader(data);
    auto tx = chain::transaction::from_data(reader, true);
    REQUIRE(tx.has_value());
    return std::move(*tx);
}

// `tx` with `input_script` as the unlocking script of its input 0, and the
// output that input spends attached to it.
chain::transaction spend_of(chain::transaction const& tx, chain::script const& input_script, chain::script const& prevout_script, uint64_t value) {
    auto ins = tx.inputs();
    ins[0].set_script(input_script);
    auto outs = tx.outputs();
    chain::transaction spend(tx.version(), tx.locktime(), std::move(ins), std::move(outs));
    spend.inputs()[0].previous_output().validation.cache = chain::output(value, prevout_script, std::nullopt);
    return spend;
}

// The verdict of the consensus library and the one of the native interpreter.
struct verdicts {
    std::pair<code, size_t> library;
    std::pair<code, size_t> native;
};

verdicts run(chain::transaction const& tx, chain::script const& input_script, chain::script const& prevout_script, script_flags_t flags, uint64_t value) {
    auto const spend = spend_of(tx, input_script, prevout_script, value);
    return {
        blockchain::validate_input::verify_script(spend, 0, flags),
        chain::verify_with_sigchecks(spend, 0, flags, input_script, prevout_script, value),
    };
}

} // namespace

TEST_CASE("hybrid signatures: the consensus library gives the verdicts of the reference implementation", "[hybrid_signatures][consensus]") {
    auto const tx = transaction_of(reference_vectors_tx_hex);

    size_t valid = 0;
    size_t invalid = 0;
    size_t with_compound_key = 0;
    size_t malformed_compound = 0;
    for (auto const& vector : reference_vectors) {
        chain::script const input_script(bytes_of(vector.script_sig), false);
        chain::script const prevout_script(bytes_of(vector.script_pubkey), false);
        auto const flags = vector.active ? rules_on : rules_off;

        auto const [library, native] = run(tx, input_script, prevout_script, flags, reference_vectors_amount);
        INFO(vector.name << " (reference: " << vector.reference_error << ", library: " << library.first.message() << ")");
        CHECK((library.first == error::success) == vector.ok);
        if (vector.ok && library.first == error::success) {
            CHECK(library.second == vector.sig_checks);
        }

        // The two validators of this node agree on every case.
        CHECK((library.first == error::success) == (native.first == error::success));
        if (library.first == error::success && native.first == error::success) {
            CHECK(library.second == native.second);
        }

        // The error the CHIP adds reaches the node as the native one does.
        if (std::string_view(vector.reference_error) == "Malformed compound signature") {
            CHECK(library.first == error::sig_compound);
            CHECK(native.first == error::sig_compound);
            ++malformed_compound;
        }

        ++(vector.ok ? valid : invalid);
        with_compound_key += vector.sig_checks >= hybrid_sig_checks ? 1 : 0;
    }
    // Every case of the file, and enough of each kind to mean something.
    REQUIRE(valid == 21);
    REQUIRE(invalid == 105);
    REQUIRE(with_compound_key == 17);
    REQUIRE(malformed_compound == 19);
}

TEST_CASE("hybrid signatures: the consensus library verifies a spend mined on the PQ-Tempnet", "[hybrid_signatures][consensus]") {
    auto const tx = transaction_of(tempnet_hybrid_tx_hex);
    REQUIRE(encode_hash(tx.hash()) == "baac3bbbcdb4cb07e1a96cbb8f090927aca9ba5ec94fb03e38f3fe4550894c04");
    REQUIRE(tx.inputs().size() == 1);

    chain::script const prevout(bytes_of(tempnet_hybrid_prevout_script_hex), false);
    auto const& input_script = tx.inputs()[0].script();
    auto const unlocking = kth::to_data_chunk(input_script, false);

    SECTION("as mined") {
        auto const [library, native] = run(tx, input_script, prevout, rules_on, tempnet_hybrid_prevout_value);
        REQUIRE(library.first == error::success);
        REQUIRE(library.second == hybrid_sig_checks);
        REQUIRE(native.first == error::success);
        REQUIRE(native.second == hybrid_sig_checks);
    }

    SECTION("with the rules off it is no signature and no key") {
        auto const [library, native] = run(tx, input_script, prevout, rules_off, tempnet_hybrid_prevout_value);
        CHECK(library.first != error::success);
        CHECK(native.first != error::success);
    }

    SECTION("another amount is another message") {
        auto const [library, native] = run(tx, input_script, prevout, rules_on, tempnet_hybrid_prevout_value + 1);
        CHECK(library.first != error::success);
        CHECK(native.first != error::success);
    }

    SECTION("one bit of either leg changed") {
        // The push of the compound signature opens the script: three bytes of
        // push, the byte of the form, the 64 bytes of the secp256k1 leg and
        // then the SLH-DSA-SHA2-128s one.
        REQUIRE(unlocking.size() > 3 + 1 + 64 + slhdsa128s_signature_size);
        for (size_t const byte : {size_t(3 + 1 + 10), size_t(3 + 1 + 64 + 10), size_t(3 + 1 + 64 + slhdsa128s_signature_size - 1)}) {
            CAPTURE(byte);
            auto changed = unlocking;
            changed[byte] ^= 0x01;
            chain::script const script(changed, false);
            auto const [library, native] = run(tx, script, prevout, rules_on, tempnet_hybrid_prevout_value);
            CHECK(library.first != error::success);
            CHECK(native.first != error::success);
        }
    }
}
