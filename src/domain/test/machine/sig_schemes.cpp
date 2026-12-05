// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// CHIP-2026-06 "Post-Quantum and Hybrid Signatures": the registry and compound
// grammar, SLH-DSA-SHA2-128s verification, and the three check-signature
// opcodes with a compound (secp256k1 + SLH-DSA-SHA2-128s) key.

#include <test_helpers.hpp>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <utility>

#include <kth/domain/machine/sig_schemes.hpp>
#include <kth/domain/machine/slhdsa128s.hpp>

#if defined(KTH_CURRENCY_BCH)

// Test only: key generation and signing, which the node itself never does.
#include "../../src/machine/slhdsa/slh_dsa.h"

#include "sig_schemes_bchn_vectors.ipp"
#include "sig_schemes_tempnet_tx.ipp"

using namespace kth;
using namespace kth::domain;
using namespace kth::domain::machine;

namespace {

// The script rules of a chipnet block after the 2027 upgrade (cantor), and the
// same with CHIP-2026-06 active.
constexpr script_flags_t pre_flags = script_flags::bip16_rule | script_flags::bip65_rule | script_flags::bip66_rule
    | script_flags::bip68_rule | script_flags::bip112_rule | script_flags::bip113_rule
    | to_flags(upgrade::bch_cantor);
constexpr script_flags_t pq_flags = pre_flags | script_flags::bch_sig_schemes;

constexpr uint8_t sighash_all_forkid = 0x41;
constexpr uint64_t prevout_value = 5000;

// One hybrid signature: 1 (secp256k1) + 32 (SLH-DSA-SHA2-128s) sig checks.
constexpr size_t hybrid_sig_checks = 33;

byte_span span_of(data_chunk const& x) {
    return {x.data(), x.size()};
}

data_chunk from_hex(std::string_view hex) {
    auto const decoded = decode_base16(hex);
    REQUIRE(decoded.has_value());
    return *decoded;
}

data_chunk concat(std::initializer_list<data_chunk> parts) {
    data_chunk out;
    for (auto const& part : parts) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

data_chunk flipped(data_chunk data, size_t index) {
    REQUIRE(index < data.size());
    data[index] ^= 0x01;
    return data;
}

struct hybrid_key {
    ec_secret secret{};
    data_chunk secp_public;                 // 33 or 65 bytes
    std::array<uint8_t, 64> slh_secret{};
    data_chunk slh_public;                  // 0x08 || 32-byte native key
    data_chunk compound;                    // secp_public || slh_public
};

hybrid_key make_hybrid_key(uint8_t tag, bool compressed = true) {
    hybrid_key key;
    key.secret.fill(tag);
    if (compressed) {
        ec_compressed point;
        REQUIRE(secret_to_public(point, key.secret));
        key.secp_public.assign(point.begin(), point.end());
    } else {
        ec_uncompressed point;
        REQUIRE(secret_to_public(point, key.secret));
        key.secp_public.assign(point.begin(), point.end());
    }

    std::array<uint8_t, 16> sk_seed;
    std::array<uint8_t, 16> sk_prf;
    std::array<uint8_t, 16> pk_seed;
    sk_seed.fill(tag);
    sk_prf.fill(uint8_t(tag + 1));
    pk_seed.fill(uint8_t(tag + 2));
    std::array<uint8_t, 32> native{};
    slh_keygen_internal(key.slh_secret.data(), native.data(), sk_seed.data(), sk_prf.data(), pk_seed.data(), &slh_dsa_sha2_128s);

    key.slh_public.push_back(sig_schemes::slhdsa128s_type_byte);
    key.slh_public.insert(key.slh_public.end(), native.begin(), native.end());
    key.compound = concat({key.secp_public, key.slh_public});
    return key;
}

// The deterministic variant of FIPS 205 slh_sign, empty context.
data_chunk sign_slhdsa_leg(hybrid_key const& key, hash_digest const& digest) {
    data_chunk signature(sig_schemes::slhdsa128s_signature_size);
    auto const size = slh_sign(signature.data(), digest.data(), digest.size(), nullptr, 0,
        key.slh_secret.data(), nullptr, &slh_dsa_sha2_128s);
    REQUIRE(size == signature.size());
    return signature;
}

data_chunk sign_schnorr_leg(hybrid_key const& key, hash_digest const& digest) {
    ec_signature signature;
    REQUIRE(sign_schnorr(signature, key.secret, digest));
    return {signature.begin(), signature.end()};
}

data_chunk sign_ecdsa_leg(hybrid_key const& key, hash_digest const& digest) {
    ec_signature signature;
    REQUIRE(sign_ecdsa(signature, key.secret, digest));
    der_signature der;
    REQUIRE(encode_signature(der, signature));
    return der;
}

// push(secp256k1 leg) || SLH-DSA leg [|| sighash type]
data_chunk compound_signature(data_chunk const& secp_leg, data_chunk const& pq_leg, std::optional<uint8_t> sighash_type = std::nullopt) {
    REQUIRE(secp_leg.size() >= 1);
    REQUIRE(secp_leg.size() < 0x4c);
    data_chunk out;
    out.push_back(uint8_t(secp_leg.size()));
    out.insert(out.end(), secp_leg.begin(), secp_leg.end());
    out.insert(out.end(), pq_leg.begin(), pq_leg.end());
    if (sighash_type) {
        out.push_back(*sighash_type);
    }
    return out;
}

// The serialized minimal push of `data`. (Built by hand: an `operation` made
// from data refuses elements over the legacy 520 bytes.)
void append_push(data_chunk& out, data_chunk const& data) {
    auto const size = data.size();
    if (size == 0) {
        out.push_back(0x00);                        // OP_0
        return;
    }
    if (size == 1 && data[0] >= 1 && data[0] <= 16) {
        out.push_back(uint8_t(0x50 + data[0]));     // OP_1 .. OP_16
        return;
    }
    if (size == 1 && data[0] == 0x81) {
        out.push_back(0x4f);                        // OP_1NEGATE
        return;
    }
    if (size < 0x4c) {
        out.push_back(uint8_t(size));
    } else if (size <= 0xff) {
        out.push_back(0x4c);
        out.push_back(uint8_t(size));
    } else {
        REQUIRE(size <= 0xffff);
        out.push_back(0x4d);
        out.push_back(uint8_t(size & 0xff));
        out.push_back(uint8_t(size >> 8));
    }
    out.insert(out.end(), data.begin(), data.end());
}

// An unlocking script: nothing but pushes.
chain::script pushes(std::initializer_list<data_chunk> items) {
    data_chunk bytes;
    for (auto const& item : items) {
        append_push(bytes, item);
    }
    return chain::script(std::move(bytes), false);
}

chain::script pay_to_key_hash(data_chunk const& key) {
    return chain::script(chain::script::to_pay_public_key_hash_pattern(bitcoin_short_hash(span_of(key))));
}

// A one-input transaction; what it spends is given to the verifier.
chain::transaction spending_transaction() {
    hash_digest previous{};
    previous[0] = 0x51;
    previous[31] = 0xab;
    chain::input::list ins;
    ins.emplace_back(chain::output_point{previous, 0}, chain::script{}, 0xfffffffeu);
    chain::output::list outs;
    outs.emplace_back(uint64_t(1000), chain::script{}, std::nullopt);
    return chain::transaction(2, 0, std::move(ins), std::move(outs));
}

hash_digest transaction_digest(chain::transaction const& tx, chain::script const& script_code, uint64_t value = prevout_value) {
    return chain::script::generate_signature_hash(tx, 0, script_code, sighash_all_forkid, pq_flags, value).first;
}

// Verify input 0 of `tx` with `input_script` as its unlocking script. The
// script is put in the transaction too: the VM limits of a script run are
// derived from the size of the unlocking script the transaction carries (and no
// signature covers it).
std::pair<code, size_t> run(chain::transaction const& tx, chain::script const& input_script, chain::script const& prevout_script, script_flags_t flags, uint64_t value = prevout_value) {
    auto ins = tx.inputs();
    ins[0].set_script(input_script);
    auto outs = tx.outputs();
    chain::transaction const spend(tx.version(), tx.locktime(), std::move(ins), std::move(outs));
    return chain::verify_with_sigchecks(spend, 0, flags, input_script, prevout_script, value);
}

// SLH-DSA-SHA2-128s signing is slow (the "s" is for small): the signatures the
// cases below share are made once.
struct pay_to_key_hash_fixture {
    hybrid_key key = make_hybrid_key(0x11);
    chain::transaction tx = spending_transaction();
    chain::script prevout = pay_to_key_hash(key.compound);
    hash_digest digest = transaction_digest(tx, prevout);
    data_chunk schnorr_leg = sign_schnorr_leg(key, digest);
    data_chunk ecdsa_leg = sign_ecdsa_leg(key, digest);
    data_chunk pq_leg = sign_slhdsa_leg(key, digest);
};

pay_to_key_hash_fixture const& fixture() {
    static pay_to_key_hash_fixture const instance;
    return instance;
}

data_chunk typed_key(uint8_t type_byte, size_t size) {
    data_chunk key(size, 0x5a);
    key[0] = type_byte;
    return key;
}

} // namespace

// ---------------------------------------------------------------------------
// Registry and compound grammar
// ---------------------------------------------------------------------------

TEST_CASE("sig schemes: atomic public keys are typed by their first byte", "[sig_schemes]") {
    using sig_schemes::parse_pubkey;
    using sig_schemes::scheme;

    for (uint8_t const type_byte : {uint8_t(0x02), uint8_t(0x03)}) {
        auto const info = parse_pubkey(span_of(typed_key(type_byte, 33)));
        REQUIRE(info.has_value());
        REQUIRE(info->id == scheme::secp256k1);
        REQUIRE(info->sig_check_cost == 1);
    }

    auto const uncompressed = parse_pubkey(span_of(typed_key(0x04, 65)));
    REQUIRE(uncompressed.has_value());
    REQUIRE(uncompressed->id == scheme::secp256k1);
    REQUIRE(uncompressed->sig_check_cost == 1);

    auto const slhdsa = parse_pubkey(span_of(typed_key(0x08, 33)));
    REQUIRE(slhdsa.has_value());
    REQUIRE(slhdsa->id == scheme::slhdsa128s);
    REQUIRE(slhdsa->sig_check_cost == 32);

    // Wrong size for the type, unknown or reserved types, nothing at all.
    REQUIRE_FALSE(parse_pubkey(span_of(typed_key(0x02, 65))).has_value());
    REQUIRE_FALSE(parse_pubkey(span_of(typed_key(0x04, 33))).has_value());
    REQUIRE_FALSE(parse_pubkey(span_of(typed_key(0x08, 32))).has_value());
    REQUIRE_FALSE(parse_pubkey(span_of(typed_key(0x08, 34))).has_value());
    REQUIRE_FALSE(parse_pubkey(span_of(typed_key(0x05, 33))).has_value());
    REQUIRE_FALSE(parse_pubkey(span_of(typed_key(0x06, 65))).has_value());
    REQUIRE_FALSE(parse_pubkey(span_of(typed_key(0x07, 65))).has_value());
    REQUIRE_FALSE(parse_pubkey(span_of(typed_key(0x09, 33))).has_value());
    REQUIRE_FALSE(parse_pubkey(byte_span{}).has_value());
}

TEST_CASE("sig schemes: a public-key element is a secp256k1 key or a canonical compound key", "[sig_schemes]") {
    using sig_schemes::is_valid_pubkey;
    using sig_schemes::parse_compound;

    auto const compressed = typed_key(0x03, 33);
    auto const uncompressed = typed_key(0x04, 65);
    auto const slhdsa = typed_key(0x08, 33);

    REQUIRE(is_valid_pubkey(span_of(compressed)));
    REQUIRE(is_valid_pubkey(span_of(uncompressed)));
    // Initial policy: an SLH-DSA key is not valid on its own.
    REQUIRE_FALSE(is_valid_pubkey(span_of(slhdsa)));

    auto const hybrid = concat({compressed, slhdsa});
    REQUIRE(hybrid.size() == 66);
    REQUIRE(is_valid_pubkey(span_of(hybrid)));
    auto const parsed = parse_compound(span_of(hybrid));
    REQUIRE(parsed.has_value());
    REQUIRE(data_chunk(parsed->first.begin(), parsed->first.end()) == compressed);
    REQUIRE(data_chunk(parsed->second.begin(), parsed->second.end()) == slhdsa);
    REQUIRE(parsed->sig_check_cost() == hybrid_sig_checks);

    auto const hybrid_uncompressed = concat({uncompressed, slhdsa});
    REQUIRE(hybrid_uncompressed.size() == 98);
    REQUIRE(is_valid_pubkey(span_of(hybrid_uncompressed)));

    // An atomic key is not a compound key.
    REQUIRE_FALSE(parse_compound(span_of(compressed)).has_value());
    REQUIRE_FALSE(parse_compound(span_of(slhdsa)).has_value());
    REQUIRE_FALSE(parse_compound(byte_span{}).has_value());

    // Wrong order, repeated scheme, trailing or missing bytes, three components.
    REQUIRE_FALSE(is_valid_pubkey(span_of(concat({slhdsa, compressed}))));
    REQUIRE_FALSE(is_valid_pubkey(span_of(concat({compressed, compressed}))));
    REQUIRE_FALSE(is_valid_pubkey(span_of(concat({compressed, uncompressed}))));
    REQUIRE_FALSE(is_valid_pubkey(span_of(concat({slhdsa, slhdsa}))));
    REQUIRE_FALSE(is_valid_pubkey(span_of(concat({hybrid, data_chunk{0x00}}))));
    REQUIRE_FALSE(is_valid_pubkey(span_of(concat({compressed, slhdsa, slhdsa}))));
    REQUIRE_FALSE(is_valid_pubkey(span_of(data_chunk(hybrid.begin(), hybrid.end() - 1))));
    REQUIRE_FALSE(is_valid_pubkey(span_of(concat({compressed, typed_key(0x09, 33)}))));

    // Only when the upgrade is active.
    REQUIRE(sig_schemes::active_compound_key(span_of(hybrid), pq_flags).has_value());
    REQUIRE_FALSE(sig_schemes::active_compound_key(span_of(hybrid), pre_flags).has_value());
    REQUIRE_FALSE(sig_schemes::active_compound_key(span_of(compressed), pq_flags).has_value());
}

TEST_CASE("sig schemes: a compound signature is a framed secp256k1 leg and a fixed-size SLH-DSA leg", "[sig_schemes]") {
    using sig_schemes::scheme;
    auto const split = [](data_chunk const& body) {
        return sig_schemes::split_compound_sig(span_of(body), scheme::secp256k1, scheme::slhdsa128s);
    };

    data_chunk const pq(sig_schemes::slhdsa128s_signature_size, 0xbb);

    // 64-byte (Schnorr) and 71-byte (DER) secp256k1 legs.
    for (size_t const leg_size : {size_t(64), size_t(71), size_t(1), size_t(75)}) {
        data_chunk const leg(leg_size, 0xaa);
        auto const body = concat({data_chunk{uint8_t(leg_size)}, leg, pq});
        auto const legs = split(body);
        REQUIRE(legs.has_value());
        REQUIRE(data_chunk(legs->first.begin(), legs->first.end()) == leg);
        REQUIRE(data_chunk(legs->second.begin(), legs->second.end()) == pq);
    }

    // The grammar takes OP_PUSHDATA1 (76..255) and OP_PUSHDATA2 (256..65535)
    // frames when they are minimal; no such leg is a valid secp256k1 signature.
    REQUIRE(split(concat({data_chunk{0x4c, 76}, data_chunk(76, 0xaa), pq})).has_value());
    REQUIRE(split(concat({data_chunk{0x4d, 0x00, 0x01}, data_chunk(256, 0xaa), pq})).has_value());

    data_chunk const leg(64, 0xaa);
    // Non-minimal framing.
    REQUIRE_FALSE(split(concat({data_chunk{0x4c, 64}, leg, pq})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4d, 64, 0x00}, leg, pq})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4d, 0xff, 0x00}, data_chunk(255, 0xaa), pq})).has_value());
    // No frame, an empty leg, OP_PUSHDATA4.
    REQUIRE_FALSE(split(concat({leg, pq})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x00}, pq})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4e, 64, 0x00, 0x00, 0x00}, leg, pq})).has_value());
    // Truncated, oversized or missing legs.
    REQUIRE_FALSE(split(concat({data_chunk{64}, leg, data_chunk(pq.begin(), pq.end() - 1)})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{64}, leg, pq, data_chunk{0x00}})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{64}, leg})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{64}, data_chunk(63, 0xaa)})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4c}})).has_value());
    REQUIRE_FALSE(split(concat({data_chunk{0x4d, 0x00}})).has_value());
    REQUIRE_FALSE(split(pq).has_value());
    REQUIRE_FALSE(split(data_chunk{}).has_value());
}

