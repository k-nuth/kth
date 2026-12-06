// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2016 The Bitcoin Core developers
// Copyright (c) 2017-2025 The Bitcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <script/container_types.h>
#include <script/script_error.h>
#include <script/sighashtype.h>

inline SigHashType GetHashType(const ByteView &vchSig) {
    if (const auto size = vchSig.size(); size == 0) {
        return SigHashType(0);
    } else {
        return SigHashType(vchSig[size - 1]);
    }
}

/**
 * Check that the signature provided on some data is properly encoded.
 * Signatures passed to OP_CHECKDATASIG and its verify variant must be checked
 * using this function.
 */
bool CheckDataSignatureEncoding(const ByteView &vchSig, uint32_t flags, ScriptError *serror);

/**
 * Check that the signature provided to authentify a transaction is properly
 * encoded. Signatures passed to OP_CHECKSIG and its verify variant must be
 * checked using this function.
 */
bool CheckTransactionSignatureEncoding(const ByteView &vchSig, uint32_t flags, ScriptError *serror);

/**
 * Check that the signature provided to authentify a transaction is properly
 * encoded ECDSA signature. Signatures passed to OP_CHECKMULTISIG and its verify
 * variant must be checked using this function.
 */
bool CheckTransactionECDSASignatureEncoding(const ByteView &vchSig, uint32_t flags, ScriptError *serror);

/**
 * Check that the signature provided to authentify a transaction is properly
 * encoded Schnorr signature (or null).
 */
bool CheckTransactionSchnorrSignatureEncoding(const ByteView &vchSig, uint32_t flags, ScriptError *serror);

/**
 * Check that a public key is encoded properly.
 */
bool CheckPubKeyEncoding(const ByteView &vchPubKey, uint32_t flags, ScriptError *serror);

/**
 * Upgrade 13 signature-scheme aware encoding checks (fall back to legacy rules
 * when SCRIPT_ENABLE_SIG_SCHEMES is unset). See doc/sig-schemes.md.
 *
 * *Transaction*: OP_CHECKSIG; *Multisig*: bitfield OP_CHECKMULTISIG (secp
 * Schnorr-only); *Data*: OP_CHECKDATASIG (no sighash byte).
 */
bool CheckTransactionSignatureEncodingForKey(const ByteView &vchSig, const ByteView &vchPubKey, uint32_t flags,
                                             ScriptError *serror);
bool CheckMultisigSignatureEncodingForKey(const ByteView &vchSig, const ByteView &vchPubKey, uint32_t flags,
                                          ScriptError *serror);
bool CheckDataSignatureEncodingForKey(const ByteView &vchSig, const ByteView &vchPubKey, uint32_t flags,
                                      ScriptError *serror);

/**
 * Check whether `vchSig` is a validly encoded transaction signature for any
 * active P2PKH scheme (legacy ECDSA/Schnorr, or post-Upgrade13 hybrid).
 * Used by DSProof sanity checks before the spending public key is known.
 */
bool CheckTransactionSignatureEncodingForAnyScheme(const ByteView &vchSig, uint32_t flags, ScriptError *serror);
