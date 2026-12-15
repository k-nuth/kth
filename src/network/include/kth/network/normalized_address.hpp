// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NETWORK_NORMALIZED_ADDRESS_HPP
#define KTH_NETWORK_NORMALIZED_ADDRESS_HPP

#include <asio/ip/address.hpp>

#include <array>
#include <optional>
#include <string>

#include <kth/infrastructure.hpp>
#include <kth/infrastructure/math/sip_hash.hpp>
#include <kth/infrastructure/utility/salted_hashers.hpp>
#include <kth/network/define.hpp>

namespace kth::network {

// =============================================================================
// Normalized Address - the key of a peer: a normalized IP, or an I2P or Tor v3 address
// =============================================================================
//
// IP addresses are normalized (IPv4-mapped IPv6 converted to IPv4). An I2P or
// Tor v3 address keeps its network and its 32 bytes, so it never shares the
// record of an IP, or of an address of the other network.
//
// =============================================================================

struct KN_API normalized_address {
    /// Default constructor (creates invalid 0.0.0.0 address)
    normalized_address() = default;

    /// Construct from asio::ip::address (normalizes automatically)
    explicit
    normalized_address(::asio::ip::address const& addr)
        : addr_(normalize(addr))
    {}

    /// Construct from authority (normalizes automatically). An I2P or Tor v3
    /// address is kept as its network and its 32 bytes, with no IP.
    explicit
    normalized_address(infrastructure::config::authority const& auth) {
        auto const tagged = auth.to_network_address();
        network_ = tagged.network();
        if (tagged.is_overlay()) {
            overlay_ = tagged.overlay_address();
        } else {
            addr_ = normalize(auth.asio_ip());
        }
    }

    [[nodiscard]]
    bool is_overlay() const noexcept {
        return network_ != infrastructure::message::address_network::ip;
    }

    [[nodiscard]]
    infrastructure::message::address_network network() const noexcept {
        return network_;
    }

    /// The I2P or Tor v3 address; zeros for an IP.
    [[nodiscard]]
    infrastructure::message::overlay_address const& overlay() const noexcept {
        return overlay_;
    }

    /// The normalized IP; none for an I2P or Tor v3 address, which has no IP.
    /// There is no conversion to an IP: an overlay address would become the
    /// unspecified one, and every overlay peer would share its record.
    [[nodiscard]]
    std::optional<::asio::ip::address> ip() const noexcept {
        if (is_overlay()) {
            return std::nullopt;
        }
        return addr_;
    }

    /// Equality comparison
    bool operator==(normalized_address const&) const noexcept = default;

    /// To string
    [[nodiscard]]
    std::string to_string() const {
        if (is_overlay()) {
            return infrastructure::config::authority(infrastructure::message::network_address(
                0, 0, network_, overlay_, 0)).to_hostname();
        }
        return addr_.to_string();
    }

private:
    /// Normalize: convert IPv4-mapped IPv6 to pure IPv4
    [[nodiscard]]
    static ::asio::ip::address normalize(::asio::ip::address const& addr) {
        if (addr.is_v6()) {
            auto const& v6 = addr.to_v6();
            if (v6.is_v4_mapped()) {
                return ::asio::ip::make_address_v4(::asio::ip::v4_mapped_t{}, v6);
            }
        }
        return addr;
    }

    ::asio::ip::address addr_;
    infrastructure::message::address_network network_{infrastructure::message::address_network::ip};
    infrastructure::message::overlay_address overlay_{};
};

/// Salted like salted_ip_hasher, and also for the I2P and Tor v3 addresses
/// that normalized_address keeps apart from IPs.
struct KN_API salted_address_hasher {
    salted_address_hasher() noexcept {
        pseudo_random::fill(salt_);
    }

    [[nodiscard]]
    size_t operator()(normalized_address const& address) const noexcept {
        if (auto const ip = address.ip()) {
            return ip_hasher_(*ip);
        }
        auto const& bytes = address.overlay();
        return size_t(sip_hasher(salt_[0], salt_[1])
            .write(uint64_t(address.network()))
            .write(bytes.data(), bytes.size())
            .finalize());
    }

private:
    kth::salted_ip_hasher ip_hasher_;
    std::array<uint64_t, 2> salt_{};
};

} // namespace kth::network

#endif // KTH_NETWORK_NORMALIZED_ADDRESS_HPP
