// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Verification of SLH-DSA-SHA2-128s signatures (NIST FIPS 205) on the GPU, one
// thread per signature. It follows kernel_core.h, which it needs for its
// SHA-256 and its types: the same source is CUDA device code and plain C++ for
// the host reference of the tests.
//
// What is verified is slh_verify (Algorithm 24) of a message of 32 bytes with
// an empty context: the form in which a script signs, where the message is a
// hash. A record is the public key, the message and the signature one after
// another, as their bytes are.
//
// A verification is about 2,200 compressions of SHA-256 and nothing else: F
// and H fit one block after the block of PK.seed, whose state is computed once
// per signature. The words of a hash are kept as SHA-256 gives them, so no
// byte is moved between one hash and the next.

#ifndef KTH_SECP256K1_TURBO_GPU_KERNEL_SLHDSA_H
#define KTH_SECP256K1_TURBO_GPU_KERNEL_SLHDSA_H

#include "kernel_core.h"

// The parameters of SLH-DSA-SHA2-128s (FIPS 205, Table 2): n = 16, h = 63,
// d = 7, h' = 9, a = 12, k = 14, lg_w = 4, m = 30.
#define SLH_N_WORDS 4            // a hash value, in words
#define SLH_LAYERS 7             // d
#define SLH_TREE_HEIGHT 9        // h'
#define SLH_FORS_TREES 14        // k
#define SLH_FORS_HEIGHT 12       // a
#define SLH_WOTS_DIGITS 35       // len = 32 of the message and 3 of the checksum
#define SLH_WOTS_MAX_DIGIT 15u   // w - 1
#define SLH_T_WOTS_BLOCKS 10     // blocks of T over the 35 ends of the chains

// A record, in words: public key (PK.seed, PK.root), message, signature
// (R, the FORS signature, the seven XMSS signatures).
#define SLH_RECORD_BYTES (32 + 32 + 7856)
#define SLH_RECORD_WORDS (SLH_RECORD_BYTES / 4)
#define SLH_AT_KEY 0
#define SLH_AT_MESSAGE 8
#define SLH_AT_RANDOMIZER 16
#define SLH_AT_FORS 20
#define SLH_AT_HYPERTREE (SLH_AT_FORS + SLH_FORS_TREES * (1 + SLH_FORS_HEIGHT) * SLH_N_WORDS)
#define SLH_XMSS_WORDS ((SLH_WOTS_DIGITS + SLH_TREE_HEIGHT) * SLH_N_WORDS)

// ADRS types.
#define SLH_ADRS_WOTS_HASH 0u
#define SLH_ADRS_WOTS_PK 1u
#define SLH_ADRS_TREE 2u
#define SLH_ADRS_FORS_TREE 3u
#define SLH_ADRS_FORS_ROOTS 4u

struct slh_node { u32 w[SLH_N_WORDS]; };

// ADRS as the SHA-2 parameter sets hash it, in 22 bytes: one of layer, eight
// of tree, one of type and three words.
struct slh_adrs {
    u32 w0, w1;      // the layer and the first seven bytes of the tree
    u32 tree_low;    // the last byte of the tree
    u32 type, key_pair, chain, hash;
};

// The words of a record are big-endian in its bytes.
GPU_FN u32 slh_load(const GPU_GLOBAL u32* record, u32 word) {
    u32 const v = record[word];
    return GPU_BSWAP32(v);
}

GPU_FN void slh_set_tree(GPU_THREAD slh_adrs* a, u32 layer, u64 tree) {
    a->w0 = (layer << 24) | (u32)((tree >> 40) & 0xffffffu);
    a->w1 = (u32)(tree >> 8);
    a->tree_low = (u32)(tree & 0xffu);
}

// The first five words of the block that follows the block of PK.seed, and
// the top half of the sixth: the 22 bytes of ADRS.
GPU_FN void slh_adrs_words(const GPU_THREAD slh_adrs* a, GPU_THREAD u32* w) {
    w[0] = a->w0;
    w[1] = a->w1;
    w[2] = (a->tree_low << 24) | (a->type << 16) | (a->key_pair >> 16);
    w[3] = (a->key_pair << 16) | (a->chain >> 16);
    w[4] = (a->chain << 16) | (a->hash >> 16);
    w[5] = a->hash << 16;
}

