// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/detail/shv.hpp>

#include <utility>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain/message/get_shv.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>

namespace kth::node::detail {

shv_reply process_get_shv(blockchain::block_chain const& chain, byte_span payload, uint32_t version) {
    if ( ! chain.shv_enabled()) {
        return {shv_action::ignored, {}};
    }

    byte_reader count_reader(payload);
    auto const count = count_reader.read_size_little_endian();
    if ( ! count) {
        return {shv_action::malformed, {}};
    }
    // Validate the framing of an oversized batch without allocating request
    // storage: truncated or malformed payloads receive no reply, while a
    // validly encoded batch over 100 requests receives one empty shv.
    if (*count > domain::message::max_shv_requests) {
        if (*count > (payload.size() - 1) / 3) {
            return {shv_action::malformed, {}};
        }
        for (size_t i = 0; i < *count; ++i) {
            if ( ! domain::message::shv_request::from_data(count_reader)) {
                return {shv_action::malformed, {}};
            }
        }
        if ( ! count_reader.is_exhausted()) {
            return {shv_action::malformed, {}};
        }
        return {shv_action::oversized, {}};
    }

    byte_reader reader(payload);
    auto const request = domain::message::get_shv::from_data(reader, version);
    if ( ! request) {
        return {shv_action::malformed, {}};
    }

    auto response = chain.shv_responses(request->requests);
    if ( ! response) {
        return {shv_action::ignored, {}};
    }
    return {shv_action::reply, std::move(*response)};
}

message_handler_fn make_get_shv_handler(blockchain::block_chain const& chain, p2p_node& p2p) {
    return [&chain, &p2p](network::peer_session& peer, network::raw_message const& raw)
        -> ::asio::awaitable<message_result> {
        auto result = process_get_shv(chain, raw.payload, peer.negotiated_version());
        if (result.action == shv_action::oversized) {
            if (p2p.report_misbehavior(peer.authority(), 20, "oversized-getshv")) {
                co_return message_result::disconnect;
            }
            co_await peer.send(result.message);
        } else if (result.action == shv_action::reply) {
            co_await peer.send(result.message);
        }
        co_return message_result::handled;
    };
}

} // namespace kth::node::detail
