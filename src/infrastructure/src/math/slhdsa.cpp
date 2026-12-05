// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/infrastructure/math/slhdsa.hpp>

#include <algorithm>
#include <array>
#include <cstdint>

#include <crypto/sha256.h>

// The names in comments (PK.seed, ADRS, F, H, T, H_msg, base_2b) and the
// algorithm numbers are those of NIST FIPS 205.

namespace kth::slhdsa128s {

namespace {

// The parameters of SLH-DSA-SHA2-128s (FIPS 205, Table 2).
constexpr size_t n = 16;                    // bytes of a hash value
constexpr size_t hypertree_layers = 7;      // d
constexpr size_t tree_height = 9;           // h', of each tree of the hypertree
constexpr size_t fors_trees = 14;           // k
constexpr size_t fors_height = 12;          // a
constexpr size_t wots_digit_bits = 4;       // lg_w
constexpr size_t wots_message_digits = 32;  // len_1
constexpr size_t wots_checksum_digits = 3;  // len_2
constexpr size_t wots_digits = wots_message_digits + wots_checksum_digits;
constexpr uint32_t wots_max_digit = (1u << wots_digit_bits) - 1;
constexpr size_t message_digest_size = 30;  // m

constexpr size_t fors_message_size = 21;    // ceil(k * a / 8)
constexpr size_t tree_index_size = 7;       // ceil((h - h') / 8)
constexpr size_t leaf_index_size = 2;       // ceil(h' / 8)
constexpr uint64_t tree_index_mask = (uint64_t(1) << (tree_height * (hypertree_layers - 1))) - 1;
constexpr uint32_t leaf_index_mask = (1u << tree_height) - 1;

constexpr size_t fors_signature_size = fors_trees * (1 + fors_height) * n;
constexpr size_t wots_signature_size = wots_digits * n;
constexpr size_t xmss_signature_size = wots_signature_size + tree_height * n;

static_assert(public_key_size == 2 * n);
static_assert(signature_size == n + fors_signature_size + hypertree_layers * xmss_signature_size);
static_assert(message_digest_size == fors_message_size + tree_index_size + leaf_index_size);
static_assert(fors_message_size * 8 == fors_trees * fors_height);
static_assert(n * 8 == wots_message_digits * wots_digit_bits);

using node = std::array<uint8_t, n>;

enum class address_type : uint8_t {
    wots_hash = 0,
    wots_public_key = 1,
    tree = 2,
    fors_tree = 3,
    fors_roots = 4,
};

// Where in the whole structure a hash is computed, so that no two hashes take
// the same input. This is ADRS in the 22 bytes the SHA-2 parameter sets hash:
// one byte of layer, eight of tree, one of type, and three words whose meaning
// depends on the type.
struct address {
    std::array<uint8_t, 22> bytes{};

    void set_layer(uint32_t layer) {
        bytes[0] = uint8_t(layer);
    }

    void set_tree(uint64_t tree) {
        for (size_t i = 0; i < 8; ++i) {
            bytes[1 + i] = uint8_t(tree >> (8 * (7 - i)));
        }
    }

    // Changing the type clears the three words that follow it.
    void set_type(address_type type) {
        bytes[9] = uint8_t(type);
        std::fill(bytes.begin() + 10, bytes.end(), uint8_t(0));
    }

    void set_key_pair(uint32_t key_pair) {
        set_word(10, key_pair);
    }

    // The chain of a WOTS+ signature, or the height in a tree.
    void set_chain_or_height(uint32_t value) {
        set_word(14, value);
    }

    // The position in a WOTS+ chain, or the index in a layer of a tree.
    void set_hash_or_index(uint32_t value) {
        set_word(18, value);
    }

private:
    void set_word(size_t at, uint32_t value) {
        bytes[at] = uint8_t(value >> 24);
        bytes[at + 1] = uint8_t(value >> 16);
        bytes[at + 2] = uint8_t(value >> 8);
        bytes[at + 3] = uint8_t(value);
    }
};

// F, H and T: the first n bytes of
// SHA-256(PK.seed || 48 zero bytes || ADRS || data).
// PK.seed and the zeros fill one block of SHA-256, hashed here once.
struct tweaked_hash {
    explicit
    tweaked_hash(byte_span public_seed) {
        std::array<uint8_t, 64 - n> const zeros{};
        seeded_.Write(public_seed.data(), public_seed.size());
        seeded_.Write(zeros.data(), zeros.size());
    }