// The block of F: ADRS and one node, 38 bytes after the block of PK.seed.
GPU_FN void slh_block_f(const GPU_THREAD slh_adrs* a, const GPU_THREAD slh_node* x, GPU_THREAD u32* w) {
    slh_adrs_words(a, w);
    w[5] |= x->w[0] >> 16;
    w[6] = (x->w[0] << 16) | (x->w[1] >> 16);
    w[7] = (x->w[1] << 16) | (x->w[2] >> 16);
    w[8] = (x->w[2] << 16) | (x->w[3] >> 16);
    w[9] = (x->w[3] << 16) | 0x8000u;
    w[10] = 0; w[11] = 0; w[12] = 0; w[13] = 0; w[14] = 0;
    w[15] = (64 + 38) * 8;
}

// The block of H: ADRS and two nodes, 54 bytes after the block of PK.seed.
GPU_FN void slh_block_h(const GPU_THREAD slh_adrs* a, const GPU_THREAD slh_node* l, const GPU_THREAD slh_node* r,
                        GPU_THREAD u32* w) {
    slh_adrs_words(a, w);
    w[5] |= l->w[0] >> 16;
    w[6] = (l->w[0] << 16) | (l->w[1] >> 16);
    w[7] = (l->w[1] << 16) | (l->w[2] >> 16);
    w[8] = (l->w[2] << 16) | (l->w[3] >> 16);
    w[9] = (l->w[3] << 16) | (r->w[0] >> 16);
    w[10] = (r->w[0] << 16) | (r->w[1] >> 16);
    w[11] = (r->w[1] << 16) | (r->w[2] >> 16);
    w[12] = (r->w[2] << 16) | (r->w[3] >> 16);
    w[13] = (r->w[3] << 16) | 0x8000u;
    w[14] = 0;
    w[15] = (64 + 54) * 8;
}

// Block `block` of T over `count` nodes: after the 22 bytes of ADRS every word
// is the low half of one word of the nodes and the high half of the next.
// `aw` is ADRS as slh_adrs_words gives it.
GPU_FN void slh_block_t(const GPU_THREAD u32* aw, const GPU_THREAD slh_node* nodes, int count, int block,
                        GPU_THREAD u32* w) {
    int const node_words = SLH_N_WORDS * count;
    int const data_bytes = 22 + 16 * count;
    int const blocks = (data_bytes + 9 + 63) / 64;
    for (int i = 0; i < 16; ++i) {
        int const j = block * 16 + i;
        u32 word;
        if (j < 5) {
            word = aw[j];
        } else {
            int const q = j - 6;
            u32 hi = 0;
            u32 lo = 0;
            if (j == 5) {
                hi = aw[5];
            } else if (q < node_words) {
                hi = nodes[q >> 2].w[q & 3] << 16;
            }
            if (q + 1 < node_words) {
                lo = nodes[(q + 1) >> 2].w[(q + 1) & 3] >> 16;
            } else if (q + 1 == node_words) {
                lo = 0x8000u;
            }
            word = hi | lo;
        }
        w[i] = word;
    }
    if (block == blocks - 1) w[15] = (u32)(64 + data_bytes) * 8;
}

GPU_FN void slh_start(GPU_THREAD u32* st, const GPU_THREAD u32* from) {
    for (int i = 0; i < 8; ++i) st[i] = from[i];
}

GPU_FN void slh_sha256_iv(GPU_THREAD u32* st) {
    st[0] = 0x6a09e667u; st[1] = 0xbb67ae85u; st[2] = 0x3c6ef372u; st[3] = 0xa54ff53au;
    st[4] = 0x510e527fu; st[5] = 0x9b05688cu; st[6] = 0x1f83d9abu; st[7] = 0x5be0cd19u;
}

// Byte i of a SHA-256 output held in words.
GPU_FN u32 slh_byte(const GPU_THREAD u32* words, int i) {
    return (words[i >> 2] >> (24 - 8 * (i & 3))) & 0xffu;
}