// ---------------------------------------------------------------------------
// SLH-DSA-SHA2-128s
// ---------------------------------------------------------------------------

TEST_CASE("slhdsa128s: verifies a signature over the digest and nothing else", "[sig_schemes][slhdsa]") {
    auto const& f = fixture();
    data_chunk const native(f.key.slh_public.begin() + 1, f.key.slh_public.end());
    REQUIRE(native.size() == sig_schemes::slhdsa128s_pubkey_size);
    REQUIRE(f.pq_leg.size() == sig_schemes::slhdsa128s_signature_size);

    REQUIRE(verify_slhdsa128s(span_of(native), span_of(f.pq_leg), f.digest));

    // Another digest, another key, a damaged signature.
    auto other_digest = f.digest;
    other_digest[7] ^= 0x80;
    REQUIRE_FALSE(verify_slhdsa128s(span_of(native), span_of(f.pq_leg), other_digest));
    REQUIRE_FALSE(verify_slhdsa128s(span_of(flipped(native, 0)), span_of(f.pq_leg), f.digest));
    REQUIRE_FALSE(verify_slhdsa128s(span_of(flipped(native, 31)), span_of(f.pq_leg), f.digest));
    for (size_t const index : {size_t(0), size_t(15), size_t(16), size_t(3000), f.pq_leg.size() - 1}) {
        INFO("signature byte " << index);
        REQUIRE_FALSE(verify_slhdsa128s(span_of(native), span_of(flipped(f.pq_leg, index)), f.digest));
    }

    // Wrong sizes: the type byte left on the key, a short key, a short or long signature.
    REQUIRE_FALSE(verify_slhdsa128s(span_of(f.key.slh_public), span_of(f.pq_leg), f.digest));
    REQUIRE_FALSE(verify_slhdsa128s(span_of(data_chunk(native.begin(), native.end() - 1)), span_of(f.pq_leg), f.digest));
    REQUIRE_FALSE(verify_slhdsa128s(span_of(native), span_of(data_chunk(f.pq_leg.begin(), f.pq_leg.end() - 1)), f.digest));
    REQUIRE_FALSE(verify_slhdsa128s(span_of(native), span_of(concat({f.pq_leg, data_chunk{0x00}})), f.digest));
    REQUIRE_FALSE(verify_slhdsa128s(span_of(native), byte_span{}, f.digest));

    // The context is part of what is signed: consensus uses the empty one.
    byte_span const message{f.digest.data(), f.digest.size()};
    data_chunk const context{0x01};
    REQUIRE(verify_slhdsa128s_message(span_of(native), span_of(f.pq_leg), message, byte_span{}));
    REQUIRE_FALSE(verify_slhdsa128s_message(span_of(native), span_of(f.pq_leg), message, span_of(context)));
    REQUIRE_FALSE(verify_slhdsa128s_message(span_of(native), span_of(f.pq_leg), message.first(31), byte_span{}));
}

