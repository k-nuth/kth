// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The GPU kernel that verifies SLH-DSA-SHA2-128s. Compiled for the host it is
// checked on every machine: against the vectors of NIST and against the
// verifier of this library. The device is checked against that verifier where
// there is one.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string_view>
#include <vector>

#include <test_helpers.hpp>

#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/infrastructure/math/slhdsa.hpp>
#include <kth/infrastructure/utility/data.hpp>

#include <secp256k1_turbo/batch_verify.hpp>
#include <secp256k1_turbo/gpu_slhdsa128s.hpp>

#include "gpu_backend.hpp"

using namespace kth;
namespace gpu = secp256k1_turbo::gpu;
namespace gpu_slhdsa128s = secp256k1_turbo::gpu_slhdsa128s;

namespace {

struct nist_vector {
    int id;
    bool passes;
    std::string_view reason;
    std::string_view public_key;
    std::string_view message;
    std::string_view context;
    std::string_view signature;
};

#include "slhdsa_nist_vectors.ipp"
#include "slhdsa_digest_vector.ipp"

constexpr size_t message_size = 32;
constexpr size_t node_size = 16;

data_chunk bytes_of(std::string_view hex) {
    auto decoded = decode_base16(hex);
    REQUIRE(decoded.has_value());
    return std::move(*decoded);
}

// What the kernel reads for one signature.
data_chunk record_of(byte_span public_key, byte_span message, byte_span signature) {
    REQUIRE(public_key.size() == slhdsa128s::public_key_size);
    REQUIRE(message.size() == message_size);
    REQUIRE(signature.size() == slhdsa128s::signature_size);
    data_chunk record;
    record.reserve(gpu::slhdsa128s_record_size);
    record.insert(record.end(), public_key.begin(), public_key.end());
    record.insert(record.end(), message.begin(), message.end());
    record.insert(record.end(), signature.begin(), signature.end());
    return record;
}

constexpr size_t message_at = slhdsa128s::public_key_size;
constexpr size_t signature_at = message_at + message_size;

// The verdict of this library's verifier for a record.
bool cpu_verdict(byte_span record) {
    return slhdsa128s::verify(record.first(message_at), record.subspan(signature_at), record.subspan(message_at, message_size));
}

bool host_verdict(byte_span record) {
    auto const verdict = gpu::slhdsa128s_verify_host(record.data());
    REQUIRE(verdict <= 1);
    return verdict == 1;
}

data_chunk with_bit_flipped(data_chunk data, size_t byte) {
    data[byte] ^= 0x01;
    return data;
}

// H_msg of FIPS 205 for the SHA-2 parameter sets of category 1 (section 11.2.1):
// MGF1-SHA-256 of R, PK.seed and SHA-256(R || PK.seed || PK.root || M), of
// which 30 bytes count. M is the message as slh_verify frames it.
std::array<uint8_t, 30> message_digest(byte_span public_key, byte_span signature, byte_span message, byte_span context) {
    auto const randomizer = signature.first(node_size);
    data_chunk inner_input(randomizer.begin(), randomizer.end());
    inner_input.insert(inner_input.end(), public_key.begin(), public_key.end());
    inner_input.push_back(0x00);
    inner_input.push_back(uint8_t(context.size()));
    inner_input.insert(inner_input.end(), context.begin(), context.end());
    inner_input.insert(inner_input.end(), message.begin(), message.end());
    auto const inner = sha256_hash(inner_input);

    data_chunk outer_input(randomizer.begin(), randomizer.end());
    outer_input.insert(outer_input.end(), public_key.begin(), public_key.begin() + node_size);
    outer_input.insert(outer_input.end(), inner.begin(), inner.end());
    outer_input.insert(outer_input.end(), 4, 0x00);
    auto const outer = sha256_hash(outer_input);

    std::array<uint8_t, 30> digest;
    std::copy_n(outer.begin(), digest.size(), digest.begin());
    return digest;
}

struct digest_vector {
    data_chunk public_key = bytes_of(digest_public_key);
    data_chunk message = bytes_of(digest_message);
    data_chunk signature = bytes_of(digest_signature);
    data_chunk record = record_of(public_key, message, signature);
};

// Key pairs and signatures of this library, each over its own message.
struct signed_message {
    data_chunk record;
};

std::vector<signed_message> signed_messages(size_t count) {
    std::vector<signed_message> out;
    uint64_t x = 0x243f6a8885a308d3ULL;
    auto const next = [&] {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        return uint8_t(x >> 24);
    };
    for (size_t i = 0; i < count; ++i) {
        std::array<uint8_t, slhdsa128s::seed_size> secret_seed, secret_prf, public_seed;
        std::array<uint8_t, message_size> message;
        std::ranges::generate(secret_seed, next);
        std::ranges::generate(secret_prf, next);
        std::ranges::generate(public_seed, next);
        std::ranges::generate(message, next);
        auto const keys = slhdsa128s::generate_key_pair(secret_seed, secret_prf, public_seed);
        auto const signature = slhdsa128s::sign(keys.secret_key, message);
        REQUIRE(signature.has_value());
        out.push_back({record_of(keys.public_key, message, *signature)});
    }
    return out;
}

} // namespace

