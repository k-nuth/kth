// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/zmq/rpc.hpp>

#include <expected>
#include <string_view>

#include <fmt/format.h>

#include <kth/node/rpc/error.hpp>
#include <kth/node/rpc/json.hpp>
#include <kth/node/zmq/notifications.hpp>

namespace kth::node::zmq {

namespace {

::asio::awaitable<std::expected<std::string, rpc::rpc_error>>
get_zmq_notifications(std::string const& result, rpc::request const& req) {
    if ( ! rpc::params_empty(req.params)) {
        co_return kth::fail(rpc::make_error(rpc::error_code::invalid_params,
            "getzmqnotifications takes no arguments"));
    }
    co_return result;
}

} // namespace

std::string render_notifications(zmq_settings const& settings) {
    rpc::writer out;
    out.begin_array();
    for (auto const& item : notifications(settings)) {
        out.begin_object();
        out.field("type", std::string_view{fmt::format("pub{}", name(item.kind))});
        out.field("address", std::string_view{item.address});
        out.field("hwm", uint64_t{item.hwm});
        out.end_object();
    }
    out.end_array();
    return out.str();
}

void add_rpc_methods(rpc::dispatcher& methods, zmq_settings const& settings) {
    methods.add("getzmqnotifications", [result = render_notifications(settings)]
        (rpc::method_context&, rpc::request const& req) {
        return get_zmq_notifications(result, req);
    });
}

} // namespace kth::node::zmq