// ---------------------------------------------------------------------------
// A real hybrid spend
// ---------------------------------------------------------------------------

TEST_CASE("sig schemes: the first hybrid spend of the PQ-Tempnet verifies", "[sig_schemes]") {
    auto const tx_data = from_hex(tempnet_hybrid_tx_hex);
    byte_reader reader(tx_data);
    auto const tx = chain::transaction::from_data(reader, true);
    REQUIRE(tx.has_value());
    REQUIRE(encode_hash(tx->hash()) == "baac3bbbcdb4cb07e1a96cbb8f090927aca9ba5ec94fb03e38f3fe4550894c04");
    REQUIRE(tx->inputs().size() == 1);

    chain::script const prevout(from_hex(tempnet_hybrid_prevout_script_hex), false);
    auto const& input_script = tx->inputs()[0].script();
    auto const& ops = input_script.operations();
    REQUIRE(ops.size() == 2);
    auto const signature = ops[0].data();
    auto const key = ops[1].data();
    REQUIRE(signature.size() == 1 + 64 + sig_schemes::slhdsa128s_signature_size + 1);
    REQUIRE(key.size() == 66);
    REQUIRE(signature.back() == sighash_all_forkid);

    auto const verify_as = [&](data_chunk const& sig, script_flags_t flags, uint64_t value = tempnet_hybrid_prevout_value) {
        return run(*tx, pushes({sig, key}), prevout, flags, value);
    };

    // As mined.
    auto const mined = chain::verify_with_sigchecks(*tx, 0, pq_flags, input_script, prevout, tempnet_hybrid_prevout_value);
    REQUIRE(mined.first == error::success);
    REQUIRE(mined.second == hybrid_sig_checks);
    REQUIRE(verify_as(signature, pq_flags).first == error::success);

    // Before activation the legacy rules apply: this is not a DER signature
    // (and the 66-byte element not a public key).
    REQUIRE(verify_as(signature, pre_flags).first == error::invalid_signature_lax_encoding);

    // Another amount is another digest: both legs fail.
    REQUIRE(verify_as(signature, pq_flags, tempnet_hybrid_prevout_value + 1).first == error::sig_nullfail);

    // Either leg damaged.
    REQUIRE(verify_as(flipped(signature, 1), pq_flags).first == error::sig_nullfail);       // Schnorr leg
    REQUIRE(verify_as(flipped(signature, 64), pq_flags).first == error::sig_nullfail);
    REQUIRE(verify_as(flipped(signature, 65), pq_flags).first == error::sig_nullfail);      // SLH-DSA leg
    REQUIRE(verify_as(flipped(signature, 4000), pq_flags).first == error::sig_nullfail);
    REQUIRE(verify_as(flipped(signature, signature.size() - 2), pq_flags).first == error::sig_nullfail);

    // The sighash type: undefined, without the fork id, and one that signs
    // something else.
    auto with_type = [&](uint8_t type) {
        auto sig = signature;
        sig.back() = type;
        return sig;
    };
    REQUIRE(verify_as(with_type(0x40), pq_flags).first == error::sig_hashtype);
    REQUIRE(verify_as(with_type(0x01), pq_flags).first == error::must_use_forkid);
    REQUIRE(verify_as(with_type(0xc1), pq_flags).first == error::sig_nullfail);

    // Framing: a byte short, a byte long, a non-minimal frame.
    data_chunk const body(signature.begin(), signature.end() - 1);
    REQUIRE(verify_as(concat({data_chunk(body.begin(), body.end() - 1), data_chunk{sighash_all_forkid}}), pq_flags).first == error::sig_compound);
    REQUIRE(verify_as(concat({body, data_chunk{0x00, sighash_all_forkid}}), pq_flags).first == error::sig_compound);
    REQUIRE(verify_as(concat({data_chunk{0x4c}, body, data_chunk{sighash_all_forkid}}), pq_flags).first == error::sig_compound);
}

