// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_RPC_ERROR_HPP
#define KTH_NODE_RPC_ERROR_HPP

#include <string>
#include <utility>

#include <kth/infrastructure/error.hpp>

namespace kth::node::rpc {

// JSON-RPC error codes are a distinct, EXTERNAL protocol namespace: the
// negative-thousands values are fixed by JSON-RPC / Bitcoin Core / BCHN and are
// what miner and wallet tooling matches on the wire. They deliberately do not
// live in the system-wide `kth::code` enum (which stays an internal concern);
// internal failures are bridged in via from_code() below.
enum class error_code : int {
    invalid_request  = -32600,
    method_not_found = -32601,
    invalid_params   = -32602,
    internal_error   = -32603,
    parse_error      = -32700,
    // Application-level (Bitcoin RPC_MISC_ERROR family).
    misc_error       = -1,
    // A parameter of the wrong JSON type (RPC_TYPE_ERROR).
    type_error = -3,
    invalid_parameter = -8,
    deserialization_error = -22,
    // What a broadcaster is told about a transaction the node did not admit:
    // its inputs are missing or spent, it is invalid or against policy, or a
    // block already holds it.
    verify_error = -25,
    verify_rejected = -26,
    verify_already_in_chain = -27,
    in_warmup = -28,
    // A block or transaction the node does not have (RPC_INVALID_ADDRESS_OR_KEY);
    // clients such as Fulcrum treat this one as "not there", not as a failure.
    invalid_address_or_key = -5,
};

// A JSON-RPC error carried as data (not thrown): handlers return
// std::expected<std::string, rpc_error>, so the error path stays exception-free.
struct rpc_error {
    int code;
    std::string message;
};

// Build an rpc_error from a well-known JSON-RPC code.
inline rpc_error make_error(error_code code, std::string message) {
    return {int(code), std::move(message)};
}

// Bridge a system error (kth::code) to a JSON-RPC error at the RPC boundary: an
// internal failure surfaces as internal_error carrying the system message.
inline rpc_error from_code(kth::code const& ec) {
    return {int(error_code::internal_error), ec.message()};
}

} // namespace kth::node::rpc

#endif // KTH_NODE_RPC_ERROR_HPP
