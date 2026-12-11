// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/rpc/json.hpp>

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>

#include <kth/infrastructure/formats/base_16.hpp>

namespace kth::node::rpc {

namespace {

// Copy the raw JSON text of an on-demand value into `out`. Returns false if the
// value could not be materialized.
bool copy_raw(simdjson::ondemand::value value, std::string& out) {
    std::string_view raw;
    if (value.raw_json().get(raw) != simdjson::SUCCESS) {
        return false;
    }
    out.assign(raw);
    return true;
}

template <typename T, typename Read>
std::optional<T> scalar_param(std::string_view params_json, size_t index, Read read) {
    simdjson::ondemand::parser parser;
    simdjson::padded_string padded(params_json);
    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) {
        return std::nullopt;
    }
    simdjson::ondemand::array arr;
    if (doc.get_array().get(arr) != simdjson::SUCCESS) {
        return std::nullopt;
    }
    size_t i = 0;
    for (auto element : arr) {
        if (i++ == index) {
            simdjson::ondemand::value value;
            if (element.get(value) != simdjson::SUCCESS) {
                return std::nullopt;
            }
            return read(value);
        }
    }
    return std::nullopt;
}

} // namespace

std::optional<size_t> params_array_size(std::string_view params_json) {
    if (params_json.empty()) {
        return std::nullopt;
    }
    simdjson::ondemand::parser parser;
    simdjson::padded_string padded(params_json);
    simdjson::ondemand::document doc;
    simdjson::ondemand::array arr;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS ||
        doc.get_array().get(arr) != simdjson::SUCCESS) {
        return std::nullopt;
    }
    size_t count = 0;
    for (auto element : arr) {
        simdjson::ondemand::value value;
        simdjson::ondemand::json_type type;
        if (element.get(value) != simdjson::SUCCESS ||
            value.type().get(type) != simdjson::SUCCESS) {
            return std::nullopt;
        }
        switch (type) {
            case simdjson::ondemand::json_type::null: {
                bool is_null = false;
                if (value.is_null().get(is_null) != simdjson::SUCCESS || ! is_null) {
                    return std::nullopt;
                }
                break;
            }
            case simdjson::ondemand::json_type::boolean: {
                bool flag = false;
                if (value.get_bool().get(flag) != simdjson::SUCCESS) {
                    return std::nullopt;
                }
                break;
            }
            case simdjson::ondemand::json_type::number: {
                simdjson::ondemand::number num;
                auto const err = value.get_number().get(num);
                if (err != simdjson::SUCCESS && err != simdjson::BIGINT_ERROR) {
                    return std::nullopt;
                }
                break;
            }
            case simdjson::ondemand::json_type::string: {
                std::string_view text;
                if (value.get_string().get(text) != simdjson::SUCCESS) {
                    return std::nullopt;
                }
                break;
            }
            case simdjson::ondemand::json_type::array:
            case simdjson::ondemand::json_type::object: {
                std::string_view raw;
                if (value.raw_json().get(raw) != simdjson::SUCCESS) {
                    return std::nullopt;
                }
                break;
            }
        }
        ++count;
    }
    if ( ! doc.at_end()) {
        return std::nullopt;
    }
    return count;
}

std::optional<std::string> params_string(std::string_view params_json, size_t index) {
    return scalar_param<std::string>(params_json, index,
        [](simdjson::ondemand::value value) -> std::optional<std::string> {
            std::string_view text;
            if (value.get_string().get(text) != simdjson::SUCCESS) {
                return std::nullopt;
            }
            return std::string(text);
        });
}

std::optional<int32_t> params_int32(std::string_view params_json, size_t index) {
    return scalar_param<int32_t>(params_json, index,
        [](simdjson::ondemand::value value) -> std::optional<int32_t> {
            int32_t number{};
            if (value.get_int32().get(number) != simdjson::SUCCESS) {
                return std::nullopt;
            }
            return number;
        });
}

