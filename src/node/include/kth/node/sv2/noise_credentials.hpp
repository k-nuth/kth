// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SV2_NOISE_CREDENTIALS_HPP
#define KTH_NODE_SV2_NOISE_CREDENTIALS_HPP

#include <kth/node/sv2/feature.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <kth/node/settings.hpp>
#include <kth/node/sv2/noise.hpp>

namespace kth::node::sv2 {

// The Template Provider's Noise identity: its static key, the authority that
// vouches for it and the certificate handshakes show.
struct noise_credentials {
    noise_keypair static_key;
    hash_digest authority_public_key;
    // The authority's secret key when it is online: the node signs its own
    // certificates. Absent with a certificate signed offline.
    std::optional<noise_keypair> authority;
    uint32_t certificate_validity_seconds = 0;
    // The certificate handshakes show. Online, signed at start-up and again
    // at the first handshake once less than half of
    // certificate_validity_seconds is left before its end; offline, the one
    // in sv2.certificate_file.
    noise_certificate certificate;

    // The certificate for a handshake at `now`: an online one is signed again
    // here when it has to be, so every handshake gets one with at least half
    // a lifetime ahead without signing in every handshake. An offline one,
    // whose signature was checked at load, is refused outside its validity
    // window.
    [[nodiscard]] std::expected<noise_certificate, noise_error> certificate_at(uint32_t now);
};

// The clock as certificates carry it: U32 seconds (sv2-spec 4.5.2).
[[nodiscard]] KND_API
std::expected<uint32_t, noise_error> noise_clock();

// Key and certificate paths that are empty or relative are taken from the
// data directory: the static and authority keys default to sv2_static_key and
// sv2_authority_key there. The node's Noise identity then goes where its chain
// goes, whatever directory it is started from.
[[nodiscard]] sv2_settings with_noise_files(sv2_settings settings,
    std::filesystem::path const& data_directory);

// The Noise settings that need no file: a lifetime of zero for the
// certificates the node signs, a malformed sv2.authority_public_key, and a
// certificate file without it. The parser refuses these before the node
// starts anything; load_noise_credentials checks them again for a
// configuration built by hand.
[[nodiscard]] std::expected<void, std::string> check_noise_settings(sv2_settings const& settings);

// Loads and checks everything before the chain starts, so that a node with
// credentials it cannot use does not start. Key files are created only when
// absent, and never replaced; a pinned sv2.authority_public_key needs its
// key file to exist already. With sv2.certificate_file, the static key is
// created only while there is no certificate yet, and the error then names
// the static public key the operator signs.
[[nodiscard]]
std::expected<noise_credentials, std::string> load_noise_credentials(sv2_settings const& settings,
    uint32_t now);

// `kth --sv2-sign-certificate`, for a node whose authority key is kept off
// it (sv2.certificate_file): run where that key is. Signs a certificate for
// the provider's static public key, in hex as the node logs it, with the
// authority's secret key in sv2.authority_key_file, and writes it to
// sv2.certificate_file, which must not exist yet. Relative paths are taken
// from `data_directory`, as the node takes them. The certificate is valid
// from an hour before `now` for sv2.certificate_validity_seconds, the window
// the node gives the ones it signs. The answer says what was written. A file
// already there is never replaced: one that is a certificate for this static
// key, signed by this authority and valid at `now`, is what a run that could
// not flush its directory left, and is kept, with its directory flushed
// again; the answer then describes it. Anything else there is refused.
[[nodiscard]] KND_API
std::expected<std::string, std::string> sign_noise_certificate_file(sv2_settings const& settings,
    std::filesystem::path const& data_directory, std::string_view static_public_key, uint32_t now);

} // namespace kth::node::sv2

#endif // KTH_NODE_SV2_NOISE_CREDENTIALS_HPP
