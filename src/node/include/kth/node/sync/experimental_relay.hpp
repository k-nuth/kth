// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SYNC_EXPERIMENTAL_RELAY_HPP
#define KTH_NODE_SYNC_EXPERIMENTAL_RELAY_HPP

#include <span>
#include <vector>
#include <string_view>

#include <asio/awaitable.hpp>

#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>
#include <kth/network/define.hpp>

namespace kth::blockchain { class block_chain; struct mempool_entry; }
namespace kth::network { class peer_session; struct raw_message; }
namespace kth::node { class p2p_node; }

namespace kth::node::sync {

constexpr size_t relay_inventory_batch_size = 5'000;
constexpr size_t relay_max_payload = 8 * 1024 * 1024;

struct relay_command {
    static constexpr std::string_view command = "kthinvrelay";
    data_chunk payload;

    static expect<relay_command> from_data(byte_reader& reader, uint32_t) {
        if (reader.remaining_size() == 0 || reader.remaining_size() > relay_max_payload) {
            return std::unexpected(error::invalid_compact_block);
        }
        auto const body = reader.read_remaining_bytes();
        return relay_command{data_chunk(body->begin(), body->end())};
    }

    size_t serialized_size(uint32_t) const noexcept { return payload.size(); }
    expect<void> to_data(byte_writer& writer, uint32_t) const noexcept {
        return writer.write_bytes(payload);
    }
};

inline relay_command relay_hello() { return {{0, 1}}; }
inline relay_command template_relay_hello() { return {{0, 2}}; }
constexpr size_t max_relay_template_transactions = 199'999;

struct relay_template_job {
    hash_digest parent;
    std::vector<transaction_const_ptr> transactions;
};

::asio::awaitable<void> preannounce_relay_template(p2p_node& network, relay_template_job const& job);
relay_command begin_relay_negotiation(network::peer_session& peer, bool templates);

void observe_relay_fallback(network::peer_session& peer, network::raw_message const& raw);
KN_API void register_experimental_relay(p2p_node& network, blockchain::block_chain& chain);
::asio::awaitable<bool> announce_experimental_block(blockchain::block_chain& chain,
    network::peer_session& peer, hash_digest const& tip);

[[nodiscard]] bool relay_inventory_negotiated(network::peer_session& peer);
[[nodiscard]] bool offer_relay_inventory(network::peer_session& peer, std::span<hash_digest const> txids);
hash_list transactions_in_relay_offer(network::peer_session& peer, network::raw_message const& raw);
void acknowledge_relay_admissions(network::peer_session& peer,
    std::span<blockchain::mempool_entry const> entries);

} // namespace kth::node::sync

#endif // KTH_NODE_SYNC_EXPERIMENTAL_RELAY_HPP
