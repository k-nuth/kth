// Copyright (c) 2026 The Bitcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <script/sigschemes.h>

#include <pubkey.h>
#include <script/script.h>
#include <script/script_flags.h>
#include <slhdsa.h>

namespace sigschemes {

struct AtomicSpec {
    SchemeInfo info;
    size_t pubKeyLen;
};

static std::optional<AtomicSpec> LookupAtomic(uint8_t typeByte) {
    switch (typeByte) {
        case 0x02:
        case 0x03:
            return AtomicSpec{{Scheme::SECP256K1, 1}, CPubKey::COMPRESSED_PUBLIC_KEY_SIZE};
        case 0x04:
            return AtomicSpec{{Scheme::SECP256K1, 1}, CPubKey::PUBLIC_KEY_SIZE};
        case slhdsa128s::TYPE_BYTE:
            return AtomicSpec{{Scheme::SLHDSA128S, slhdsa128s::SIGCHECK_COST}, slhdsa128s::PREFIXED_PUBKEY_SIZE};
        default:
            return std::nullopt;
    }
}

std::optional<SchemeInfo> ParsePubKey(const ByteView &pubkey) {
    if (pubkey.empty()) {
        return std::nullopt;
    }
    const auto spec = LookupAtomic(pubkey[0]);
    if (!spec || pubkey.size() != spec->pubKeyLen) {
        return std::nullopt;
    }
    return spec->info;
}

static std::optional<size_t> FixedSigLen(Scheme scheme) {
    switch (scheme) {
        case Scheme::SECP256K1:
            return std::nullopt; // variable-length DER ECDSA or 64-byte Schnorr -> framed leg
        case Scheme::SLHDSA128S:
            return slhdsa128s::SIG_SIZE;
    }
    return std::nullopt;
}

// Read one minimally-encoded pushdata value (a variable-length compound leg).
static bool ReadPush(const uint8_t *&pc, const uint8_t *const end, ByteView &out) {
    if (pc >= end) {
        return false;
    }
    const uint8_t op = *pc++;
    size_t len;
    if (op >= 1 && op < OP_PUSHDATA1) {
        len = op;
    } else if (op == OP_PUSHDATA1) {
        if (end - pc < 1) {
            return false;
        }
        len = *pc++;
        if (len <= 0x4b) {
            return false; // non-minimal
        }
    } else if (op == OP_PUSHDATA2) {
        if (end - pc < 2) {
            return false;
        }
        len = size_t(pc[0]) | (size_t(pc[1]) << 8);
        pc += 2;
        if (len <= 0xff) {
            return false; // non-minimal
        }
    } else {
        return false;
    }
    if (size_t(end - pc) < len) {
        return false;
    }
    out = ByteView(pc, len);
    pc += len;
    return true;
}

static bool ReadSigLeg(const uint8_t *&pc, const uint8_t *const end, Scheme scheme, ByteView &out) {
    if (const auto len = FixedSigLen(scheme)) {
        if (size_t(end - pc) < *len) {
            return false;
        }
        out = ByteView(pc, *len);
        pc += *len;
        return true;
    }
    return ReadPush(pc, end, out);
}

// Read one bare fixed-length atomic public-key component.
static bool ReadKeyComponent(const uint8_t *&pc, const uint8_t *const end, ByteView &out, SchemeInfo &info) {
    if (pc >= end) {
        return false;
    }
    const auto spec = LookupAtomic(*pc);
    if (!spec || size_t(end - pc) < spec->pubKeyLen) {
        return false;
    }
    out = ByteView(pc, spec->pubKeyLen);
    info = spec->info;
    pc += spec->pubKeyLen;
    return true;
}

// Minimum compound-leg wire size (including 1-byte framing for variable-length secp256k1).
static size_t MinSigLegWireSize(Scheme scheme) {
    if (const auto fixed = FixedSigLen(scheme)) {
        return *fixed;
    }
    return 9; // 8-byte shortest strict-DER ECDSA body + 1-byte pushdata framing
}

std::optional<CompoundKey> ParseCompound(const ByteView &element) {
    const uint8_t *pc = element.data();
    const uint8_t *const end = pc + element.size();
    ByteView a, b;
    SchemeInfo infoA{}, infoB{};
    if (!ReadKeyComponent(pc, end, a, infoA) || pc == end) {
        return std::nullopt; // unreadable first key, or lone atomic key
    }
    if (!ReadKeyComponent(pc, end, b, infoB) || pc != end) {
        return std::nullopt;
    }
    // Initial scheme policy: first component MUST be secp256k1, with a distinct
    // higher-ordered registry scheme and a spendable combined signature size.
    if (infoA.scheme != Scheme::SECP256K1 ||
        static_cast<int>(infoA.scheme) >= static_cast<int>(infoB.scheme) ||
        MinSigLegWireSize(infoA.scheme) + MinSigLegWireSize(infoB.scheme) + 1 > may2025::MAX_SCRIPT_ELEMENT_SIZE) {
        return std::nullopt;
    }
    return CompoundKey{a, b, infoA, infoB};
}

std::optional<std::pair<ByteView, ByteView>> SplitCompoundSig(const ByteView &sigBody, Scheme a, Scheme b) {
    const uint8_t *pc = sigBody.data();
    const uint8_t *const end = pc + sigBody.size();
    ByteView la, lb;
    if (!ReadSigLeg(pc, end, a, la) || !ReadSigLeg(pc, end, b, lb) || pc != end) {
        return std::nullopt;
    }
    return std::make_pair(la, lb);
}

std::optional<size_t> MinTxSigSize(const ByteView &pubkey) {
    if (const auto info = ParsePubKey(pubkey); info && info->scheme == Scheme::SECP256K1) {
        return size_t(8) + 1; // shortest strict-DER ECDSA body + outer hashtype
    }
    if (const auto cmp = ParseCompound(pubkey)) {
        return MinSigLegWireSize(cmp->infoA.scheme) + MinSigLegWireSize(cmp->infoB.scheme) + 1;
    }
    return std::nullopt;
}

unsigned SigCheckCount(const ByteView &pubkey, uint32_t flags) {
    if (flags & SCRIPT_ENABLE_SIG_SCHEMES) {
        if (const auto cmp = ParseCompound(pubkey)) {
            return cmp->infoA.sigCheckCost + cmp->infoB.sigCheckCost;
        }
    }
    return 1;
}

} // namespace sigschemes