// Digit `at` of a WOTS+ message: one of its 32 digits of four bits, or one of
// the three of their checksum.
GPU_FN u32 slh_wots_digit(const GPU_THREAD slh_node* message, u32 checksum, int at) {
    if (at < 32) return (message->w[at >> 3] >> (28 - 4 * (at & 7))) & SLH_WOTS_MAX_DIGIT;
    return (checksum >> (4 * (SLH_WOTS_DIGITS - 1 - at))) & SLH_WOTS_MAX_DIGIT;
}

// What is left of a verification once the message is hashed: `digest` is the
// output of H_msg, whose first 30 bytes count. It reads the public key and the
// signature from the record, and nothing of its message. 1 when the signature
// verifies, 0 when it does not.
GPU_FN u32 gpu_slhdsa128s_verify_digest(const GPU_GLOBAL u32* record, const GPU_THREAD u32* digest) {
    u32 w[16];
    u32 st[8];
    u32 key[8];
    for (int i = 0; i < 8; ++i) key[i] = slh_load(record, SLH_AT_KEY + i);

    // What the digest selects: 21 bytes for FORS, 7 of tree and 2 of leaf.
    u64 tree_index = 0;
    for (int i = 21; i < 28; ++i) tree_index = (tree_index << 8) | slh_byte(digest, i);
    tree_index &= (((u64)1) << (SLH_TREE_HEIGHT * (SLH_LAYERS - 1))) - 1;
    u32 leaf_index = ((slh_byte(digest, 28) << 8) | slh_byte(digest, 29)) & ((1u << SLH_TREE_HEIGHT) - 1);

    // The state after the block of PK.seed and 48 zero bytes, where F, H and T
    // start.
    u32 seeded[8];
    slh_sha256_iv(seeded);
    for (int i = 0; i < 4; ++i) w[i] = key[i];
    for (int i = 4; i < 16; ++i) w[i] = 0;
    sha256_compress(seeded, w);

    slh_adrs adrs;
    slh_set_tree(&adrs, 0, tree_index);
    adrs.type = SLH_ADRS_FORS_TREE;
    adrs.key_pair = leaf_index;
    adrs.chain = 0;
    adrs.hash = 0;

    // fors_pkFromSig (Algorithm 17). Every signature does the same work here,
    // so the threads of a warp stay together.
    slh_node roots[SLH_FORS_TREES];
    for (int tree = 0; tree < SLH_FORS_TREES; ++tree) {
        // The twelve bits from bit 12 * tree of the digest.
        int const bit = SLH_FORS_HEIGHT * tree;
        int const byte = bit >> 3;
        u32 const three = (slh_byte(digest, byte) << 16) | (slh_byte(digest, byte + 1) << 8) | slh_byte(digest, byte + 2);
        u32 index = ((u32)tree << SLH_FORS_HEIGHT) + ((three >> (12 - (bit & 7))) & 0xfffu);

        u32 const at = SLH_AT_FORS + (u32)tree * (1 + SLH_FORS_HEIGHT) * SLH_N_WORDS;
        slh_node current;
        for (int i = 0; i < SLH_N_WORDS; ++i) current.w[i] = slh_load(record, at + i);
        adrs.chain = 0;
        adrs.hash = index;
        slh_block_f(&adrs, &current, w);
        slh_start(st, seeded);
        sha256_compress(st, w);
        for (int i = 0; i < SLH_N_WORDS; ++i) current.w[i] = st[i];

        for (int level = 0; level < SLH_FORS_HEIGHT; ++level) {
            slh_node left;
            slh_node right;
            u32 const is_right = index & 1u;
            for (int i = 0; i < SLH_N_WORDS; ++i) {
                u32 const sibling = slh_load(record, at + (u32)(1 + level) * SLH_N_WORDS + i);
                left.w[i] = is_right ? sibling : current.w[i];
                right.w[i] = is_right ? current.w[i] : sibling;
            }
            index >>= 1;
            adrs.chain = (u32)(level + 1);
            adrs.hash = index;
            slh_block_h(&adrs, &left, &right, w);
            slh_start(st, seeded);
            sha256_compress(st, w);
            for (int i = 0; i < SLH_N_WORDS; ++i) current.w[i] = st[i];
        }
        roots[tree] = current;
    }
    adrs.type = SLH_ADRS_FORS_ROOTS;
    adrs.chain = 0;
    adrs.hash = 0;
    u32 t_adrs[6];
    slh_adrs_words(&adrs, t_adrs);
    slh_start(st, seeded);
    for (int block = 0; block < 4; ++block) {
        slh_block_t(t_adrs, roots, SLH_FORS_TREES, block, w);
        sha256_compress(st, w);
    }
    slh_node current;
    for (int i = 0; i < SLH_N_WORDS; ++i) current.w[i] = st[i];

    // ht_verify (Algorithm 13), as one loop in which every pass is one
    // compression. The chains of WOTS+ are as long as the digits of what is
    // signed say, so two signatures do not walk the same number of steps; in a
    // loop per chain the threads of a warp would wait for the longest one at
    // every chain. Here each thread takes its next compression, whichever it
    // is, and they part only at the end, by the difference of their totals.
    u32 layer = 0;
    int phase = 0;           // 0: the chains, 1: the blocks of T, 2: the path up the tree
    int chain = 0;
    int t_block = 0;
    int level = 0;
    u32 step = 0;
    u32 checksum = 0;
    u32 index = 0;
    u32 fresh = 1;
    slh_node walking;        // the value of the chain being walked
    slh_node leaf;           // the WOTS+ public key, then the nodes above it
    slh_node ends[SLH_WOTS_DIGITS];
    u32 t_state[8];
    while (layer < SLH_LAYERS) {
        u32 const xmss = SLH_AT_HYPERTREE + layer * SLH_XMSS_WORDS;
        if (fresh) {
            slh_set_tree(&adrs, layer, tree_index);
            adrs.type = SLH_ADRS_WOTS_HASH;
            adrs.key_pair = leaf_index;
            checksum = 0;
            for (int i = 0; i < 32; ++i) checksum += SLH_WOTS_MAX_DIGIT - slh_wots_digit(&current, 0, i);
            chain = 0;
            step = slh_wots_digit(&current, checksum, 0);
            for (int i = 0; i < SLH_N_WORDS; ++i) walking.w[i] = slh_load(record, xmss + i);
            phase = 0;
            fresh = 0;
        }
        if (phase == 0) {
            // The chains that are already at their end take no compression.
            while (chain < SLH_WOTS_DIGITS && step == SLH_WOTS_MAX_DIGIT) {
                ends[chain] = walking;
                ++chain;
                if (chain < SLH_WOTS_DIGITS) {
                    step = slh_wots_digit(&current, checksum, chain);
                    for (int i = 0; i < SLH_N_WORDS; ++i) walking.w[i] = slh_load(record, xmss + (u32)chain * SLH_N_WORDS + i);
                }
            }
            if (chain == SLH_WOTS_DIGITS) {
                slh_adrs public_key = adrs;
                public_key.type = SLH_ADRS_WOTS_PK;
                public_key.chain = 0;
                public_key.hash = 0;
                slh_adrs_words(&public_key, t_adrs);
                slh_start(t_state, seeded);
                t_block = 0;
                phase = 1;
            }
        }

        if (phase == 0) {
            adrs.chain = (u32)chain;
            adrs.hash = step;
            slh_block_f(&adrs, &walking, w);
            slh_start(st, seeded);
        } else if (phase == 1) {
            slh_block_t(t_adrs, ends, SLH_WOTS_DIGITS, t_block, w);
            slh_start(st, t_state);
        } else {
            slh_node left;
            slh_node right;
            u32 const is_right = index & 1u;
            for (int i = 0; i < SLH_N_WORDS; ++i) {
                u32 const sibling = slh_load(record, xmss + (u32)(SLH_WOTS_DIGITS + level) * SLH_N_WORDS + i);
                left.w[i] = is_right ? sibling : leaf.w[i];
                right.w[i] = is_right ? leaf.w[i] : sibling;
            }
            slh_adrs node = adrs;
            node.type = SLH_ADRS_TREE;
            node.key_pair = 0;
            node.chain = (u32)(level + 1);
            node.hash = index >> 1;
            slh_block_h(&node, &left, &right, w);
            slh_start(st, seeded);
        }

        sha256_compress(st, w);

        if (phase == 0) {
            for (int i = 0; i < SLH_N_WORDS; ++i) walking.w[i] = st[i];
            ++step;
        } else if (phase == 1) {
            slh_start(t_state, st);
            ++t_block;
            if (t_block == SLH_T_WOTS_BLOCKS) {
                for (int i = 0; i < SLH_N_WORDS; ++i) leaf.w[i] = st[i];
                index = leaf_index;
                level = 0;
                phase = 2;
            }
        } else {
            for (int i = 0; i < SLH_N_WORDS; ++i) leaf.w[i] = st[i];
            index >>= 1;
            ++level;
            if (level == SLH_TREE_HEIGHT) {
                // The root of this tree is what the next one signs.
                current = leaf;
                leaf_index = (u32)tree_index & ((1u << SLH_TREE_HEIGHT) - 1);
                tree_index >>= SLH_TREE_HEIGHT;
                ++layer;
                fresh = 1;
            }
        }
    }

    // The root of the last tree is PK.root.
    u32 differ = 0;
    for (int i = 0; i < SLH_N_WORDS; ++i) differ |= current.w[i] ^ key[4 + i];
    return differ == 0 ? 1u : 0u;
}