std::optional<shv_commitment_param> params_shv_commitment(
    std::string_view params_json, size_t index) {
    return scalar_param<shv_commitment_param>(params_json, index,
        [](simdjson::ondemand::value value) -> std::optional<shv_commitment_param> {
            simdjson::ondemand::json_type type;
            if (value.type().get(type) != simdjson::SUCCESS ||
                type != simdjson::ondemand::json_type::number) {
                return std::nullopt;
            }
            simdjson::ondemand::number num;
            if (value.get_number().get(num) != simdjson::SUCCESS) {
                return std::nullopt;
            }
            if (num.is_uint64()) {
                return shv_commitment_param{.negative = false, .height = num.get_uint64()};
            }
            if (num.is_int64()) {
                auto const signed_val = num.get_int64();
                if (signed_val < 0) {
                    return shv_commitment_param{.negative = true, .height = 0};
                }
                return shv_commitment_param{.negative = false, .height = uint64_t(signed_val)};
            }
            return std::nullopt;
        });
}

std::optional<shv_block_selector> params_shv_selector(
    std::string_view params_json, size_t index) {
    return scalar_param<shv_block_selector>(params_json, index,
        [](simdjson::ondemand::value value) -> std::optional<shv_block_selector> {
            simdjson::ondemand::json_type type;
            if (value.type().get(type) != simdjson::SUCCESS) {
                return std::nullopt;
            }
            if (type == simdjson::ondemand::json_type::number) {
                simdjson::ondemand::number num;
                if (value.get_number().get(num) != simdjson::SUCCESS) {
                    return std::nullopt;
                }
                if (num.is_uint64()) {
                    return shv_block_selector{.by_hash = false, .height = num.get_uint64()};
                }
                if (num.is_int64() && num.get_int64() >= 0) {
                    return shv_block_selector{.by_hash = false, .height = uint64_t(num.get_int64())};
                }
                return std::nullopt;
            }
            if (type == simdjson::ondemand::json_type::string) {
                std::string_view text;
                if (value.get_string().get(text) != simdjson::SUCCESS) {
                    return std::nullopt;
                }
                auto const decoded = decode_hash(text);
                if ( ! decoded) {
                    return std::nullopt;
                }
                return shv_block_selector{.by_hash = true, .height = 0, .hash = *decoded};
            }
            return std::nullopt;
        });
}

std::expected<request, request_error> parse_request(std::string_view body) {
    auto const parse_error = [] {
        return std::unexpected(request_error{make_error(error_code::parse_error, "Parse error")});
    };
    simdjson::ondemand::parser parser;
    simdjson::padded_string padded(body);

    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) {
        return parse_error();
    }

    // A lookup that fails for any reason other than an absent field leaves
    // the document unreadable, so it is the last one. A body that is cut
    // short, or otherwise not JSON, is a parse error.

    // "id" is optional; echoed back verbatim. Absent => "null" (default). Read
    // first, so an error from here on still carries it: a client that sent a
    // batch matches each response to its request by id.
    request req;
    simdjson::ondemand::value id;
    auto const id_read = doc["id"].get(id);
    if (id_read == simdjson::INCORRECT_TYPE) {
        // The body is not an object.
        return std::unexpected(request_error{
            make_error(error_code::invalid_request, "Missing or invalid 'method'")});
    }
    if (id_read != simdjson::SUCCESS && id_read != simdjson::NO_SUCH_FIELD) {
        return parse_error();
    }
    if (id_read == simdjson::SUCCESS && ! copy_raw(id, req.id)) {
        return parse_error();
    }

    // "method" is mandatory and must be a string.
    std::string_view method;
    auto const method_read = doc["method"].get_string().get(method);
    if (method_read == simdjson::NO_SUCH_FIELD || method_read == simdjson::INCORRECT_TYPE) {
        return std::unexpected(request_error{
            make_error(error_code::invalid_request, "Missing or invalid 'method'"), req.id});
    }
    if (method_read != simdjson::SUCCESS) {
        return parse_error();
    }
    req.method.assign(method);

    // "params" is optional (any JSON type) — kept as raw text for the handler.
    simdjson::ondemand::value params;
    auto const params_read = doc["params"].get(params);
    if (params_read != simdjson::SUCCESS && params_read != simdjson::NO_SUCH_FIELD) {
        return parse_error();
    }
    if (params_read == simdjson::SUCCESS && ! copy_raw(params, req.params)) {
        return parse_error();
    }

    return req;
}

