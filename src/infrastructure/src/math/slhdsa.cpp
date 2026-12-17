// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/infrastructure/math/slhdsa.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>

#include <crypto/sha256.h>

#if defined(KTH_SIGVERIFY_TURBO_BATCH)
#include <secp256k1_turbo/deferred.hpp>
#endif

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
static_assert(secret_key_size == 4 * n);
static_assert(seed_size == n);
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
    wots_secret = 5,
    fors_secret = 6,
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

    // This address with another type and the same key pair.
    [[nodiscard]]
    address retyped(address_type type) const {
        auto out = *this;
        out.set_type(type);
        std::copy_n(bytes.begin() + 10, 4, out.bytes.begin() + 10);
        return out;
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
// Clears a secret value once it is of no more use. The volatile pointer keeps
// the compiler from dropping the writes.
template <typename T>
    requires std::is_trivially_copyable_v<T>
void wipe(T& value) {
    auto volatile* bytes = reinterpret_cast<uint8_t volatile*>(&value);
    for (size_t i = 0; i < sizeof(T); ++i) {
        bytes[i] = 0;
    }
}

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

    // The same for `secret` data: nothing of it stays in the hasher, which
    // buffers its input, nor in the part of the digest that is not returned.
    // The caller clears what it gets.
    [[nodiscard]]
    node of_secret(address const& where, byte_span secret) const {
        auto hasher = seeded_;
        hasher.Write(where.bytes.data(), where.bytes.size());
        hasher.Write(secret.data(), secret.size());
        std::array<uint8_t, CSHA256::OUTPUT_SIZE> digest;
        hasher.Finalize(digest.data());
        node out;
        std::copy_n(digest.begin(), n, out.begin());
        wipe(hasher);
        wipe(digest);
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

// What the message digest selects: the message the FORS key signs, and the
// tree and the leaf of the hypertree whose FORS key that is.
struct selection {
    std::array<uint8_t, fors_message_size> fors_message;
    uint64_t tree_index;
    uint32_t leaf_index;
};

selection select(std::array<uint8_t, message_digest_size> const& digest) {
    auto const bytes = byte_span{digest};
    selection out;
    std::copy_n(digest.begin(), fors_message_size, out.fors_message.begin());
    out.tree_index = big_endian(bytes.subspan(fors_message_size, tree_index_size)) & tree_index_mask;
    out.leaf_index = uint32_t(big_endian(bytes.subspan(fors_message_size + tree_index_size, leaf_index_size))) & leaf_index_mask;
    return out;
}

// chain (Algorithm 5): `steps` applications of F from position `from` of the
// chain `where` names.
node chain(tweaked_hash const& hash, address where, node current, uint32_t from, uint32_t steps) {
    for (auto step = from; step < from + steps; ++step) {
        where.set_hash_or_index(step);
        current = hash(where, current);
    }
    return current;
}

// How far the signer walks each WOTS+ chain for `message`: its digits, and
// the digits of their checksum.
std::array<uint32_t, wots_digits> wots_chain_lengths(node const& message) {
    auto const message_digits = digits<wots_message_digits>(message, wots_digit_bits);
    uint32_t checksum = 0;
    for (auto const digit : message_digits) {
        checksum += wots_max_digit - digit;
    }
    std::array<uint32_t, wots_digits> out;
    for (size_t at = 0; at < wots_digits; ++at) {
        out[at] = at < wots_message_digits
            ? message_digits[at]
            : (checksum >> (wots_digit_bits * (wots_digits - 1 - at))) & wots_max_digit;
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
    return hash(where.retyped(address_type::fors_roots), roots);
}

// wots_pkFromSig (Algorithm 8). `where` names the key pair that signed, with
// the type wots_hash.
node wots_public_key(tweaked_hash const& hash, address where, byte_span signature, node const& message) {
    auto const lengths = wots_chain_lengths(message);
    std::array<uint8_t, wots_digits * n> ends;
    for (size_t at = 0; at < wots_digits; ++at) {
        // From where the signer stopped to the end of the chain.
        where.set_chain_or_height(uint32_t(at));
        node start;
        std::copy_n(signature.begin() + at * n, n, start.begin());
        auto const end = chain(hash, where, start, lengths[at], wots_max_digit - lengths[at]);
        std::copy(end.begin(), end.end(), ends.begin() + at * n);
    }
    return hash(where.retyped(address_type::wots_public_key), ends);
}

// xmss_pkFromSig (Algorithm 11). `where` names the tree.
node xmss_root(tweaked_hash const& hash, address where, uint32_t leaf_index, byte_span signature, node const& message) {
    where.set_type(address_type::wots_hash);
    where.set_key_pair(leaf_index);
    auto const leaf = wots_public_key(hash, where, signature.first(wots_signature_size), message);
    where.set_type(address_type::tree);
    return root_from_path(hash, where, leaf, leaf_index, signature.subspan(wots_signature_size), tree_height);
}

// Signing. Every secret value is the output of the tweaked hash over SK.seed
// at an address of its own (PRF), so the secret key takes sixteen bytes.

// wots_pkGen (Algorithm 6). `where` names the key pair, with the type
// wots_hash.
node wots_generate_public_key(tweaked_hash const& hash, address where, byte_span secret_seed) {
    auto secret_where = where.retyped(address_type::wots_secret);
    std::array<uint8_t, wots_digits * n> ends;
    for (size_t at = 0; at < wots_digits; ++at) {
        secret_where.set_chain_or_height(uint32_t(at));
        where.set_chain_or_height(uint32_t(at));
        auto start = hash.of_secret(secret_where, secret_seed);
        auto const end = chain(hash, where, start, 0, wots_max_digit);
        wipe(start);
        std::copy(end.begin(), end.end(), ends.begin() + at * n);
    }
    return hash(where.retyped(address_type::wots_public_key), ends);
}

// wots_sign (Algorithm 7), into `out`. `where` names the key pair, with the
// type wots_hash.
void wots_sign(tweaked_hash const& hash, address where, byte_span secret_seed, node const& message, std::span<uint8_t, wots_signature_size> out) {
    auto const lengths = wots_chain_lengths(message);
    auto secret_where = where.retyped(address_type::wots_secret);
    for (size_t at = 0; at < wots_digits; ++at) {
        secret_where.set_chain_or_height(uint32_t(at));
        where.set_chain_or_height(uint32_t(at));
        auto start = hash.of_secret(secret_where, secret_seed);
        auto const stop = chain(hash, where, start, 0, lengths[at]);
        wipe(start);
        std::copy(stop.begin(), stop.end(), out.begin() + at * n);
    }
}

// xmss_node (Algorithm 9): the node `index` of the layer `height` of the tree
// `where` names.
node xmss_node(tweaked_hash const& hash, address where, byte_span secret_seed, uint32_t index, size_t height) {
    if (height == 0) {
        where.set_type(address_type::wots_hash);
        where.set_key_pair(index);
        return wots_generate_public_key(hash, where, secret_seed);
    }
    auto const left = xmss_node(hash, where, secret_seed, 2 * index, height - 1);
    auto const right = xmss_node(hash, where, secret_seed, 2 * index + 1, height - 1);
    where.set_type(address_type::tree);
    where.set_chain_or_height(uint32_t(height));
    where.set_hash_or_index(index);
    return hash(where, left, right);
}

// xmss_sign (Algorithm 10), into `out`: the WOTS+ signature of `message` by
// the leaf `leaf_index`, and the sibling of every node from that leaf up.
// `where` names the tree.
void xmss_sign(tweaked_hash const& hash, address where, byte_span secret_seed, uint32_t leaf_index, node const& message, std::span<uint8_t, xmss_signature_size> out) {
    for (size_t level = 0; level < tree_height; ++level) {
        auto const sibling = xmss_node(hash, where, secret_seed, (leaf_index >> level) ^ 1u, level);
        std::copy(sibling.begin(), sibling.end(), out.begin() + wots_signature_size + level * n);
    }
    where.set_type(address_type::wots_hash);
    where.set_key_pair(leaf_index);
    wots_sign(hash, where, secret_seed, message, out.first<wots_signature_size>());
}

// fors_skGen (Algorithm 14). `where` names the key pair, with the type
// fors_tree.
node fors_secret_value(tweaked_hash const& hash, address const& where, byte_span secret_seed, uint32_t index) {
    auto secret_where = where.retyped(address_type::fors_secret);
    secret_where.set_hash_or_index(index);
    return hash.of_secret(secret_where, secret_seed);
}

// fors_node (Algorithm 15): the node `index` of the layer `height`, counted
// across the trees of the key pair `where` names.
node fors_node(tweaked_hash const& hash, address where, byte_span secret_seed, uint32_t index, size_t height) {
    if (height == 0) {
        auto secret = fors_secret_value(hash, where, secret_seed, index);
        where.set_chain_or_height(0);
        where.set_hash_or_index(index);
        auto const leaf = hash(where, secret);
        wipe(secret);
        return leaf;
    }
    auto const left = fors_node(hash, where, secret_seed, 2 * index, height - 1);
    auto const right = fors_node(hash, where, secret_seed, 2 * index + 1, height - 1);
    where.set_chain_or_height(uint32_t(height));
    where.set_hash_or_index(index);
    return hash(where, left, right);
}

// fors_sign (Algorithm 16), into `out`: of each tree, the secret value the
// message selects and the sibling of every node from it up. `where` names the
// key pair, with the type fors_tree.
void fors_sign(tweaked_hash const& hash, address const& where, byte_span secret_seed, byte_span fors_message, std::span<uint8_t, fors_signature_size> out) {
    auto const indices = digits<fors_trees>(fors_message, fors_height);
    for (size_t tree = 0; tree < fors_trees; ++tree) {
        auto const tree_out = out.subspan(tree * (1 + fors_height) * n, (1 + fors_height) * n);
        auto const revealed = fors_secret_value(hash, where, secret_seed, uint32_t(tree << fors_height) + indices[tree]);
        std::copy(revealed.begin(), revealed.end(), tree_out.begin());
        for (size_t level = 0; level < fors_height; ++level) {
            auto const sibling_index = uint32_t(tree << (fors_height - level)) + ((indices[tree] >> level) ^ 1u);
            auto const sibling = fors_node(hash, where, secret_seed, sibling_index, level);
            std::copy(sibling.begin(), sibling.end(), tree_out.begin() + (1 + level) * n);
        }
    }
}

// PRF_msg: the first n bytes of HMAC-SHA-256(SK.prf, randomness || M), with M
// the message as slh_sign frames it.
node message_randomizer(byte_span secret_prf, byte_span randomness, byte_span context, byte_span message) {
    std::array<uint8_t, 64> inner_pad;
    std::array<uint8_t, 64> outer_pad;
    inner_pad.fill(0x36);
    outer_pad.fill(0x5c);
    for (size_t i = 0; i < secret_prf.size(); ++i) {
        inner_pad[i] ^= secret_prf[i];
        outer_pad[i] ^= secret_prf[i];
    }

    std::array<uint8_t, 2> const frame{uint8_t(0), uint8_t(context.size())};
    std::array<uint8_t, CSHA256::OUTPUT_SIZE> inner;
    CSHA256 inner_hasher;
    inner_hasher
        .Write(inner_pad.data(), inner_pad.size())
        .Write(randomness.data(), randomness.size())
        .Write(frame.data(), frame.size())
        .Write(context.data(), context.size())
        .Write(message.data(), message.size())
        .Finalize(inner.data());

    std::array<uint8_t, CSHA256::OUTPUT_SIZE> outer;
    CSHA256 outer_hasher;
    outer_hasher
        .Write(outer_pad.data(), outer_pad.size())
        .Write(inner.data(), inner.size())
        .Finalize(outer.data());

    wipe(inner_pad);
    wipe(outer_pad);
    wipe(inner_hasher);
    wipe(outer_hasher);

    node out;
    std::copy_n(outer.begin(), n, out.begin());
    return out;
}

// slh_sign_internal (Algorithm 19), with the message framed as slh_sign
// (Algorithm 22) does.
std::optional<signature_bytes> sign_with(std::span<uint8_t const, secret_key_size> key, byte_span message, byte_span context, byte_span randomness) {
    if (context.size() > max_context_size) {
        return std::nullopt;
    }
    auto const secret_seed = byte_span{key}.first(n);
    auto const secret_prf = byte_span{key}.subspan(n, n);
    auto const public_key = byte_span{key}.subspan(2 * n);

    std::optional<signature_bytes> result{std::in_place};
    auto const out = std::span<uint8_t, signature_size>{*result};
    auto const fors_out = out.subspan<n, fors_signature_size>();
    auto const hypertree_out = out.subspan(n + fors_signature_size);

    auto const randomizer = message_randomizer(secret_prf, randomness, context, message);
    std::copy(randomizer.begin(), randomizer.end(), out.begin());

    auto const selected = select(message_digest(randomizer, public_key, context, message));
    auto tree_index = selected.tree_index;
    auto leaf_index = selected.leaf_index;

    tweaked_hash const hash(public_key.first(n));

    address where;
    where.set_tree(tree_index);
    where.set_type(address_type::fors_tree);
    where.set_key_pair(leaf_index);
    fors_sign(hash, where, secret_seed, selected.fors_message, fors_out);
    auto current = fors_public_key(hash, where, fors_out, selected.fors_message);

    // ht_sign (Algorithm 12): each tree signs the root of the one below it.
    for (size_t layer = 0; layer < hypertree_layers; ++layer) {
        address tree;
        tree.set_layer(uint32_t(layer));
        tree.set_tree(tree_index);
        auto const layer_out = hypertree_out.subspan(layer * xmss_signature_size).first<xmss_signature_size>();
        xmss_sign(hash, tree, secret_seed, leaf_index, current, layer_out);
        current = xmss_root(hash, tree, leaf_index, layer_out, current);
        leaf_index = uint32_t(tree_index) & leaf_index_mask;
        tree_index >>= tree_height;
    }

    // The top root is PK.root for a well-formed key. For another one the
    // signature would verify under no public key the caller holds.
    if ( ! std::ranges::equal(current, public_key.subspan(n))) {
        return std::nullopt;
    }
    return result;
}

} // namespace

key_pair generate_key_pair(seed secret_seed, seed secret_prf, seed public_seed) {
    // slh_keygen_internal (Algorithm 18): PK.root is the root of the top tree.
    tweaked_hash const hash(public_seed);
    address top;
    top.set_layer(uint32_t(hypertree_layers - 1));
    auto const root = xmss_node(hash, top, secret_seed, 0, tree_height);

    key_pair out;
    std::copy(public_seed.begin(), public_seed.end(), out.public_key.begin());
    std::copy(root.begin(), root.end(), out.public_key.begin() + n);
    std::copy(secret_seed.begin(), secret_seed.end(), out.secret_key.begin());
    std::copy(secret_prf.begin(), secret_prf.end(), out.secret_key.begin() + n);
    std::copy(out.public_key.begin(), out.public_key.end(), out.secret_key.begin() + 2 * n);
    return out;
}

std::optional<signature_bytes> sign(std::span<uint8_t const, secret_key_size> key, byte_span message, byte_span context) {
    // The deterministic variant takes PK.seed where the hedged one takes
    // random bytes.
    return sign_with(key, message, context, byte_span{key}.subspan(2 * n, n));
}

std::optional<signature_bytes> sign(std::span<uint8_t const, secret_key_size> key, byte_span message, byte_span context, seed randomness) {
    return sign_with(key, message, context, randomness);
}

namespace {

bool verify_now(byte_span public_key, byte_span signature, byte_span message, byte_span context);

#if defined(KTH_SIGVERIFY_TURBO_BATCH)
// What a signature of a script is verified over: its signature hash.
constexpr size_t deferrable_message_size = 32;

// The verifier the collection of deferred checks falls back on.
bool verify_deferred(uint8_t const* public_key, uint8_t const* message, uint8_t const* signature) {
    return verify_now({public_key, public_key_size}, {signature, signature_size}, {message, deferrable_message_size}, {});
}
#endif

} // namespace

bool verify(byte_span public_key, byte_span signature, byte_span message, byte_span context) {
    if (public_key.size() != public_key_size || signature.size() != signature_size || context.size() > max_context_size) {
        return false;
    }

#if defined(KTH_SIGVERIFY_TURBO_BATCH)
    // Deferred: the interpreter only allows this where a failure is final, and
    // the collection takes the check only when a GPU is there to verify it.
    if (message.size() == deferrable_message_size && context.empty() && secp256k1_turbo::deferred::allowed() &&
        secp256k1_turbo::deferred::record_slhdsa128s(public_key.data(), message.data(), signature.data(), verify_deferred)) {
        return true;
    }
#endif

    return verify_now(public_key, signature, message, context);
}

namespace {

// The sizes are checked by the caller.
bool verify_now(byte_span public_key, byte_span signature, byte_span message, byte_span context) {
    // slh_verify_internal (Algorithm 20).
    auto const randomizer = signature.first(n);
    auto const fors_signature = signature.subspan(n, fors_signature_size);
    auto const hypertree_signature = signature.subspan(n + fors_signature_size);

    auto const selected = select(message_digest(randomizer, public_key, context, message));
    auto const& fors_message = selected.fors_message;
    auto tree_index = selected.tree_index;
    auto leaf_index = selected.leaf_index;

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

} // namespace

} // namespace kth::slhdsa128s