// 1 when the signature of the record verifies, 0 when it does not.
GPU_FN u32 gpu_slhdsa128s_verify_one(const GPU_GLOBAL u32* record) {
    u32 w[16];
    u32 st[8];
    u32 key[8];
    u32 message[8];
    u32 randomizer[4];
    for (int i = 0; i < 8; ++i) key[i] = slh_load(record, SLH_AT_KEY + i);
    for (int i = 0; i < 8; ++i) message[i] = slh_load(record, SLH_AT_MESSAGE + i);
    for (int i = 0; i < 4; ++i) randomizer[i] = slh_load(record, SLH_AT_RANDOMIZER + i);

    // H_msg. The message is framed by slh_verify with a zero byte and the size
    // of the context, zero here: 82 bytes with R and the public key.
    slh_sha256_iv(st);
    for (int i = 0; i < 4; ++i) w[i] = randomizer[i];
    for (int i = 0; i < 8; ++i) w[4 + i] = key[i];
    w[12] = message[0] >> 16;
    w[13] = (message[0] << 16) | (message[1] >> 16);
    w[14] = (message[1] << 16) | (message[2] >> 16);
    w[15] = (message[2] << 16) | (message[3] >> 16);
    sha256_compress(st, w);
    w[0] = (message[3] << 16) | (message[4] >> 16);
    w[1] = (message[4] << 16) | (message[5] >> 16);
    w[2] = (message[5] << 16) | (message[6] >> 16);
    w[3] = (message[6] << 16) | (message[7] >> 16);
    w[4] = (message[7] << 16) | 0x8000u;
    for (int i = 5; i < 15; ++i) w[i] = 0;
    w[15] = 82 * 8;
    sha256_compress(st, w);
    u32 inner[8];
    for (int i = 0; i < 8; ++i) inner[i] = st[i];

    // MGF1 with its counter at zero, since m = 30 bytes is less than one
    // output: SHA-256(R || PK.seed || inner || 00 00 00 00), 68 bytes.
    slh_sha256_iv(st);
    for (int i = 0; i < 4; ++i) w[i] = randomizer[i];
    for (int i = 0; i < 4; ++i) w[4 + i] = key[i];
    for (int i = 0; i < 8; ++i) w[8 + i] = inner[i];
    sha256_compress(st, w);
    w[0] = 0;
    w[1] = 0x80000000u;
    for (int i = 2; i < 15; ++i) w[i] = 0;
    w[15] = 68 * 8;
    sha256_compress(st, w);
    return gpu_slhdsa128s_verify_digest(record, st);
}

#endif