bool is_batch(std::string_view body) {
    auto const first = body.find_first_not_of(" \t\n\r");
    return first != std::string_view::npos && body[first] == '[';
}

std::expected<std::vector<batch_member>, rpc_error> parse_batch(std::string_view body) {
    auto const parse_error = [] {
        return std::unexpected(make_error(error_code::parse_error, "Parse error"));
    };
    simdjson::ondemand::parser parser;
    simdjson::padded_string padded(body);

    simdjson::ondemand::document doc;
    simdjson::ondemand::array members;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS ||
        doc.get_array().get(members) != simdjson::SUCCESS) {
        return parse_error();
    }

    std::vector<batch_member> out;
    for (auto element : members) {
        simdjson::ondemand::value value;
        simdjson::ondemand::json_type type;
        std::string_view raw;
        // The type is read first: raw_json() consumes an object or an array.
        if (element.get(value) != simdjson::SUCCESS ||
            value.type().get(type) != simdjson::SUCCESS ||
            value.raw_json().get(raw) != simdjson::SUCCESS) {
            return parse_error();
        }
        out.push_back({std::string(raw), type == simdjson::ondemand::json_type::object});
    }
    // Nothing may follow the array.
    if ( ! doc.at_end()) {
        return parse_error();
    }
    return out;
}

std::vector<std::string> params_strings(std::string_view params_json) {
    std::vector<std::string> out;
    if (params_json.empty()) {
        return out;
    }

    simdjson::ondemand::parser parser;
    simdjson::padded_string padded(params_json);

    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) {
        return out;
    }

    simdjson::ondemand::array arr;
    if (doc.get_array().get(arr) != simdjson::SUCCESS) {
        return out;
    }

    for (auto element : arr) {
        simdjson::ondemand::value value;
        std::string_view text;
        if (element.get(value) == simdjson::SUCCESS &&
            value.get_string().get(text) == simdjson::SUCCESS) {
            out.emplace_back(text);
        } else {
            out.emplace_back();
        }
    }
    return out;
}

std::optional<uint64_t> params_uint(std::string_view params_json, size_t index) {
    if (params_json.empty()) {
        return std::nullopt;
    }

    simdjson::ondemand::parser parser;
    simdjson::padded_string padded(params_json);

    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) {
        return std::nullopt;
    }

    simdjson::ondemand::array arr;
    if (doc.get_array().get(arr) != simdjson::SUCCESS) {
        return std::nullopt;
    }

    size_t i = 0;
    for (auto element : arr) {
        if (i != index) {
            ++i;
            continue;
        }
        simdjson::ondemand::value value;
        std::string_view raw;
        if (element.get(value) != simdjson::SUCCESS ||
            value.raw_json().get(raw) != simdjson::SUCCESS) {
            return std::nullopt;
        }
        // Accept a bare number ("0") or a quoted numeric string ("\"0\"").
        std::string_view text = raw;
        if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
            text = text.substr(1, text.size() - 2);
        }
        uint64_t out = 0;
        auto const [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
        if (ec == std::errc{} && ptr == text.data() + text.size()) {
            return out;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<int64_t> params_int(std::string_view params_json, size_t index,
                                       int64_t fallback) {
    if (params_json.empty()) {
        return fallback;
    }

    simdjson::ondemand::parser parser;
    simdjson::padded_string padded(params_json);

    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) {
        return fallback;
    }

    simdjson::ondemand::array arr;
    if (doc.get_array().get(arr) != simdjson::SUCCESS) {
        return fallback;
    }

    size_t i = 0;
    for (auto element : arr) {
        if (i != index) {
            ++i;
            continue;
        }
        simdjson::ondemand::value value;
        std::string_view raw;
        if (element.get(value) != simdjson::SUCCESS ||
            value.raw_json().get(raw) != simdjson::SUCCESS) {
            return std::nullopt;
        }
        while ( ! raw.empty() && (raw.back() == ' ' || raw.back() == '\t' ||
                                  raw.back() == '\n' || raw.back() == '\r')) {
            raw.remove_suffix(1);
        }
        if (raw == "null") {
            return fallback;
        }
        // Accept a bare number ("-1") or a quoted numeric string ("\"-1\"").
        std::string_view text = raw;
        if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
            text = text.substr(1, text.size() - 2);
        }
        int64_t out = 0;
        auto const [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
        if (ec == std::errc{} && ptr == text.data() + text.size()) {
            return out;
        }
        return std::nullopt;
    }
    return fallback;
}

std::optional<bool> params_bool(std::string_view params_json, size_t index, bool fallback) {
    if (params_json.empty()) {
        return fallback;
    }

    simdjson::ondemand::parser parser;
    simdjson::padded_string padded(params_json);

    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) {
        return fallback;
    }

    simdjson::ondemand::array arr;
    if (doc.get_array().get(arr) != simdjson::SUCCESS) {
        return fallback;
    }

    size_t i = 0;
    for (auto element : arr) {
        if (i != index) {
            ++i;
            continue;
        }
        simdjson::ondemand::value value;
        simdjson::ondemand::json_type type;
        if (element.get(value) != simdjson::SUCCESS ||
            value.type().get(type) != simdjson::SUCCESS) {
            return std::nullopt;
        }
        if (type == simdjson::ondemand::json_type::null) {
            return fallback;
        }
        bool out = false;
        if (type == simdjson::ondemand::json_type::boolean &&
            value.get_bool().get(out) == simdjson::SUCCESS) {
            return out;
        }
        return std::nullopt;
    }
    return fallback;
}