// ---------------------------------------------------------------------------
// OP_CHECKSIG
// ---------------------------------------------------------------------------

TEST_CASE("sig schemes: OP_CHECKSIG with a compound key", "[sig_schemes]") {
    auto const& f = fixture();
    auto const schnorr = compound_signature(f.schnorr_leg, f.pq_leg, sighash_all_forkid);
    auto const ecdsa = compound_signature(f.ecdsa_leg, f.pq_leg, sighash_all_forkid);
    auto const spend = [&](data_chunk const& sig, script_flags_t flags = pq_flags, uint64_t value = prevout_value) {
        return run(f.tx, pushes({sig, f.key.compound}), f.prevout, flags, value);
    };

    SECTION("a Schnorr or an ECDSA secp256k1 leg") {
        auto const with_schnorr = spend(schnorr);
        REQUIRE(with_schnorr.first == error::success);
        REQUIRE(with_schnorr.second == hybrid_sig_checks);

        auto const with_ecdsa = spend(ecdsa);
        REQUIRE(with_ecdsa.first == error::success);
        REQUIRE(with_ecdsa.second == hybrid_sig_checks);
    }

    SECTION("not before activation") {
        // The legacy rules: not a DER signature, and with a signature that is
        // well-formed by them, not a public key.
        REQUIRE(spend(schnorr, pre_flags).first == error::invalid_signature_lax_encoding);
        REQUIRE(spend(concat({f.schnorr_leg, data_chunk{sighash_all_forkid}}), pre_flags).first == error::pubkey_type);
        REQUIRE(spend(data_chunk{}, pre_flags).first == error::pubkey_type);
    }

    SECTION("both legs must verify") {
        REQUIRE(spend(schnorr, pq_flags, prevout_value + 1).first == error::sig_nullfail);
        // A valid secp256k1 leg with a damaged SLH-DSA leg, and the reverse.
        REQUIRE(spend(compound_signature(f.schnorr_leg, flipped(f.pq_leg, 100), sighash_all_forkid)).first == error::sig_nullfail);
        REQUIRE(spend(compound_signature(flipped(f.schnorr_leg, 10), f.pq_leg, sighash_all_forkid)).first == error::sig_nullfail);
        // The SLH-DSA leg of another key.
        auto const other = make_hybrid_key(0x21);
        auto const other_leg = sign_slhdsa_leg(other, f.digest);
        REQUIRE(spend(compound_signature(f.schnorr_leg, other_leg, sighash_all_forkid)).first == error::sig_nullfail);
    }

    SECTION("an empty signature is a failed check, not an error") {
        auto const res = spend(data_chunk{});
        REQUIRE(res.first == error::stack_false);
    }

    SECTION("a legacy signature does not fit a compound key") {
        REQUIRE(spend(concat({f.schnorr_leg, data_chunk{sighash_all_forkid}})).first == error::sig_compound);
        REQUIRE(spend(concat({f.ecdsa_leg, data_chunk{sighash_all_forkid}})).first == error::sig_compound);
        // The secp256k1 leg alone, framed.
        REQUIRE(spend(concat({data_chunk{64}, f.schnorr_leg, data_chunk{sighash_all_forkid}})).first == error::sig_compound);
        // No sighash type: the last byte of the SLH-DSA leg is taken for it.
        REQUIRE(spend(compound_signature(f.schnorr_leg, f.pq_leg)).first == error::sig_compound);
        // Only a sighash type.
        REQUIRE(spend(data_chunk{sighash_all_forkid}).first == error::sig_compound);
    }

    SECTION("the secp256k1 leg keeps its encoding rules") {
        // 63 bytes: neither Schnorr nor DER.
        data_chunk const short_leg(f.schnorr_leg.begin(), f.schnorr_leg.end() - 1);
        REQUIRE(spend(compound_signature(short_leg, f.pq_leg, sighash_all_forkid)).first == error::invalid_signature_lax_encoding);
    }

    SECTION("an SLH-DSA key is not valid on its own") {
        auto const prevout = pay_to_key_hash(f.key.slh_public);
        auto const endorsement = concat({f.schnorr_leg, data_chunk{sighash_all_forkid}});
        REQUIRE(run(f.tx, pushes({endorsement, f.key.slh_public}), prevout, pq_flags).first == error::pubkey_type);
    }
}

