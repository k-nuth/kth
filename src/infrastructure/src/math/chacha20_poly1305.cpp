// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/infrastructure/math/chacha20_poly1305.hpp>

#include <algorithm>
#include <array>
#include <bit>

#include <kth/infrastructure/utility/pseudo_random.hpp>

namespace kth {

namespace {

uint32_t load32(uint8_t const* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

uint64_t load64(uint8_t const* p) {
    return uint64_t(load32(p)) | uint64_t(load32(p + 4)) << 32;
}

void store32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
    p[2] = uint8_t(v >> 16);
    p[3] = uint8_t(v >> 24);
}

void store64(uint8_t* p, uint64_t v) {
    store32(p, uint32_t(v));
    store32(p + 4, uint32_t(v >> 32));
}

using chacha20_block = std::array<uint8_t, 64>;

void quarter_round(std::array<uint32_t, 16>& x, size_t a, size_t b, size_t c, size_t d) {
    x[a] += x[b]; x[d] = std::rotl(x[d] ^ x[a], 16);
    x[c] += x[d]; x[b] = std::rotl(x[b] ^ x[c], 12);
    x[a] += x[b]; x[d] = std::rotl(x[d] ^ x[a], 8);
    x[c] += x[d]; x[b] = std::rotl(x[b] ^ x[c], 7);
}

// RFC 8439 2.3: twenty rounds over the state, then the input added back in.
chacha20_block block_function(chacha20_key const& key, uint32_t counter,
    chacha20_nonce const& nonce) {
    std::array<uint32_t, 16> state{0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (size_t i = 0; i < 8; ++i) {
        state[4 + i] = load32(key.data() + 4 * i);
    }
    state[12] = counter;
    for (size_t i = 0; i < 3; ++i) {
        state[13 + i] = load32(nonce.data() + 4 * i);
    }

    auto working = state;
    for (int round = 0; round < 10; ++round) {
        quarter_round(working, 0, 4, 8, 12);
        quarter_round(working, 1, 5, 9, 13);
        quarter_round(working, 2, 6, 10, 14);
        quarter_round(working, 3, 7, 11, 15);
        quarter_round(working, 0, 5, 10, 15);
        quarter_round(working, 1, 6, 11, 12);
        quarter_round(working, 2, 7, 8, 13);
        quarter_round(working, 3, 4, 9, 14);
    }

    chacha20_block out;
    for (size_t i = 0; i < 16; ++i) {
        store32(out.data() + 4 * i, working[i] + state[i]);
    }
    pseudo_random::wipe(state);
    pseudo_random::wipe(working);
    return out;
}

// Poly1305 in three 44/44/42-bit limbs, the products in 128 bits. Every value
// derived from the key, the products and carries of a block and the reduction
// of finish() included, is kept in this state, so that it is wiped with it.
struct poly1305_state {
    using u128 = unsigned __int128;
    static constexpr uint64_t mask44 = (uint64_t{1} << 44) - 1;
    static constexpr uint64_t mask42 = (uint64_t{1} << 42) - 1;

    std::array<uint64_t, 3> r{};
    std::array<uint64_t, 3> h{};
    std::array<uint64_t, 2> pad{};
    std::array<u128, 3> products{};
    // s1, s2, the two words read, and the carry.
    std::array<uint64_t, 5> words{};
    // h - p, and the masks that choose between it and h.
    std::array<uint64_t, 5> reduced{};

    explicit poly1305_state(poly1305_key const& key) {
        // r is clamped as RFC 8439 2.5 requires.
        auto& t0 = words[2];
        auto& t1 = words[3];
        t0 = load64(key.data());
        t1 = load64(key.data() + 8);
        r[0] = t0 & 0xffc0fffffffULL;
        r[1] = ((t0 >> 44) | (t1 << 20)) & 0xfffffc0ffffULL;
        r[2] = (t1 >> 24) & 0x00ffffffc0fULL;
        pad[0] = load64(key.data() + 16);
        pad[1] = load64(key.data() + 24);
    }

    ~poly1305_state() {
        pseudo_random::wipe(r);
        pseudo_random::wipe(h);
        pseudo_random::wipe(pad);
        pseudo_random::wipe(products);
        pseudo_random::wipe(words);
        pseudo_random::wipe(reduced);
    }

    poly1305_state(poly1305_state const&) = delete;
    poly1305_state& operator=(poly1305_state const&) = delete;

    // One 16-byte block; `high` is the 2^128 bit a full block carries.
    void block(uint8_t const* m, uint64_t high) {
        auto& [s1, s2, t0, t1, carry] = words;
        auto& [d0, d1, d2] = products;
        s1 = r[1] * (5 << 2);
        s2 = r[2] * (5 << 2);
        t0 = load64(m);
        t1 = load64(m + 8);
        h[0] += t0 & mask44;
        h[1] += ((t0 >> 44) | (t1 << 20)) & mask44;
        h[2] += ((t1 >> 24) & mask42) | high;

        d0 = u128(h[0]) * r[0] + u128(h[1]) * s2 + u128(h[2]) * s1;
        d1 = u128(h[0]) * r[1] + u128(h[1]) * r[0] + u128(h[2]) * s2;
        d2 = u128(h[0]) * r[2] + u128(h[1]) * r[1] + u128(h[2]) * r[0];

        carry = uint64_t(d0 >> 44);
        h[0] = uint64_t(d0) & mask44;
        d1 += carry;
        carry = uint64_t(d1 >> 44);
        h[1] = uint64_t(d1) & mask44;
        d2 += carry;
        carry = uint64_t(d2 >> 42);
        h[2] = uint64_t(d2) & mask42;
        h[0] += carry * 5;
        carry = h[0] >> 44;
        h[0] &= mask44;
        h[1] += carry;
    }

    // The whole message, in one call: a short final block is padded here.
    void update(byte_span message) {
        auto const* m = message.data();
        auto remaining = message.size();
        for (; remaining >= 16; m += 16, remaining -= 16) {
            block(m, uint64_t{1} << 40);
        }
        if (remaining != 0) {
            // A short final block: a 1 byte after it, then zeros, and no high bit.
            std::array<uint8_t, 16> last{};
            std::copy_n(m, remaining, last.begin());
            last[remaining] = 1;
            block(last.data(), 0);
        }
    }

    poly1305_tag finish() {
        auto& t0 = words[2];
        auto& t1 = words[3];
        auto& carry = words[4];
        auto& [g0, g1, g2, use_g, use_h] = reduced;
        // Fully carry h.
        carry = h[1] >> 44;
        h[1] &= mask44;
        h[2] += carry;
        carry = h[2] >> 42;
        h[2] &= mask42;
        h[0] += carry * 5;
        carry = h[0] >> 44;
        h[0] &= mask44;
        h[1] += carry;
        carry = h[1] >> 44;
        h[1] &= mask44;
        h[2] += carry;
        carry = h[2] >> 42;
        h[2] &= mask42;
        h[0] += carry * 5;
        carry = h[0] >> 44;
        h[0] &= mask44;
        h[1] += carry;

        // g = h - p, kept when h >= p (no borrow), chosen without branching.
        g0 = h[0] + 5;
        carry = g0 >> 44;
        g0 &= mask44;
        g1 = h[1] + carry;
        carry = g1 >> 44;
        g1 &= mask44;
        g2 = h[2] + carry - (uint64_t{1} << 42);

        use_g = (g2 >> 63) - 1;   // all ones when g2 did not go negative
        g0 &= use_g;
        g1 &= use_g;
        g2 &= use_g;
        use_h = ~use_g;
        h[0] = (h[0] & use_h) | g0;
        h[1] = (h[1] & use_h) | g1;
        h[2] = (h[2] & use_h) | g2;

        // h + pad, modulo 2^128.
        t0 = pad[0];
        t1 = pad[1];
        h[0] += t0 & mask44;
        carry = h[0] >> 44;
        h[0] &= mask44;
        h[1] += (((t0 >> 44) | (t1 << 20)) & mask44) + carry;
        carry = h[1] >> 44;
        h[1] &= mask44;
        h[2] += ((t1 >> 24) & mask42) + carry;
        h[2] &= mask42;

        poly1305_tag tag;
        store64(tag.data(), h[0] | (h[1] << 44));
        store64(tag.data() + 8, (h[1] >> 20) | (h[2] << 24));
        return tag;
    }
};

// The data the AEAD tag covers (RFC 8439 2.8): the AAD and the ciphertext,
// each padded with zeros to 16 bytes, then both lengths as 64-bit
// little-endian numbers. Built whole, because Poly1305 pads only the end of
// the message it is given.
poly1305_tag aead_tag(poly1305_key const& key, byte_span aad, byte_span ciphertext) {
    data_chunk data;
    data.reserve(aad.size() + ciphertext.size() + 48);
    auto const pad = [&data] {
        data.resize(data.size() + (16 - data.size() % 16) % 16, 0);
    };
    data.insert(data.end(), aad.begin(), aad.end());
    pad();
    data.insert(data.end(), ciphertext.begin(), ciphertext.end());
    pad();
    std::array<uint8_t, 16> lengths;
    store64(lengths.data(), aad.size());
    store64(lengths.data() + 8, ciphertext.size());
    data.insert(data.end(), lengths.begin(), lengths.end());
    return poly1305(key, data);
}

// RFC 8439 2.6: the first 32 bytes of the key stream block at counter 0.
poly1305_key one_time_key(chacha20_key const& key, chacha20_nonce const& nonce) {
    auto block = block_function(key, 0, nonce);
    poly1305_key result;
    std::copy_n(block.begin(), result.size(), result.begin());
    pseudo_random::wipe(block);
    return result;
}

} // namespace

data_chunk chacha20_xor(chacha20_key const& key, uint32_t counter,
    chacha20_nonce const& nonce, byte_span data) {
    data_chunk out(data.begin(), data.end());
    for (size_t offset = 0; offset < out.size(); offset += 64, ++counter) {
        auto stream = block_function(key, counter, nonce);
        auto const n = std::min<size_t>(64, out.size() - offset);
        for (size_t i = 0; i < n; ++i) {
            out[offset + i] ^= stream[i];
        }
        pseudo_random::wipe(stream);
    }
    return out;
}

poly1305_tag poly1305(poly1305_key const& key, byte_span message) {
    poly1305_state mac(key);
    mac.update(message);
    return mac.finish();
}

data_chunk chacha20_poly1305_encrypt(chacha20_key const& key, chacha20_nonce const& nonce,
    byte_span aad, byte_span plaintext) {
    auto mac_key = one_time_key(key, nonce);
    auto out = chacha20_xor(key, 1, nonce, plaintext);
    auto const tag = aead_tag(mac_key, aad, out);
    pseudo_random::wipe(mac_key);
    out.insert(out.end(), tag.begin(), tag.end());
    return out;
}

std::expected<data_chunk, chacha20_poly1305_error> chacha20_poly1305_decrypt(
    chacha20_key const& key, chacha20_nonce const& nonce, byte_span aad,
    byte_span ciphertext_and_tag) {
    if (ciphertext_and_tag.size() < poly1305_tag_size) {
        return std::unexpected(chacha20_poly1305_error::truncated);
    }
    auto const ciphertext = ciphertext_and_tag.first(ciphertext_and_tag.size() - poly1305_tag_size);
    auto const received = ciphertext_and_tag.last(poly1305_tag_size);

    auto mac_key = one_time_key(key, nonce);
    auto expected = aead_tag(mac_key, aad, ciphertext);
    pseudo_random::wipe(mac_key);

    // Every byte is compared, so the time taken does not show where they
    // differ. The expected tag is wiped whatever the outcome: a refused frame
    // must not leave the tag that would have authenticated it.
    uint8_t difference = 0;
    for (size_t i = 0; i < poly1305_tag_size; ++i) {
        difference |= uint8_t(expected[i] ^ received[i]);
    }
    pseudo_random::wipe(expected);
    if (difference != 0) {
        return std::unexpected(chacha20_poly1305_error::authentication);
    }
    return chacha20_xor(key, 1, nonce, ciphertext);
}

} // namespace kth