TEST_CASE("slhdsa128s gpu kernel: the verdicts of the NIST vectors", "[slhdsa][gpu]") {
    // The messages of the vectors are not of 32 bytes, so their hash is taken
    // here and the kernel does every step after it. A signature of another
    // size has no record: the callers of the kernel refuse it before.
    size_t passing = 0;
    size_t refused = 0;
    for (auto const& vector : nist_vectors) {
        auto const signature = bytes_of(vector.signature);
        if (signature.size() != slhdsa128s::signature_size) continue;
        INFO("tcId " << vector.id << ": " << vector.reason);
        auto const public_key = bytes_of(vector.public_key);
        auto const message = bytes_of(vector.message);
        auto const context = bytes_of(vector.context);
        auto const digest = message_digest(public_key, signature, message, context);
        // The message of the record is not read.
        auto const record = record_of(public_key, data_chunk(message_size, 0x00), signature);
        auto const verdict = gpu::slhdsa128s_verify_digest_host(record.data(), digest.data());
        REQUIRE(verdict == (vector.passes ? 1u : 0u));
        (vector.passes ? passing : refused) += 1;
    }
    // Both verdicts are covered.
    REQUIRE(passing == 2);
    REQUIRE(refused >= 2);
}

TEST_CASE("slhdsa128s gpu kernel: a signature over a 32-byte message with no context", "[slhdsa][gpu]") {
    digest_vector const v;
    REQUIRE(cpu_verdict(v.record));
    REQUIRE(host_verdict(v.record));
}

TEST_CASE("slhdsa128s gpu kernel: every byte of the message and of the public key counts", "[slhdsa][gpu]") {
    digest_vector const v;
    for (size_t byte = 0; byte < signature_at; ++byte) {
        INFO("byte " << byte);
        REQUIRE_FALSE(host_verdict(with_bit_flipped(v.record, byte)));
    }
}

TEST_CASE("slhdsa128s gpu kernel: every hash value of the signature counts", "[slhdsa][gpu]") {
    digest_vector const v;
    for (size_t node = 0; node < slhdsa128s::signature_size / node_size; ++node) {
        // A different byte of each, so that both ends of a value are covered.
        auto const byte = signature_at + node * node_size + node % node_size;
        INFO("hash value " << node);
        REQUIRE_FALSE(host_verdict(with_bit_flipped(v.record, byte)));
    }
}