TEST_CASE("sig schemes: OP_CHECKSIG with a compound key whose secp256k1 component is uncompressed", "[sig_schemes]") {
    auto const key = make_hybrid_key(0x31, false);
    REQUIRE(key.compound.size() == 98);
    auto const tx = spending_transaction();
    auto const prevout = pay_to_key_hash(key.compound);
    auto const digest = transaction_digest(tx, prevout);
    auto const sig = compound_signature(sign_ecdsa_leg(key, digest), sign_slhdsa_leg(key, digest), sighash_all_forkid);

    auto const res = run(tx, pushes({sig, key.compound}), prevout, pq_flags);
    REQUIRE(res.first == error::success);
    REQUIRE(res.second == hybrid_sig_checks);
}

// ---------------------------------------------------------------------------
// OP_CHECKDATASIG
// ---------------------------------------------------------------------------

TEST_CASE("sig schemes: OP_CHECKDATASIG with a compound key", "[sig_schemes]") {
    auto const& f = fixture();
    data_chunk const message{0x01, 0x02, 0x03};
    auto const digest = sha256_hash(span_of(message));
    auto const pq_leg = sign_slhdsa_leg(f.key, digest);
    auto const sig = compound_signature(sign_schnorr_leg(f.key, digest), pq_leg);

    operation::list ops;
    ops.emplace_back(f.key.compound);
    ops.emplace_back(opcode::checkdatasig);
    chain::script const prevout(ops);

    SECTION("a data signature has no sighash type") {
        auto const res = run(f.tx, pushes({sig, message}), prevout, pq_flags);
        REQUIRE(res.first == error::success);
        REQUIRE(res.second == hybrid_sig_checks);

        auto const with_ecdsa = run(f.tx, pushes({compound_signature(sign_ecdsa_leg(f.key, digest), pq_leg), message}), prevout, pq_flags);
        REQUIRE(with_ecdsa.first == error::success);
        REQUIRE(with_ecdsa.second == hybrid_sig_checks);

        REQUIRE(run(f.tx, pushes({concat({sig, data_chunk{sighash_all_forkid}}), message}), prevout, pq_flags).first == error::sig_compound);
    }

    SECTION("another message, an empty signature, not before activation") {
        REQUIRE(run(f.tx, pushes({sig, data_chunk{0x01, 0x02, 0x04}}), prevout, pq_flags).first == error::sig_nullfail);
        REQUIRE(run(f.tx, pushes({data_chunk{}, message}), prevout, pq_flags).first == error::stack_false);
        REQUIRE(run(f.tx, pushes({sig, message}), prevout, pre_flags).first != error::success);
    }

    SECTION("hybrid sig checks are budgeted before the verifier runs") {
        // <sig> <message> | <key> (OP_3DUP OP_CHECKDATASIGVERIFY){n-1} OP_CHECKDATASIG
        //
        // The op-cost limit of this 7,928-byte unlocking script is
        // (7,928 + 41) * 800 = 6,375,200; one hybrid check costs
        // 33 * 26,000 = 858,000 plus the three stack items it copies. Seven fit,
        // the eighth does not.
        auto const repeated = [&](size_t checks) {
            operation::list script_ops;
            script_ops.emplace_back(f.key.compound);
            for (size_t i = 1; i < checks; ++i) {
                script_ops.emplace_back(opcode::dup3);
                script_ops.emplace_back(opcode::checkdatasigverify);
            }
            script_ops.emplace_back(opcode::checkdatasig);
            return run(f.tx, pushes({sig, message}), chain::script(script_ops), pq_flags);
        };

        auto const seven = repeated(7);
        REQUIRE(seven.first == error::success);
        REQUIRE(seven.second == 7 * hybrid_sig_checks);

        REQUIRE(repeated(8).first == error::op_cost_limit);
    }
}

