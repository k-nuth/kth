// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <secp256k1_turbo/deferred.hpp>

#include <array>
#include <cstring>
#include <vector>

#include <secp256k1_turbo/batch_verify.hpp>
#include <secp256k1_turbo/gpu_slhdsa128s.hpp>

namespace secp256k1_turbo::deferred {

namespace {

struct item {
    std::uint8_t sig[64];
    std::uint8_t msg[32];
    std::uint8_t pubkey[65];
    std::size_t pubkey_size;  // 0 when the key cannot be valid
};

// The public key, the message and the signature, one after another.
constexpr std::size_t slhdsa_item_size =
    gpu_slhdsa128s::public_key_size + gpu_slhdsa128s::message_size + gpu_slhdsa128s::signature_size;
using slhdsa_item = std::array<std::uint8_t, slhdsa_item_size>;

struct state {
    bool active = false;
    bool allowed = false;
    std::vector<item> ecdsa;
    std::vector<item> schnorr;
    std::vector<slhdsa_item> slhdsa;
    slhdsa128s_verifier slhdsa_verify = nullptr;
};

state& tls() {
    thread_local state s;
    return s;
}

void push(std::vector<item>& v, std::uint8_t const* sig64, std::uint8_t const* msg32, std::uint8_t const* pubkey, std::size_t pubkey_size) {
    item it;
    std::memcpy(it.sig, sig64, 64);
    std::memcpy(it.msg, msg32, 32);
    if (pubkey_size == 33 || pubkey_size == 65) {
        std::memcpy(it.pubkey, pubkey, pubkey_size);
        it.pubkey_size = pubkey_size;
    } else {
        it.pubkey_size = 0;
    }
    v.push_back(it);
}

std::size_t verify_all(std::vector<item> const& items, bool schnorr) {
    if (items.empty()) return 0;
    std::vector<signature_input> in;
    in.reserve(items.size());
    for (auto const& it : items) in.push_back({it.sig, it.msg, it.pubkey, it.pubkey_size});
    std::vector<std::uint8_t> out(items.size());
    backend const b = best_backend(in.size());
    std::size_t const valid = schnorr ? verify_schnorr_bch(in, out, b) : verify_ecdsa(in, out, b);
    return items.size() - valid;
}

// On the device when they are enough for it and it answers, and with the
// verifier of the caller otherwise.
std::size_t verify_all_slhdsa(std::vector<slhdsa_item> const& items, slhdsa128s_verifier verify) {
    if (items.empty()) return 0;
    constexpr std::size_t message_at = gpu_slhdsa128s::public_key_size;
    constexpr std::size_t signature_at = message_at + gpu_slhdsa128s::message_size;
    std::size_t const min_batch = gpu_slhdsa128s::min_batch();
    if (min_batch != 0 && items.size() >= min_batch) {
        std::vector<gpu_slhdsa128s::signature_input> in;
        in.reserve(items.size());
        for (auto const& it : items) in.push_back({it.data(), it.data() + message_at, it.data() + signature_at});
        std::vector<std::uint8_t> out(items.size());
        if (gpu_slhdsa128s::verify(in, out)) {
            std::size_t invalid = 0;
            for (std::uint8_t const verdict : out) invalid += verdict == 1 ? 0 : 1;
            return invalid;
        }
    }
    std::size_t invalid = 0;
    for (auto const& it : items) {
        invalid += verify(it.data(), it.data() + message_at, it.data() + signature_at) ? 0 : 1;
    }
    return invalid;
}

} // namespace

void begin() {
    state& s = tls();
    s.ecdsa.clear();
    s.schnorr.clear();
    s.slhdsa.clear();
    s.allowed = false;
    s.active = true;
}

bool active() { return tls().active; }
bool allowed() { state const& s = tls(); return s.active && s.allowed; }

allow_scope::allow_scope(bool on) : prev_(tls().allowed) { tls().allowed = on; }
allow_scope::~allow_scope() { tls().allowed = prev_; }

void record_ecdsa(std::uint8_t const* sig64, std::uint8_t const* msg32, std::uint8_t const* pubkey, std::size_t pubkey_size) {
    push(tls().ecdsa, sig64, msg32, pubkey, pubkey_size);
}

void record_schnorr(std::uint8_t const* sig64, std::uint8_t const* msg32, std::uint8_t const* pubkey, std::size_t pubkey_size) {
    push(tls().schnorr, sig64, msg32, pubkey, pubkey_size);
}

bool record_slhdsa128s(std::uint8_t const* public_key, std::uint8_t const* message, std::uint8_t const* signature,
                       slhdsa128s_verifier verify) {
    state& s = tls();
    if (!s.active || !s.allowed || verify == nullptr || gpu_slhdsa128s::min_batch() == 0) return false;
    slhdsa_item& it = s.slhdsa.emplace_back();
    std::memcpy(it.data(), public_key, gpu_slhdsa128s::public_key_size);
    std::memcpy(it.data() + gpu_slhdsa128s::public_key_size, message, gpu_slhdsa128s::message_size);
    std::memcpy(it.data() + gpu_slhdsa128s::public_key_size + gpu_slhdsa128s::message_size, signature,
                gpu_slhdsa128s::signature_size);
    s.slhdsa_verify = verify;
    return true;
}

std::size_t pending() { state const& s = tls(); return s.ecdsa.size() + s.schnorr.size() + s.slhdsa.size(); }

result end() {
    state& s = tls();
    result r;
    r.total = s.ecdsa.size() + s.schnorr.size() + s.slhdsa.size();
    r.invalid = verify_all(s.ecdsa, false) + verify_all(s.schnorr, true) + verify_all_slhdsa(s.slhdsa, s.slhdsa_verify);
    cancel();
    return r;
}

void cancel() noexcept {
    state& s = tls();
    s.ecdsa.clear();
    s.schnorr.clear();
    s.slhdsa.clear();
    s.allowed = false;
    s.active = false;
}

} // namespace secp256k1_turbo::deferred
