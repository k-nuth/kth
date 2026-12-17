// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_ZMQ_RPC_HPP
#define KTH_NODE_ZMQ_RPC_HPP

#include <kth/node/zmq/feature.hpp>

#include <string>

#include <kth/node/rpc/dispatch.hpp>
#include <kth/node/settings.hpp>

// getzmqnotifications, the JSON-RPC method of a build with ZeroMQ
// notifications. BCHN registers it only when built with ZeroMQ
// (src/zmq/zmqrpc.cpp, at v29.2.0, 07576013), and a build of this node
// without the option zmq does not have it either.

namespace kth::node::zmq {

// The result of getzmqnotifications: each topic with an address, in the order
// BCHN lists them, with its type ("pubhashblock"), its address as configured
// and its high water mark. BCHN gives type and address; Bitcoin Core adds hwm
// (src/zmq/zmqrpc.cpp, at v28.0), which the hwm settings come from. An empty
// array when no topic has an address.
[[nodiscard]]
std::string render_notifications(zmq_settings const& settings);

// Register getzmqnotifications on `methods`, answering from `settings`. The
// settings are fixed before the server starts, so the answer is too.
void add_rpc_methods(rpc::dispatcher& methods, zmq_settings const& settings);

} // namespace kth::node::zmq

#endif // KTH_NODE_ZMQ_RPC_HPP