// ---------------------------------------------------------------------------
// OP_CHECKMULTISIG
// ---------------------------------------------------------------------------

TEST_CASE("sig schemes: OP_CHECKMULTISIG with a compound key", "[sig_schemes]") {
    auto const& f = fixture();
    auto const plain = make_hybrid_key(0x41).secp_public;

    // 1-of-2: a secp256k1 key (bit 0) and the compound key (bit 1).
    operation::list ops;
    ops.emplace_back(opcode::push_positive_1);
    ops.emplace_back(plain);
    ops.emplace_back(f.key.compound);
    ops.emplace_back(opcode::push_positive_2);
    ops.emplace_back(opcode::checkmultisig);
    chain::script const prevout(ops);

    auto const digest = transaction_digest(f.tx, prevout);
    auto const pq_leg = sign_slhdsa_leg(f.key, digest);
    auto const schnorr = compound_signature(sign_schnorr_leg(f.key, digest), pq_leg, sighash_all_forkid);
    auto const ecdsa = compound_signature(sign_ecdsa_leg(f.key, digest), pq_leg, sighash_all_forkid);
    data_chunk const second_key{0x02};      // the bit field: key 1

    SECTION("bit-field mode: the secp256k1 leg is a Schnorr signature") {
        auto const res = run(f.tx, pushes({second_key, schnorr}), prevout, pq_flags);
        REQUIRE(res.first == error::success);
        REQUIRE(res.second == hybrid_sig_checks);

        REQUIRE(run(f.tx, pushes({second_key, ecdsa}), prevout, pq_flags).first == error::sig_nonschnorr);
        REQUIRE(run(f.tx, pushes({second_key, flipped(schnorr, 200)}), prevout, pq_flags).first == error::sig_nullfail);
        REQUIRE(run(f.tx, pushes({second_key, data_chunk{}}), prevout, pq_flags).first == error::sig_nullfail);
        REQUIRE(run(f.tx, pushes({second_key, schnorr}), prevout, pre_flags).first != error::success);
    }

    SECTION("legacy mode stays secp256k1 ECDSA only") {
        // A well-formed ECDSA endorsement: the compound key is what is refused.
        auto const endorsement = concat({sign_ecdsa_leg(f.key, digest), data_chunk{sighash_all_forkid}});
        REQUIRE(run(f.tx, pushes({data_chunk{}, endorsement}), prevout, pq_flags).first == error::pubkey_type);
        // And a compound signature is not an ECDSA signature.
        REQUIRE(run(f.tx, pushes({data_chunk{}, ecdsa}), prevout, pq_flags).first != error::success);
    }
}

