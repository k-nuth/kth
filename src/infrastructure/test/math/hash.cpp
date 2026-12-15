// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "hash.hpp"

#include <test_helpers.hpp>
#include <kth/infrastructure.hpp>

#include <crypto/sha256.h>

#include <string_view>

using namespace kth;

// Start Test Suite: hash tests

// Nothing in this program has asked for an implementation yet, as in a program
// that only links the library. This test has to stay the first one to do it.
TEST_CASE("sha256 uses the best implementation without being asked to", "[hash tests]") {
    auto const in_use = SHA256Implementation();
    auto const best = SHA256AutoDetect();
    REQUIRE(in_use == best);
}

TEST_CASE("sha1 hash test", "[hash tests]") {
    for (auto const& result: sha1_tests) {
        auto const data = decode_base16(result.input);
        REQUIRE(data);
        REQUIRE(encode_base16(sha1_hash(*data)) == result.result);
    }
}

TEST_CASE("ripemd hash test", "[hash tests]") {
    for (auto const& result: ripemd_tests) {
        auto const data = decode_base16(result.input);
        REQUIRE(data);
        REQUIRE(encode_base16(ripemd160_hash(*data)) == result.result);
    }

    auto const ripemd_hash1 = bitcoin_short_hash(to_array(110));
    REQUIRE(encode_base16(ripemd_hash1) == "17d040b739d639c729daaf627eaff88cfe4207f4");

    auto const ripemd_hash2 = bitcoin_short_hash("020641fde3a85beb8321033516de7ec01c35de96e945bf76c3768784a905471986"_base16);
    REQUIRE(encode_base16(ripemd_hash2) == "c23e37c6fad06deab545f952992c8f28cb02bbe5");
}

TEST_CASE("sha256 hash test", "[hash tests]") {
    data_chunk const chunk{ 'd', 'a', 't', 'a' };
    auto const hash = sha256_hash(chunk);
    REQUIRE(encode_base16(hash) == "3a6eb0790f39ac87c94f3856b2dd2c5d110e6811602261a9a923d3bb23adc8b7");
}

// FIPS 202 examples (NIST CSRC), then inputs around the 136-byte block of
// SHA3-256: one byte short of it, exactly it, one past it, and two blocks.
TEST_CASE("sha3-256 hash test", "[hash tests]") {
    auto const text = [](std::string_view value) {
        return data_chunk(value.begin(), value.end());
    };
    CHECK(encode_base16(sha3_256_hash(data_chunk{})) ==
        "a7ffc6f8bf1ed76651c14756a061d662f580ff4de43b49fa82d80a4b80f8434a");
    CHECK(encode_base16(sha3_256_hash(text("abc"))) ==
        "3a985da74fe225b2045c172d6bd390bd855f086e3e9d525b46bfe24511431532");
    CHECK(encode_base16(sha3_256_hash(text("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))) ==
        "41c0dba2a9d6240849100376a8235e2c82e1b9998a999e21db32dd97496d3376");
    CHECK(encode_base16(sha3_256_hash(text("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                                           "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"))) ==
        "916f6061fe879741ca6469b43971dfdb28b1a32dc36cb3254e812be27aad1d18");
    CHECK(encode_base16(sha3_256_hash(data_chunk(1000000, 'a'))) ==
        "5c8875ae474a3634ba4fd55ec85bffd661f32aca75c6d699d0cdcb6c115891c1");

    auto const counting = [](size_t size) {
        data_chunk result(size);
        for (size_t i = 0; i < size; ++i) {
            result[i] = uint8_t(i);
        }
        return result;
    };
    CHECK(encode_base16(sha3_256_hash(counting(135))) ==
        "fded8fd9d6551c601eeb3b7c6bc5e5cfd8aad1d015b7e9aaa9c9b9475231d5e2");
    CHECK(encode_base16(sha3_256_hash(counting(136))) ==
        "cf3ccff92480a29160c2d38317c430e14749bfee1788106957dfe73f8c4930e5");
    CHECK(encode_base16(sha3_256_hash(counting(137))) ==
        "ce9d7dc90913ee5d92745019479a5352c6d6279bef18ed07dc0a83ee8084daca");
    CHECK(encode_base16(sha3_256_hash(counting(272))) ==
        "0b21ec4a8eff6d179e09ba9fe0ab08515b24e0923fbf419f5c30a38e64577db5");
}

TEST_CASE("sha512 hash test", "[hash tests]") {
    data_chunk const chunk{ 'd', 'a', 't', 'a' };
    auto const long_hash = sha512_hash(chunk);
    REQUIRE(encode_base16(long_hash) == "77c7ce9a5d86bb386d443bb96390faa120633158699c8844c30b13ab0bf92760b7e4416aea397db91b4ac0e5dd56b8ef7e4b066162ab1fdc088319ce6defc876");
}

TEST_CASE("hmac sha256 hash test", "[hash tests]") {
    data_chunk const chunk{ 'd', 'a', 't', 'a' };
    data_chunk const key{ 'k', 'e', 'y' };
    auto const hash = hmac_sha256_hash(chunk, key);
    REQUIRE(encode_base16(hash) == "5031fe3d989c6d1537a013fa6e739da23463fdaec3b70137d828e36ace221bd0");
}

TEST_CASE("hmac sha512 hash test", "[hash tests]") {
    data_chunk const chunk{ 'd', 'a', 't', 'a' };
    data_chunk const key{ 'k', 'e', 'y' };
    auto const long_hash = hmac_sha512_hash(chunk, key);
    REQUIRE(encode_base16(long_hash) == "3c5953a18f7303ec653ba170ae334fafa08e3846f2efe317b87efce82376253cb52a8c31ddcde5a3a2eee183c2b34cb91f85e64ddbc325f7692b199473579c58");
}

TEST_CASE("pkcs5 pbkdf2 hmac sha512 test", "[hash tests]") {
    for (auto const& result: pkcs5_pbkdf2_hmac_sha512_tests) {
        auto const hash = pkcs5_pbkdf2_hmac_sha512(to_chunk(result.passphrase), to_chunk(result.salt), result.iterations);
        REQUIRE(encode_base16(hash) == result.result);
    }
}

// End Test Suite

TEST_CASE("uint256 byte conversion preserves numeric order and all bits", "[hash tests]") {
    for (size_t bit = 0; bit < 256; ++bit) {
        uint256_t const value = uint256_t(1) << bit;
        auto const bytes = to_hash_digest(value);
        REQUIRE(bytes[bit / 8] == uint8_t(1u << (bit % 8)));
        REQUIRE(to_uint256(bytes) == value);
    }
    REQUIRE(encode_hash(to_hash_digest(uint256_t(0))) == std::string(64, '0'));
    REQUIRE(encode_hash(to_hash_digest(uint256_t(1))) == std::string(63, '0') + "1");
    REQUIRE(encode_hash(to_hash_digest(~uint256_t(0))) == std::string(64, 'f'));
}

TEST_CASE("sha256 of two pieces is sha256 of one after the other", "[hash]") {
    data_chunk whole(300);
    for (size_t i = 0; i < whole.size(); ++i) whole[i] = uint8_t(i * 7 + 3);

    for (size_t const split : {size_t(0), size_t(1), size_t(32), size_t(63), size_t(64), size_t(65), size_t(299), size_t(300)}) {
        byte_span const first(whole.data(), split);
        byte_span const second(whole.data() + split, whole.size() - split);
        CAPTURE(split);
        REQUIRE(sha256_hash(first, second) == sha256_hash(whole));
    }
}