std::string build_success(std::string_view id_raw, std::string_view result_raw) {
    writer w;
    w.begin_object();
    w.field_raw("result", result_raw.empty() ? "null" : result_raw);
    w.key("error").value_null();
    w.field_raw("id", id_raw.empty() ? "null" : id_raw);
    w.end_object();
    return w.str();
}

std::string build_error(std::string_view id_raw, int code, std::string_view message) {
    writer w;
    w.begin_object();
    w.key("result").value_null();
    w.key("error").begin_object();
    w.field("code", int64_t(code));
    w.field("message", message);
    w.end_object();
    w.field_raw("id", id_raw.empty() ? "null" : id_raw);
    w.end_object();
    return w.str();
}

// ---- writer ---------------------------------------------------------------

writer::writer() = default;

void writer::pre_value() {
    if (after_key_) {
        after_key_ = false;
        return;
    }
    if ( ! first_.empty()) {
        if ( ! first_.back()) {
            b_.append_comma();
        }
        first_.back() = false;
    }
}

writer& writer::begin_object() {
    pre_value();
    b_.start_object();
    first_.push_back(true);
    return *this;
}

writer& writer::end_object() {
    b_.end_object();
    if ( ! first_.empty()) {
        first_.pop_back();
    }
    return *this;
}

writer& writer::begin_array() {
    pre_value();
    b_.start_array();
    first_.push_back(true);
    return *this;
}

writer& writer::end_array() {
    b_.end_array();
    if ( ! first_.empty()) {
        first_.pop_back();
    }
    return *this;
}

writer& writer::key(std::string_view k) {
    if ( ! first_.empty()) {
        if ( ! first_.back()) {
            b_.append_comma();
        }
        first_.back() = false;
    }
    b_.escape_and_append_with_quotes(k);
    b_.append_colon();
    after_key_ = true;
    return *this;
}

writer& writer::value(std::string_view s) {
    pre_value();
    b_.escape_and_append_with_quotes(s);
    return *this;
}

writer& writer::value(char const* s) {
    return value(std::string_view(s));
}

writer& writer::value(bool b) {
    pre_value();
    b_.append_raw(b ? "true" : "false");
    return *this;
}

writer& writer::value(int64_t n) {
    pre_value();
    b_.append(n);
    return *this;
}

writer& writer::value(uint64_t n) {
    pre_value();
    b_.append(n);
    return *this;
}

writer& writer::value(double d) {
    pre_value();
    b_.append(d);
    return *this;
}

writer& writer::value_raw(std::string_view raw_json) {
    pre_value();
    b_.append_raw(raw_json);
    return *this;
}

writer& writer::value_null() {
    pre_value();
    b_.append_raw("null");
    return *this;
}

std::string writer::str() {
    std::string_view sv;
    if (b_.view().get(sv) != simdjson::SUCCESS) {
        return "null";
    }
    return std::string(sv);
}

} // namespace kth::node::rpc