// ---------------------------------------------------------------------------
// Agreement with the reference implementation
// ---------------------------------------------------------------------------

TEST_CASE("sig schemes: verdicts match the BCHN reference implementation", "[sig_schemes][bchn_vectors]") {
    auto const tx_data = from_hex(bchn_vectors_tx_hex);
    byte_reader reader(tx_data);
    auto const tx = chain::transaction::from_data(reader, true);
    REQUIRE(tx.has_value());

    size_t valid = 0;
    size_t invalid = 0;
    for (auto const& vector : bchn_vectors) {
        INFO(vector.name << " (BCHN: " << vector.bchn_error << ")");
        chain::script const input_script(from_hex(vector.script_sig), false);
        chain::script const prevout_script(from_hex(vector.script_pubkey), false);
        auto const flags = vector.active ? pq_flags : pre_flags;

        auto const [ec, sig_checks] = run(*tx, input_script, prevout_script, flags, bchn_vectors_amount);
        INFO("Knuth: " << ec.message());
        CHECK((ec == error::success) == vector.ok);
        if (vector.ok && ec == error::success) {
            CHECK(sig_checks == vector.sig_checks);
        }
        ++(vector.ok ? valid : invalid);
    }
    // The file holds both kinds, and plenty of them.
    REQUIRE(valid >= 20);
    REQUIRE(invalid >= 60);
}

#endif // KTH_CURRENCY_BCH
