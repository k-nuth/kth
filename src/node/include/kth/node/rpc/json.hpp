// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_RPC_JSON_HPP
#define KTH_NODE_RPC_JSON_HPP

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <simdjson.h>

#include <kth/infrastructure/math/hash.hpp>
#include <kth/node/rpc/error.hpp>

namespace kth::node::rpc {

// A parsed JSON-RPC request. `params` and `id` hold the raw JSON text of those
// members (owned copies) so handlers can re-parse params on demand and the
// dispatcher can echo the id back verbatim (number, string, or null).
struct request {
    std::string method;
    std::string params;         // raw JSON of "params" ("" when absent)
    std::string id = "null";    // raw JSON of "id"     ("null" when absent)
};

// Why a body is not a request: the rpc_error to report, and the raw JSON of its
// "id" when that could be read ("null" otherwise), so the error response still
// names the request it answers.
struct request_error {
    rpc_error error;
    std::string id = "null";
};

// Parse a JSON-RPC request body. On failure returns what to report:
// parse_error for malformed JSON, invalid_request when "method" is missing,
// the latter with the request's id.
std::expected<request, request_error> parse_request(std::string_view body);

// Whether `body` is a batch: its first character after JSON whitespace opens
// an array.
bool is_batch(std::string_view body);

// One member of a batch: its raw JSON text, and whether it is an object. A
// member that is not an object is not a request.
struct batch_member {
    std::string raw;
    bool object;
};

// The members of a batch body, in order. parse_error when the body is not a
// JSON array, or not valid JSON.
std::expected<std::vector<batch_member>, rpc_error> parse_batch(std::string_view body);

// Positional params (a JSON array) decoded as strings. A missing/empty params,
// a non-array, or a non-string element each yields an empty string in that slot;
// handlers validate arity and emptiness themselves.
std::vector<std::string> params_strings(std::string_view params_json);

// Strict JSON scalar readers. Unlike params_strings/params_uint, these retain
// the distinction between an empty string and the wrong type, and reject
// numeric strings. Used by the CHIP-2026-02 SHV argument validation.
[[nodiscard]] std::optional<size_t> params_array_size(std::string_view params_json);
[[nodiscard]] std::optional<std::string> params_string(std::string_view params_json, size_t index);
[[nodiscard]] std::optional<int32_t> params_int32(std::string_view params_json, size_t index);

struct shv_commitment_param {
    bool negative{false};
    uint64_t height{0};
};

struct shv_block_selector {
    bool by_hash{false};
    uint64_t height{0};
    hash_digest hash{null_hash};
};

[[nodiscard]] std::optional<shv_commitment_param> params_shv_commitment(
    std::string_view params_json, size_t index);
[[nodiscard]] std::optional<shv_block_selector> params_shv_selector(
    std::string_view params_json, size_t index);

// The positional param at `index` as an unsigned integer. Accepts a JSON number
// (e.g. getblockhash's `[0]`) or a numeric string (`["0"]`); nullopt when absent
// or not a non-negative integer.
std::optional<uint64_t> params_uint(std::string_view params_json, size_t index);

// The positional param at `index` as a signed integer (e.g. getnetworkhashps's
// `height`, where -1 means the tip). Accepts a JSON number or a numeric string.
// `fallback` when the param is absent or null; nullopt when it is present but
// not an integer, so the handler can report invalid params.
std::optional<int64_t> params_int(std::string_view params_json, size_t index,
                                       int64_t fallback);

// The positional param at `index` as a boolean (e.g. getblockheader's
// `verbose`). `fallback` when the param is absent or null; nullopt when it is
// present but not a JSON boolean, so the handler can report invalid params.
std::optional<bool> params_bool(std::string_view params_json, size_t index, bool fallback);

// Build the response envelopes. `result_raw` / `id_raw` are already-serialized
// JSON fragments and are emitted verbatim.
std::string build_success(std::string_view id_raw, std::string_view result_raw);
std::string build_error(std::string_view id_raw, int code, std::string_view message);

// Ergonomic wrapper over simdjson's low-level string_builder. It owns comma and
// colon placement plus object/array nesting, so a handler only describes the
// shape of its result. All RPC result serialization goes through this (simdjson).
struct writer {
    writer();

    writer& begin_object();
    writer& end_object();
    writer& begin_array();
    writer& end_array();

    // Object key. The next value() call supplies its value.
    writer& key(std::string_view k);

    // Scalar values (quoted+escaped for strings; verbatim for value_raw).
    writer& value(std::string_view s);
    writer& value(char const* s);
    writer& value(bool b);
    writer& value(int64_t n);
    writer& value(uint64_t n);
    writer& value(double d);
    writer& value_raw(std::string_view raw_json);
    writer& value_null();

    // key + value in one call.
    template <typename T>
    writer& field(std::string_view k, T const& v) {
        key(k);
        value(v);
        return *this;
    }
    writer& field_raw(std::string_view k, std::string_view raw_json) {
        key(k);
        value_raw(raw_json);
        return *this;
    }

    // Finalize to an owned JSON string.
    std::string str();

private:
    void pre_value();

    simdjson::builder::string_builder b_;
    std::vector<bool> first_;   // per nesting level: is the next element the first?
    bool after_key_ = false;    // a key() was just written; value follows a colon
};

} // namespace kth::node::rpc

#endif // KTH_NODE_RPC_JSON_HPP
