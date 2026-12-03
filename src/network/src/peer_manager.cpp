// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/network/peer_manager.hpp>
#include <kth/network/normalized_address.hpp>
#include <kth/network/peer_identity.hpp>

#include <algorithm>

#include <asio/co_spawn.hpp>
#include <asio/dispatch.hpp>
#include <asio/post.hpp>
#include <asio/use_awaitable.hpp>

namespace kth::network {

// =============================================================================
// Construction / Destruction
// =============================================================================

peer_manager::peer_manager(::asio::any_io_executor executor, size_t max_connections)
    : strand_(::asio::make_strand(executor))
    , max_connections_(max_connections)
{}

peer_manager::~peer_manager() {
    // Direct cleanup in destructor - no async dispatch needed
    // since no other operations can be in flight during destruction
    stopped_.store(true);
    for (auto& [nonce, peer] : peers_) {
        peer->stop();
    }
    peers_.clear();
    count_.store(0);
}

// =============================================================================
// Peer Management
// =============================================================================

::asio::awaitable<code> peer_manager::add(peer_session::ptr peer) {
    co_return co_await add(std::move(peer), false);
}

::asio::awaitable<code> peer_manager::add(peer_session::ptr peer, bool unique_ip) {
    if (stopped()) {
        co_return error::service_stopped;
    }

    if (!peer) {
        co_return error::operation_failed;
    }

    auto nonce = peer->nonce();
    if (nonce == 0) {
        // Generate a temporary nonce based on address hash if not set
        // This allows adding peers before handshake completes
        auto const& auth = peer->destination();
        nonce = std::hash<std::string>{}(auth.to_string());
    }

    // Execute on strand
    auto result = co_await ::asio::co_spawn(strand_, [this, peer, nonce, unique_ip]() -> ::asio::awaitable<code> {
        // Check capacity
        if (max_connections_ > 0 && peers_.size() >= max_connections_) {
            co_return error::channel_stopped;  // At capacity
        }

        // Check for duplicate
        if (peers_.find(nonce) != peers_.end()) {
            co_return error::address_in_use;  // Duplicate nonce
        }

        // The key is the canonical destination. Hostname peers all share the
        // unspecified address, so comparing authorities would treat them as one.
        auto const& new_destination = peer->destination();
        for (auto const& [existing_nonce, existing_peer] : peers_) {
            // One session per address, where the caller asks for it, compares
            // addresses. A destination given by hostname has none, and two
            // overlay peers are one peer when their network and their 32
            // bytes are the same.
            bool const same_overlay = peer->authority().is_overlay()
                && normalized_address(existing_peer->authority()) == normalized_address(peer->authority());
            bool const same_address = unique_ip && peer->has_numeric_authority()
                && existing_peer->has_numeric_authority()
                && existing_peer->authority().asio_ip() == peer->authority().asio_ip();
            if (existing_peer->destination() == new_destination || same_overlay || same_address) {
                co_return error::address_in_use;
            }
        }

        // Add peer
        peers_.emplace(nonce, peer);
        count_.store(peers_.size());

        spdlog::debug("[peer_manager] Added peer [{}], total: {}",
            peer->authority(), peers_.size());

        co_return error::success;
    }, ::asio::use_awaitable);

    co_return result;
}

::asio::awaitable<void> peer_manager::remove(peer_session::ptr peer) {
    if (!peer) {
        co_return;
    }

    spdlog::debug("[peer_manager] remove() called for peer [{}]", peer->authority());

    auto nonce = peer->nonce();
    if (nonce == 0) {
        auto const& auth = peer->destination();
        nonce = std::hash<std::string>{}(auth.to_string());
    }

    spdlog::debug("[peer_manager] remove() calling remove_by_nonce for peer [{}]", peer->authority());
    co_await remove_by_nonce(nonce);
    spdlog::debug("[peer_manager] remove() completed for peer [{}]", peer->authority());
}

::asio::awaitable<void> peer_manager::remove_by_nonce(uint64_t nonce) {
    // During shutdown, skip the strand operation to avoid deadlock.
    // The peer_supervisor is waiting on peer_tasks.join(), but peer_tasks are
    // waiting on this strand operation. If we don't skip, we deadlock.
    if (stopped()) {
        spdlog::debug("[peer_manager] remove_by_nonce() skipping - stopped (nonce {})", nonce);
        co_return;
    }

    spdlog::debug("[peer_manager] remove_by_nonce() starting co_spawn on strand for nonce {}", nonce);

    co_await ::asio::co_spawn(strand_, [this, nonce]() -> ::asio::awaitable<void> {
        spdlog::debug("[peer_manager] remove_by_nonce() inside strand lambda for nonce {}", nonce);
        auto it = peers_.find(nonce);
        if (it != peers_.end()) {
            spdlog::debug("[peer_manager] Removed peer [{}], remaining: {}",
                it->second->authority(), peers_.size() - 1);
            peers_.erase(it);
            compact_slots_.erase(nonce);
            count_.store(peers_.size());
        } else {
            spdlog::debug("[peer_manager] Peer with nonce {} not found in map", nonce);
        }
        co_return;
    }, ::asio::use_awaitable);

    spdlog::debug("[peer_manager] remove_by_nonce() co_spawn completed for nonce {}", nonce);
}

::asio::awaitable<bool> peer_manager::exists_by_nonce(uint64_t nonce) const {
    if (stopped()) {
        co_return false;
    }
    co_return co_await ::asio::co_spawn(strand_, [this, nonce]() -> ::asio::awaitable<bool> {
        co_return peers_.find(nonce) != peers_.end();
    }, ::asio::use_awaitable);
}

::asio::awaitable<bool> peer_manager::exists_by_authority(
    infrastructure::config::authority const& authority) const
{
    if (stopped()) {
        co_return false;
    }
    co_return co_await ::asio::co_spawn(strand_, [this, &authority]() -> ::asio::awaitable<bool> {
        for (auto const& [nonce, peer] : peers_) {
            if (peer->has_peer_address() && peer->authority() == authority) {
                co_return true;
            }
        }
        co_return false;
    }, ::asio::use_awaitable);
}

::asio::awaitable<bool> peer_manager::exists_by_ip(::asio::ip::address const& ip) const {
    if (stopped()) {
        co_return false;
    }
    co_return co_await ::asio::co_spawn(strand_, [this, &ip]() -> ::asio::awaitable<bool> {
        for (auto const& [nonce, peer] : peers_) {
            if (peer->has_numeric_authority() && peer->authority().asio_ip() == ip) {
                co_return true;
            }
        }
        co_return false;
    }, ::asio::use_awaitable);
}

::asio::awaitable<bool> peer_manager::exists_by_destination(
    infrastructure::config::endpoint const& destination) const
{
    if (stopped()) {
        co_return false;
    }
    auto const canonical = canonical_peer_endpoint(destination);
    co_return co_await ::asio::co_spawn(strand_, [this, canonical]() -> ::asio::awaitable<bool> {
        for (auto const& [nonce, peer] : peers_) {
            if (peer->destination() == canonical ||
                (peer->authority().is_overlay() && peer->destination().host() == canonical.host())) {
                co_return true;
            }
        }
        co_return false;
    }, ::asio::use_awaitable);
}

::asio::awaitable<peer_session::ptr> peer_manager::find_by_nonce(uint64_t nonce) const {
    if (stopped()) {
        co_return nullptr;
    }
    co_return co_await ::asio::co_spawn(strand_, [this, nonce]() -> ::asio::awaitable<peer_session::ptr> {
        auto it = peers_.find(nonce);
        if (it != peers_.end()) {
            co_return it->second;
        }
        co_return nullptr;
    }, ::asio::use_awaitable);
}

::asio::awaitable<std::vector<peer_session::ptr>> peer_manager::all() const {
    if (stopped()) {
        co_return std::vector<peer_session::ptr>{};
    }
    co_return co_await ::asio::co_spawn(strand_, [this]() -> ::asio::awaitable<std::vector<peer_session::ptr>> {
        std::vector<peer_session::ptr> result;
        result.reserve(peers_.size());
        for (auto const& [nonce, peer] : peers_) {
            result.push_back(peer);
        }
        co_return result;
    }, ::asio::use_awaitable);
}

::asio::awaitable<size_t> peer_manager::count() const {
    if (stopped()) {
        co_return 0;
    }
    co_return co_await ::asio::co_spawn(strand_, [this]() -> ::asio::awaitable<size_t> {
        co_return peers_.size();
    }, ::asio::use_awaitable);
}

::asio::awaitable<bool> peer_manager::take_compact_slot(peer_session::ptr peer, size_t limit) {
    if (stopped() || ! peer) {
        co_return false;
    }
    auto const nonce = peer->nonce();
    co_return co_await ::asio::co_spawn(strand_, [this, nonce, limit]() -> ::asio::awaitable<bool> {
        if ( ! peers_.contains(nonce)) {
            co_return false;
        }
        if (compact_slots_.contains(nonce)) {
            co_return true;
        }
        if (compact_slots_.size() >= limit) {
            co_return false;
        }
        compact_slots_.insert(nonce);
        co_return true;
    }, ::asio::use_awaitable);
}

::asio::awaitable<size_t> peer_manager::compact_slots() const {
    if (stopped()) {
        co_return 0;
    }
    co_return co_await ::asio::co_spawn(strand_, [this]() -> ::asio::awaitable<size_t> {
        co_return compact_slots_.size();
    }, ::asio::use_awaitable);
}

size_t peer_manager::count_snapshot() const {
    return count_.load();
}

// =============================================================================
// Broadcasting
// =============================================================================

::asio::awaitable<void> peer_manager::for_each(peer_handler handler) {
    auto peers = co_await all();
    for (auto const& peer : peers) {
        if (!peer->stopped()) {
            handler(peer);
        }
    }
}

// =============================================================================
// Lifecycle
// =============================================================================

void peer_manager::stop_all() {
    if (stopped_.exchange(true)) {
        return;  // Already stopped
    }

    spdlog::debug("[peer_manager] Stopping all peers");

    // Post to strand to safely stop all peers and clear the map.
    // Note: With structured concurrency, peer tasks may still call remove() after
    // this, but remove() handles "not found" gracefully (just does nothing).
    ::asio::post(strand_, [this]() {
        for (auto& [nonce, peer] : peers_) {
            peer->stop();
        }
        peers_.clear();
        count_.store(0);
    });
}

bool peer_manager::stopped() const {
    return stopped_.load();
}

} // namespace kth::network