TEST_CASE("slhdsa128s gpu kernel: the verdicts of this library's verifier", "[slhdsa][gpu]") {
    // Every signature walks chains of other lengths and other paths of the
    // trees.
    auto const messages = signed_messages(6);
    for (size_t i = 0; i < messages.size(); ++i) {
        INFO("signature " << i);
        auto const& record = messages[i].record;
        REQUIRE(cpu_verdict(record));
        REQUIRE(host_verdict(record));
        // One damaged byte in each part.
        for (auto const byte : {size_t(3 + i), size_t(20 + i), message_at + i, signature_at + i,
                                signature_at + 16 + 97 * (i + 1), record.size() - 1 - i}) {
            auto const damaged = with_bit_flipped(record, byte);
            REQUIRE_FALSE(cpu_verdict(damaged));
            REQUIRE_FALSE(host_verdict(damaged));
        }
    }
}

TEST_CASE("slhdsa128s gpu: no verdicts without a device", "[slhdsa][gpu]") {
    if (gpu_slhdsa128s::available()) SKIP("a device is present");
    digest_vector const v;
    gpu_slhdsa128s::signature_input const input{v.public_key.data(), v.message.data(), v.signature.data()};
    uint8_t result = 7;
    REQUIRE_FALSE(gpu_slhdsa128s::verify({&input, 1}, {&result, 1}));
    REQUIRE(gpu_slhdsa128s::device_name().empty());
}

TEST_CASE("slhdsa128s gpu: a device that verifies ECDSA verifies SLH-DSA too", "[slhdsa][gpu]") {
    using secp256k1_turbo::backend;
    auto const device = secp256k1_turbo::backend_available(backend::cuda)
                     || secp256k1_turbo::backend_available(backend::metal);
    if ( ! device) SKIP("no device");
    REQUIRE(gpu_slhdsa128s::available());
}

TEST_CASE("slhdsa128s gpu: the device gives the verdicts of this library's verifier", "[slhdsa][gpu]") {
    if ( ! gpu_slhdsa128s::available()) SKIP("no device");

    // Signatures that verify and the same ones with a byte damaged, each in
    // another part.
    std::vector<data_chunk> records;
    std::vector<uint8_t> expected;
    digest_vector const v;
    records.push_back(v.record);
    for (auto const& message : signed_messages(5)) records.push_back(message.record);
    auto const valid = records.size();
    for (size_t i = 0; i < valid; ++i) {
        for (auto const byte : {size_t(1 + i), size_t(17 + i), message_at + 5 + i, signature_at + 2 + i,
                                signature_at + 16 + 211 * (i + 1), signature_at + 2928 + 131 * (i + 1),
                                records[i].size() - 1 - i}) {
            records.push_back(with_bit_flipped(records[i], byte));
        }
    }
    for (auto const& record : records) expected.push_back(cpu_verdict(record) ? 1 : 0);
    REQUIRE(std::ranges::count(expected, 1) == std::ptrdiff_t(valid));

    // Batches that fill no part, one part and several: an input says where a
    // signature is, so many of them can name the same one.
    // The sizes around 4,096 and 16,384 are the parts of the two runtimes.
    for (auto const count : {size_t(1), size_t(2), size_t(127), size_t(1000), size_t(4096), size_t(4097),
                             size_t(16384), size_t(16385), size_t(50000)}) {
        INFO("batch of " << count);
        std::vector<gpu_slhdsa128s::signature_input> inputs(count);
        for (size_t i = 0; i < count; ++i) {
            // Not in step with the threads of a block.
            auto const& record = records[(i * 7 + i / 31) % records.size()];
            inputs[i] = {record.data(), record.data() + message_at, record.data() + signature_at};
        }
        std::vector<uint8_t> results(count, 7);
        REQUIRE(gpu_slhdsa128s::verify(inputs, results));
        size_t wrong = 0;
        for (size_t i = 0; i < count; ++i) {
            wrong += results[i] != expected[(i * 7 + i / 31) % records.size()] ? 1 : 0;
        }
        REQUIRE(wrong == 0);
    }

    REQUIRE(gpu_slhdsa128s::verify({}, {}));
    REQUIRE_FALSE(gpu_slhdsa128s::device_name().empty());
}