    [[nodiscard]]
    node operator()(address const& where, byte_span data) const {
        return (*this)(where, data, byte_span{});
    }

    [[nodiscard]]
    node operator()(address const& where, byte_span first, byte_span second) const {
        auto hasher = seeded_;
        hasher.Write(where.bytes.data(), where.bytes.size());
        hasher.Write(first.data(), first.size());
        hasher.Write(second.data(), second.size());
        std::array<uint8_t, CSHA256::OUTPUT_SIZE> digest;
        hasher.Finalize(digest.data());
        node out;
        std::copy_n(digest.begin(), n, out.begin());
        return out;
    }

private:
    CSHA256 seeded_;
};

// H_msg: MGF1-SHA-256(R || PK.seed || SHA-256(R || PK.seed || PK.root || M), m).
// M is the message as slh_verify frames it: a zero byte, the size of the
// context, the context and the message. m is shorter than one output of
// SHA-256, so MGF1 is a single hash, with its counter at zero.
std::array<uint8_t, message_digest_size> message_digest(byte_span randomizer, byte_span public_key, byte_span context, byte_span message) {
    std::array<uint8_t, 2> const frame{uint8_t(0), uint8_t(context.size())};
    std::array<uint8_t, CSHA256::OUTPUT_SIZE> inner;
    CSHA256()
        .Write(randomizer.data(), randomizer.size())
        .Write(public_key.data(), public_key.size())
        .Write(frame.data(), frame.size())
        .Write(context.data(), context.size())
        .Write(message.data(), message.size())
        .Finalize(inner.data());

    std::array<uint8_t, 4> const counter{};
    std::array<uint8_t, CSHA256::OUTPUT_SIZE> outer;
    CSHA256()
        .Write(randomizer.data(), randomizer.size())
        .Write(public_key.data(), n)
        .Write(inner.data(), inner.size())
        .Write(counter.data(), counter.size())
        .Finalize(outer.data());

    std::array<uint8_t, message_digest_size> out;
    std::copy_n(outer.begin(), message_digest_size, out.begin());
    return out;
}

// base_2b (Algorithm 4): the first N groups of `bits` bits of `data`, each as
// an integer, the most significant bit first.
template <size_t N>
constexpr std::array<uint32_t, N> digits(byte_span data, size_t bits) {
    std::array<uint32_t, N> out{};
    size_t in = 0;
    size_t pending = 0;
    uint32_t total = 0;
    for (auto& digit : out) {
        while (pending < bits) {
            total = (total << 8) | data[in];
            ++in;
            pending += 8;
        }
        pending -= bits;
        digit = (total >> pending) & ((1u << bits) - 1);
    }
    return out;
}

constexpr uint64_t big_endian(byte_span data) {
    uint64_t out = 0;
    for (auto const byte : data) {
        out = (out << 8) | byte;
    }
    return out;
}

// The root of a Merkle tree, from one of its leaves and the sibling of every
// node on the way up. `index` is the leaf's position in its layer and `where`
// names the tree, with its type already set.
node root_from_path(tweaked_hash const& hash, address where, node current, uint32_t index, byte_span path, size_t height) {
    for (size_t level = 0; level < height; ++level) {
        auto const sibling = path.subspan(level * n, n);
        auto const is_right_child = (index & 1) != 0;
        index >>= 1;
        where.set_chain_or_height(uint32_t(level + 1));
        where.set_hash_or_index(index);
        current = is_right_child ? hash(where, sibling, current) : hash(where, current, sibling);
    }
    return current;
}

// fors_pkFromSig (Algorithm 17). `where` names the key pair that signed, with
// the type fors_tree.
node fors_public_key(tweaked_hash const& hash, address where, byte_span signature, byte_span fors_message) {
    auto const indices = digits<fors_trees>(fors_message, fors_height);
    std::array<uint8_t, fors_trees * n> roots;
    for (size_t tree = 0; tree < fors_trees; ++tree) {
        auto const tree_signature = signature.subspan(tree * (1 + fors_height) * n, (1 + fors_height) * n);
        auto const index = uint32_t(tree << fors_height) + indices[tree];
        where.set_chain_or_height(0);
        where.set_hash_or_index(index);
        auto const leaf = hash(where, tree_signature.first(n));
        auto const root = root_from_path(hash, where, leaf, index, tree_signature.subspan(n), fors_height);
        std::copy(root.begin(), root.end(), roots.begin() + tree * n);
    }
    auto const key_pair = where;
    where.set_type(address_type::fors_roots);
    std::copy_n(key_pair.bytes.begin() + 10, 4, where.bytes.begin() + 10);
    return hash(where, roots);
}

// wots_pkFromSig (Algorithm 8). `where` names the key pair that signed, with
// the type wots_hash.
node wots_public_key(tweaked_hash const& hash, address where, byte_span signature, node const& message) {
    auto const message_digits = digits<wots_message_digits>(message, wots_digit_bits);
    uint32_t checksum = 0;
    for (auto const digit : message_digits) {
        checksum += wots_max_digit - digit;
    }

    std::array<uint8_t, wots_digits * n> ends;
    for (size_t chain = 0; chain < wots_digits; ++chain) {
        auto const digit = chain < wots_message_digits
            ? message_digits[chain]
            : (checksum >> (wots_digit_bits * (wots_digits - 1 - chain))) & wots_max_digit;

        // chain (Algorithm 5): from where the signer stopped to the end.
        where.set_chain_or_height(uint32_t(chain));
        node current;
        std::copy_n(signature.begin() + chain * n, n, current.begin());
        for (auto step = digit; step < wots_max_digit; ++step) {
            where.set_hash_or_index(step);
            current = hash(where, current);
        }
        std::copy(current.begin(), current.end(), ends.begin() + chain * n);
    }

    auto const key_pair = where;
    where.set_type(address_type::wots_public_key);
    std::copy_n(key_pair.bytes.begin() + 10, 4, where.bytes.begin() + 10);
    return hash(where, ends);
}

// xmss_pkFromSig (Algorithm 11). `where` names the tree.
node xmss_root(tweaked_hash const& hash, address where, uint32_t leaf_index, byte_span signature, node const& message) {
    where.set_type(address_type::wots_hash);
    where.set_key_pair(leaf_index);
    auto const leaf = wots_public_key(hash, where, signature.first(wots_signature_size), message);
    where.set_type(address_type::tree);
    return root_from_path(hash, where, leaf, leaf_index, signature.subspan(wots_signature_size), tree_height);
}

} // namespace

bool verify(byte_span public_key, byte_span signature, byte_span message, byte_span context) {
    if (public_key.size() != public_key_size || signature.size() != signature_size || context.size() > max_context_size) {
        return false;
    }

    // slh_verify_internal (Algorithm 20).
    auto const randomizer = signature.first(n);
    auto const fors_signature = signature.subspan(n, fors_signature_size);
    auto const hypertree_signature = signature.subspan(n + fors_signature_size);

    auto const digest = message_digest(randomizer, public_key, context, message);
    auto const digest_bytes = byte_span{digest};
    auto const fors_message = digest_bytes.first(fors_message_size);
    auto tree_index = big_endian(digest_bytes.subspan(fors_message_size, tree_index_size)) & tree_index_mask;
    auto leaf_index = uint32_t(big_endian(digest_bytes.subspan(fors_message_size + tree_index_size, leaf_index_size))) & leaf_index_mask;

    tweaked_hash const hash(public_key.first(n));

    address where;
    where.set_tree(tree_index);
    where.set_type(address_type::fors_tree);
    where.set_key_pair(leaf_index);
    auto current = fors_public_key(hash, where, fors_signature, fors_message);

    // ht_verify (Algorithm 13): each tree signs the root of the one below it.
    for (size_t layer = 0; layer < hypertree_layers; ++layer) {
        address tree;
        tree.set_layer(uint32_t(layer));
        tree.set_tree(tree_index);
        current = xmss_root(hash, tree, leaf_index, hypertree_signature.subspan(layer * xmss_signature_size, xmss_signature_size), current);
        leaf_index = uint32_t(tree_index) & leaf_index_mask;
        tree_index >>= tree_height;
    }

    return std::ranges::equal(current, public_key.subspan(n));
}

} // namespace kth::slhdsa128s
