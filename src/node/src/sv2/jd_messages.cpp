// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sv2/jd_messages.hpp>

#include <type_traits>
#include <utility>

#include <kth/node/sv2/primitives.hpp>

namespace kth::node::sv2 {

namespace {

template <typename Message>
expect<Message> complete(byte_reader& source, Message message) {
    if ( ! source.is_exhausted()) return std::unexpected(error::operation_failed);
    return message;
}

// A chunk frame has to carry bytes. An empty one is a protocol error.
expect<void> write_nonempty_b0_16m(byte_writer& sink, byte_span value) {
    if (value.empty()) return std::unexpected(error::operation_failed);
    return write_bytes_u24(sink, value);
}

expect<data_chunk> read_nonempty_b0_16m(byte_reader& source) {
    auto const bytes = read_bytes_u24(source);
    if ( ! bytes) return std::unexpected(bytes.error());
    if (bytes->empty()) return std::unexpected(error::operation_failed);
    return data_chunk(bytes->begin(), bytes->end());
}

expect<void> write_hash_seq_u16(byte_writer& sink, std::vector<hash_digest> const& items) {
    if (items.size() > b0_64k_max) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint16_t>(static_cast<uint16_t>(items.size())); ! r) return r;
    for (auto const& hash : items) {
        if (auto r = sink.write_bytes(byte_span{hash}); ! r) return r;
    }
    return {};
}

expect<std::vector<hash_digest>> read_hash_seq_u16(byte_reader& source) {
    auto const count = source.read_little_endian<uint16_t>();
    if ( ! count) return std::unexpected(count.error());
    if (*count > source.remaining_size() / hash_size) return std::unexpected(error::operation_failed);
    std::vector<hash_digest> result;
    result.reserve(*count);
    for (size_t i = 0; i < *count; ++i) {
        auto const hash = source.read_array<hash_size>();
        if ( ! hash) return std::unexpected(hash.error());
        result.push_back(*hash);
    }
    return result;
}

expect<void> write_u16_seq(byte_writer& sink, std::vector<uint16_t> const& items) {
    if (items.size() > b0_64k_max) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint16_t>(static_cast<uint16_t>(items.size())); ! r) return r;
    for (auto const item : items) {
        if (auto r = sink.write_little_endian<uint16_t>(item); ! r) return r;
    }
    return {};
}

expect<std::vector<uint16_t>> read_u16_seq(byte_reader& source) {
    auto const count = source.read_little_endian<uint16_t>();
    if ( ! count) return std::unexpected(count.error());
    if (*count > source.remaining_size() / sizeof(uint16_t)) {
        return std::unexpected(error::operation_failed);
    }
    std::vector<uint16_t> items;
    items.reserve(*count);
    for (size_t i = 0; i < *count; ++i) {
        auto const item = source.read_little_endian<uint16_t>();
        if ( ! item) return std::unexpected(item.error());
        items.push_back(*item);
    }
    return items;
}

size_t u16_seq_size(std::vector<uint16_t> const& items) {
    return 2 + 2 * items.size();
}

expect<void> write_u32_seq_u16(byte_writer& sink, std::vector<uint32_t> const& items) {
    if (items.size() > b0_64k_max) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint16_t>(static_cast<uint16_t>(items.size())); ! r) return r;
    for (auto const item : items) {
        if (auto r = sink.write_little_endian<uint32_t>(item); ! r) return r;
    }
    return {};
}

expect<std::vector<uint32_t>> read_u32_seq_u16(byte_reader& source) {
    auto const count = source.read_little_endian<uint16_t>();
    if ( ! count) return std::unexpected(count.error());
    if (*count > source.remaining_size() / sizeof(uint32_t)) {
        return std::unexpected(error::operation_failed);
    }
    std::vector<uint32_t> items;
    items.reserve(*count);
    for (size_t i = 0; i < *count; ++i) {
        auto const item = source.read_little_endian<uint32_t>();
        if ( ! item) return std::unexpected(item.error());
        items.push_back(*item);
    }
    return items;
}

} // namespace

expect<void> allocate_mining_job_token::to_data(byte_writer& sink) const {
    if (auto r = write_string_u8(sink, user_identifier); ! r) return r;
    return sink.write_little_endian<uint32_t>(request_id);
}

expect<allocate_mining_job_token> allocate_mining_job_token::from_data(byte_reader& source) {
    auto user_identifier = read_string_u8(source);
    if ( ! user_identifier) return std::unexpected(user_identifier.error());
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    return complete(source, allocate_mining_job_token{std::move(*user_identifier), *request_id});
}

expect<void> allocate_mining_job_token_success::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    if (auto r = write_bytes_u8(sink, mining_job_token); ! r) return r;
    return write_bytes_u16(sink, coinbase_tx_outputs);
}

expect<allocate_mining_job_token_success> allocate_mining_job_token_success::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto const mining_job_token = read_bytes_u8(source);
    if ( ! mining_job_token) return std::unexpected(mining_job_token.error());
    auto const coinbase_tx_outputs = read_bytes_u16(source);
    if ( ! coinbase_tx_outputs) return std::unexpected(coinbase_tx_outputs.error());
    return complete(source, allocate_mining_job_token_success{*request_id,
        data_chunk(mining_job_token->begin(), mining_job_token->end()),
        data_chunk(coinbase_tx_outputs->begin(), coinbase_tx_outputs->end())});
}

size_t declare_mining_job::serialized_size() const {
    return 4 + 1 + mining_job_token.size() + 4 + 2 + coinbase_tx_prefix.size()
        + 2 + coinbase_tx_suffix.size() + 2 + hash_size * wtxid_list.size() + 2 + excess_data.size();
}

expect<void> declare_mining_job::to_data(byte_writer& sink) const {
    // msg_length is a U24. The hash list of a full template can pass 1 MiB
    // and still be a legal frame.
    if (serialized_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    if (auto r = write_bytes_u8(sink, mining_job_token); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(version); ! r) return r;
    if (auto r = write_bytes_u16(sink, coinbase_tx_prefix); ! r) return r;
    if (auto r = write_bytes_u16(sink, coinbase_tx_suffix); ! r) return r;
    if (auto r = write_hash_seq_u16(sink, wtxid_list); ! r) return r;
    return write_bytes_u16(sink, excess_data);
}

expect<declare_mining_job> declare_mining_job::from_data(byte_reader& source) {
    if (source.remaining_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto const mining_job_token = read_bytes_u8(source);
    if ( ! mining_job_token) return std::unexpected(mining_job_token.error());
    auto const version = source.read_little_endian<uint32_t>();
    if ( ! version) return std::unexpected(version.error());
    auto const coinbase_tx_prefix = read_bytes_u16(source);
    if ( ! coinbase_tx_prefix) return std::unexpected(coinbase_tx_prefix.error());
    auto const coinbase_tx_suffix = read_bytes_u16(source);
    if ( ! coinbase_tx_suffix) return std::unexpected(coinbase_tx_suffix.error());
    auto wtxid_list = read_hash_seq_u16(source);
    if ( ! wtxid_list) return std::unexpected(wtxid_list.error());
    auto const excess_data = read_bytes_u16(source);
    if ( ! excess_data) return std::unexpected(excess_data.error());
    return complete(source, declare_mining_job{*request_id,
        data_chunk(mining_job_token->begin(), mining_job_token->end()), *version,
        data_chunk(coinbase_tx_prefix->begin(), coinbase_tx_prefix->end()),
        data_chunk(coinbase_tx_suffix->begin(), coinbase_tx_suffix->end()),
        std::move(*wtxid_list), data_chunk(excess_data->begin(), excess_data->end())});
}

expect<void> declare_mining_job_success::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return write_bytes_u8(sink, new_mining_job_token);
}

expect<declare_mining_job_success> declare_mining_job_success::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto const token = read_bytes_u8(source);
    if ( ! token) return std::unexpected(token.error());
    return complete(source, declare_mining_job_success{*request_id, data_chunk(token->begin(), token->end())});
}

expect<void> declare_mining_job_error::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    if (auto r = write_string_u8(sink, error_code); ! r) return r;
    return write_bytes_u16(sink, error_details);
}

expect<declare_mining_job_error> declare_mining_job_error::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto error_code = read_string_u8(source);
    if ( ! error_code) return std::unexpected(error_code.error());
    auto const details = read_bytes_u16(source);
    if ( ! details) return std::unexpected(details.error());
    return complete(source, declare_mining_job_error{*request_id, std::move(*error_code),
        data_chunk(details->begin(), details->end())});
}

expect<void> provide_missing_transactions::to_data(byte_writer& sink) const {
    if (unknown_tx_position_list.size() > b0_64k_max) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    if (auto r = sink.write_little_endian<uint16_t>(static_cast<uint16_t>(unknown_tx_position_list.size())); ! r) return r;
    for (auto const position : unknown_tx_position_list) {
        if (auto r = sink.write_little_endian<uint16_t>(position); ! r) return r;
    }
    return {};
}

expect<provide_missing_transactions> provide_missing_transactions::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto const count = source.read_little_endian<uint16_t>();
    if ( ! count) return std::unexpected(count.error());
    if (*count > source.remaining_size() / sizeof(uint16_t)) return std::unexpected(error::operation_failed);
    std::vector<uint16_t> positions;
    positions.reserve(*count);
    for (size_t i = 0; i < *count; ++i) {
        auto const position = source.read_little_endian<uint16_t>();
        if ( ! position) return std::unexpected(position.error());
        positions.push_back(*position);
    }
    return complete(source, provide_missing_transactions{*request_id, std::move(positions)});
}

size_t provide_missing_transactions_success::serialized_size() const {
    size_t size = 4 + 2;
    for (auto const& tx : transaction_list) size += 3 + tx.size();
    return size;
}

expect<void> provide_missing_transactions_success::to_data(byte_writer& sink) const {
    // The transactions the server asked for, not the whole template. A legal
    // reply can be larger than the 1 MiB inbound cap and at most one U24.
    if (serialized_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return write_bytes_seq_u16(sink, transaction_list);
}

expect<provide_missing_transactions_success> provide_missing_transactions_success::from_data(byte_reader& source) {
    if (source.remaining_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto const count = source.read_little_endian<uint16_t>();
    if ( ! count) return std::unexpected(count.error());
    if (*count > source.remaining_size() / 3) return std::unexpected(error::operation_failed);
    std::vector<data_chunk> transactions;
    transactions.reserve(*count);
    for (size_t i = 0; i < *count; ++i) {
        auto const tx = read_bytes_u24(source);
        if ( ! tx) return std::unexpected(tx.error());
        transactions.emplace_back(tx->begin(), tx->end());
    }
    return complete(source, provide_missing_transactions_success{*request_id, std::move(transactions)});
}

expect<void> push_solution::to_data(byte_writer& sink) const {
    if (extranonce.size() > 32) return std::unexpected(error::operation_failed);
    if (auto r = write_bytes_u8(sink, extranonce); ! r) return r;
    if (auto r = sink.write_bytes(byte_span{prev_hash}); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(nonce); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(ntime); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(nbits); ! r) return r;
    return sink.write_little_endian<uint32_t>(version);
}

expect<push_solution> push_solution::from_data(byte_reader& source) {
    auto const extranonce = read_bytes_u8(source);
    if ( ! extranonce) return std::unexpected(extranonce.error());
    if (extranonce->size() > 32) return std::unexpected(error::operation_failed);
    auto const prev_hash = source.read_array<hash_size>();
    if ( ! prev_hash) return std::unexpected(prev_hash.error());
    auto const nonce = source.read_little_endian<uint32_t>();
    if ( ! nonce) return std::unexpected(nonce.error());
    auto const ntime = source.read_little_endian<uint32_t>();
    if ( ! ntime) return std::unexpected(ntime.error());
    auto const nbits = source.read_little_endian<uint32_t>();
    if ( ! nbits) return std::unexpected(nbits.error());
    auto const version = source.read_little_endian<uint32_t>();
    if ( ! version) return std::unexpected(version.error());
    return complete(source, push_solution{data_chunk(extranonce->begin(), extranonce->end()),
        *prev_hash, *nonce, *ntime, *nbits, *version});
}

size_t set_custom_mining_job::serialized_size() const {
    return 4 + 4 + 1 + mining_job_token.size() + 4 + hash_size + 4 + 4 + 4
        + 1 + coinbase_prefix.size() + 4 + 2 + coinbase_tx_outputs.size() + 4
        + 1 + hash_size * merkle_path.size();
}

expect<void> set_custom_mining_job::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(channel_id); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    if (auto r = write_bytes_u8(sink, mining_job_token); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(version); ! r) return r;
    if (auto r = sink.write_bytes(byte_span{prev_hash}); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(ntime_start); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(nbits); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(coinbase_tx_version); ! r) return r;
    if (auto r = write_bytes_u8(sink, coinbase_prefix); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(coinbase_tx_input_sequence); ! r) return r;
    if (auto r = write_bytes_u16(sink, coinbase_tx_outputs); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(coinbase_tx_locktime); ! r) return r;
    return write_hash_seq_u8(sink, merkle_path);
}

expect<set_custom_mining_job> set_custom_mining_job::from_data(byte_reader& source) {
    auto const channel_id = source.read_little_endian<uint32_t>();
    if ( ! channel_id) return std::unexpected(channel_id.error());
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto const token = read_bytes_u8(source);
    if ( ! token) return std::unexpected(token.error());
    auto const version = source.read_little_endian<uint32_t>();
    if ( ! version) return std::unexpected(version.error());
    auto const prev_hash = source.read_array<hash_size>();
    if ( ! prev_hash) return std::unexpected(prev_hash.error());
    auto const ntime_start = source.read_little_endian<uint32_t>();
    if ( ! ntime_start) return std::unexpected(ntime_start.error());
    auto const nbits = source.read_little_endian<uint32_t>();
    if ( ! nbits) return std::unexpected(nbits.error());
    auto const coinbase_tx_version = source.read_little_endian<uint32_t>();
    if ( ! coinbase_tx_version) return std::unexpected(coinbase_tx_version.error());
    auto const coinbase_prefix = read_bytes_u8(source);
    if ( ! coinbase_prefix) return std::unexpected(coinbase_prefix.error());
    auto const input_sequence = source.read_little_endian<uint32_t>();
    if ( ! input_sequence) return std::unexpected(input_sequence.error());
    auto const outputs = read_bytes_u16(source);
    if ( ! outputs) return std::unexpected(outputs.error());
    auto const locktime = source.read_little_endian<uint32_t>();
    if ( ! locktime) return std::unexpected(locktime.error());
    auto merkle_path = read_hash_seq_u8(source);
    if ( ! merkle_path) return std::unexpected(merkle_path.error());
    return complete(source, set_custom_mining_job{*channel_id, *request_id,
        data_chunk(token->begin(), token->end()), *version, *prev_hash, *ntime_start,
        *nbits, *coinbase_tx_version, data_chunk(coinbase_prefix->begin(), coinbase_prefix->end()),
        *input_sequence, data_chunk(outputs->begin(), outputs->end()), *locktime, std::move(*merkle_path)});
}

expect<void> set_custom_mining_job_success::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(channel_id); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return sink.write_little_endian<uint32_t>(job_id);
}

expect<set_custom_mining_job_success> set_custom_mining_job_success::from_data(byte_reader& source) {
    auto const channel_id = source.read_little_endian<uint32_t>();
    if ( ! channel_id) return std::unexpected(channel_id.error());
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto const job_id = source.read_little_endian<uint32_t>();
    if ( ! job_id) return std::unexpected(job_id.error());
    return complete(source, set_custom_mining_job_success{*channel_id, *request_id, *job_id});
}

size_t request_extensions::serialized_size() const {
    return 2 + u16_seq_size(requested_extensions);
}

expect<void> request_extensions::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint16_t>(request_id); ! r) return r;
    return write_u16_seq(sink, requested_extensions);
}

expect<request_extensions> request_extensions::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint16_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto requested = read_u16_seq(source);
    if ( ! requested) return std::unexpected(requested.error());
    return complete(source, request_extensions{*request_id, std::move(*requested)});
}

size_t request_extensions_success::serialized_size() const {
    return 2 + u16_seq_size(supported_extensions);
}

expect<void> request_extensions_success::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint16_t>(request_id); ! r) return r;
    return write_u16_seq(sink, supported_extensions);
}

expect<request_extensions_success> request_extensions_success::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint16_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto supported = read_u16_seq(source);
    if ( ! supported) return std::unexpected(supported.error());
    return complete(source, request_extensions_success{*request_id, std::move(*supported)});
}

size_t request_extensions_error::serialized_size() const {
    return 2 + u16_seq_size(unsupported_extensions) + u16_seq_size(required_extensions);
}

expect<void> request_extensions_error::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint16_t>(request_id); ! r) return r;
    if (auto r = write_u16_seq(sink, unsupported_extensions); ! r) return r;
    return write_u16_seq(sink, required_extensions);
}

expect<request_extensions_error> request_extensions_error::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint16_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto unsupported = read_u16_seq(source);
    if ( ! unsupported) return std::unexpected(unsupported.error());
    auto required = read_u16_seq(source);
    if ( ! required) return std::unexpected(required.error());
    return complete(source, request_extensions_error{*request_id,
        std::move(*unsupported), std::move(*required)});
}

namespace {

template <typename Request>
constexpr bool verify_request = std::is_same_v<Request, verify_payout_outputs>;

// RequestPayoutOutputs and VerifyPayoutOutputs share one layout; the verify
// form adds user_identifier after the token.
template <typename Request>
size_t payout_request_size(Request const& message) {
    size_t size = 4 + 1 + message.mining_job_token.size() + 8 + 4 + hash_size + 4
        + 1 + message.coinbase_script_head.size() + 1 + message.operator_name.size()
        + 1 + message.node_subversion.size();
    if constexpr (verify_request<Request>) size += 1 + message.user_identifier.size();
    return size;
}

template <typename Request>
expect<void> write_payout_request(byte_writer& sink, Request const& message) {
    if (auto r = sink.write_little_endian<uint32_t>(message.request_id); ! r) return r;
    if (auto r = write_bytes_u8(sink, message.mining_job_token); ! r) return r;
    if constexpr (verify_request<Request>) {
        if (auto r = write_string_u8(sink, message.user_identifier); ! r) return r;
    }
    if (auto r = sink.write_little_endian<uint64_t>(message.available_payout_value); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(message.height); ! r) return r;
    if (auto r = sink.write_bytes(byte_span{message.prev_hash}); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(message.nbits); ! r) return r;
    if (auto r = write_bytes_u8(sink, message.coinbase_script_head); ! r) return r;
    if (auto r = write_string_u8(sink, message.operator_name); ! r) return r;
    return write_string_u8(sink, message.node_subversion);
}

template <typename Request>
expect<Request> read_payout_request(byte_reader& source) {
    Request message;
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    message.request_id = *request_id;
    auto const token = read_bytes_u8(source);
    if ( ! token) return std::unexpected(token.error());
    message.mining_job_token.assign(token->begin(), token->end());
    if constexpr (verify_request<Request>) {
        auto identifier = read_string_u8(source);
        if ( ! identifier) return std::unexpected(identifier.error());
        message.user_identifier = std::move(*identifier);
    }
    auto const value = source.read_little_endian<uint64_t>();
    if ( ! value) return std::unexpected(value.error());
    message.available_payout_value = *value;
    auto const height = source.read_little_endian<uint32_t>();
    if ( ! height) return std::unexpected(height.error());
    message.height = *height;
    auto const prev_hash = source.read_array<hash_size>();
    if ( ! prev_hash) return std::unexpected(prev_hash.error());
    message.prev_hash = *prev_hash;
    auto const nbits = source.read_little_endian<uint32_t>();
    if ( ! nbits) return std::unexpected(nbits.error());
    message.nbits = *nbits;
    auto const head = read_bytes_u8(source);
    if ( ! head) return std::unexpected(head.error());
    message.coinbase_script_head.assign(head->begin(), head->end());
    auto operator_name = read_string_u8(source);
    if ( ! operator_name) return std::unexpected(operator_name.error());
    message.operator_name = std::move(*operator_name);
    auto node_subversion = read_string_u8(source);
    if ( ! node_subversion) return std::unexpected(node_subversion.error());
    message.node_subversion = std::move(*node_subversion);
    return complete(source, std::move(message));
}

// RequestPayoutOutputs.Success and VerifyPayoutOutputs.Success share one layout.
template <typename Success>
expect<void> write_payout_success(byte_writer& sink, Success const& message) {
    if (auto r = sink.write_little_endian<uint32_t>(message.request_id); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(message.flags); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(message.coinbase_tx_version); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(message.coinbase_tx_input_sequence); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(message.coinbase_tx_locktime); ! r) return r;
    if (auto r = write_bytes_u16(sink, message.coinbase_tx_outputs); ! r) return r;
    return write_bytes_u8(sink, message.coinbase_prefix);
}

template <typename Success>
expect<Success> read_payout_success(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto const flags = source.read_little_endian<uint32_t>();
    if ( ! flags) return std::unexpected(flags.error());
    auto const version = source.read_little_endian<uint32_t>();
    if ( ! version) return std::unexpected(version.error());
    auto const sequence = source.read_little_endian<uint32_t>();
    if ( ! sequence) return std::unexpected(sequence.error());
    auto const locktime = source.read_little_endian<uint32_t>();
    if ( ! locktime) return std::unexpected(locktime.error());
    auto const outputs = read_bytes_u16(source);
    if ( ! outputs) return std::unexpected(outputs.error());
    auto const prefix = read_bytes_u8(source);
    if ( ! prefix) return std::unexpected(prefix.error());
    return complete(source, Success{*request_id, *flags, *version,
        *sequence, *locktime, data_chunk(outputs->begin(), outputs->end()),
        data_chunk(prefix->begin(), prefix->end())});
}

// RequestPayoutOutputs.Error and VerifyPayoutOutputs.Error share one layout.
template <typename Error>
expect<void> write_payout_error(byte_writer& sink, Error const& message) {
    if (auto r = sink.write_little_endian<uint32_t>(message.request_id); ! r) return r;
    return write_string_u8(sink, message.error_code);
}

template <typename Error>
expect<Error> read_payout_error(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto error_code = read_string_u8(source);
    if ( ! error_code) return std::unexpected(error_code.error());
    return complete(source, Error{*request_id, std::move(*error_code)});
}

} // namespace

size_t request_payout_outputs::serialized_size() const {
    return payout_request_size(*this);
}

expect<void> request_payout_outputs::to_data(byte_writer& sink) const {
    return write_payout_request(sink, *this);
}

expect<request_payout_outputs> request_payout_outputs::from_data(byte_reader& source) {
    return read_payout_request<request_payout_outputs>(source);
}

size_t request_payout_outputs_success::serialized_size() const {
    return 4 * 5 + 2 + coinbase_tx_outputs.size() + 1 + coinbase_prefix.size();
}

expect<void> request_payout_outputs_success::to_data(byte_writer& sink) const {
    return write_payout_success(sink, *this);
}

expect<request_payout_outputs_success> request_payout_outputs_success::from_data(byte_reader& source) {
    return read_payout_success<request_payout_outputs_success>(source);
}

expect<void> request_payout_outputs_error::to_data(byte_writer& sink) const {
    return write_payout_error(sink, *this);
}

expect<request_payout_outputs_error> request_payout_outputs_error::from_data(byte_reader& source) {
    return read_payout_error<request_payout_outputs_error>(source);
}

size_t verify_payout_outputs::serialized_size() const {
    return payout_request_size(*this);
}

expect<void> verify_payout_outputs::to_data(byte_writer& sink) const {
    return write_payout_request(sink, *this);
}

expect<verify_payout_outputs> verify_payout_outputs::from_data(byte_reader& source) {
    return read_payout_request<verify_payout_outputs>(source);
}

size_t verify_payout_outputs_success::serialized_size() const {
    return 4 * 5 + 2 + coinbase_tx_outputs.size() + 1 + coinbase_prefix.size();
}

expect<void> verify_payout_outputs_success::to_data(byte_writer& sink) const {
    return write_payout_success(sink, *this);
}

expect<verify_payout_outputs_success> verify_payout_outputs_success::from_data(byte_reader& source) {
    return read_payout_success<verify_payout_outputs_success>(source);
}

bool verify_payout_outputs_success::same_outputs(request_payout_outputs_success const& pool) const {
    return flags == pool.flags && coinbase_tx_version == pool.coinbase_tx_version
        && coinbase_tx_input_sequence == pool.coinbase_tx_input_sequence
        && coinbase_tx_locktime == pool.coinbase_tx_locktime
        && coinbase_tx_outputs == pool.coinbase_tx_outputs
        && coinbase_prefix == pool.coinbase_prefix;
}

expect<void> verify_payout_outputs_error::to_data(byte_writer& sink) const {
    return write_payout_error(sink, *this);
}

expect<verify_payout_outputs_error> verify_payout_outputs_error::from_data(byte_reader& source) {
    return read_payout_error<verify_payout_outputs_error>(source);
}

expect<void> payout_outputs_stale::to_data(byte_writer& /*sink*/) const {
    return {};
}

expect<payout_outputs_stale> payout_outputs_stale::from_data(byte_reader& source) {
    return complete(source, payout_outputs_stale{});
}

expect<void> declare_mining_job_transactions::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return write_hash_seq_u16(sink, txid_list);
}

expect<declare_mining_job_transactions> declare_mining_job_transactions::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto txids = read_hash_seq_u16(source);
    if ( ! txids) return std::unexpected(txids.error());
    return complete(source, declare_mining_job_transactions{*request_id, std::move(*txids)});
}

expect<void> provide_missing_transactions_positions::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return write_u32_seq_u16(sink, unknown_tx_position_list);
}

expect<provide_missing_transactions_positions> provide_missing_transactions_positions::from_data(
    byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto positions = read_u32_seq_u16(source);
    if ( ! positions) return std::unexpected(positions.error());
    return complete(source, provide_missing_transactions_positions{*request_id, std::move(*positions)});
}

size_t request_transaction_data_transactions::serialized_size() const {
    size_t size = 8 + 2;
    for (auto const& tx : transaction_list) size += 3 + tx.size();
    return size;
}

expect<void> request_transaction_data_transactions::to_data(byte_writer& sink) const {
    // A page fills at most one frame.
    if (serialized_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint64_t>(template_id); ! r) return r;
    return write_bytes_seq_u16(sink, transaction_list);
}

expect<request_transaction_data_transactions> request_transaction_data_transactions::from_data(
    byte_reader& source) {
    if (source.remaining_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    auto const template_id = source.read_little_endian<uint64_t>();
    if ( ! template_id) return std::unexpected(template_id.error());
    auto const count = source.read_little_endian<uint16_t>();
    if ( ! count) return std::unexpected(count.error());
    if (*count > source.remaining_size() / 3) return std::unexpected(error::operation_failed);
    std::vector<data_chunk> transactions;
    transactions.reserve(*count);
    for (size_t i = 0; i < *count; ++i) {
        auto const tx = read_bytes_u24(source);
        if ( ! tx) return std::unexpected(tx.error());
        transactions.emplace_back(tx->begin(), tx->end());
    }
    return complete(source, request_transaction_data_transactions{*template_id, std::move(transactions)});
}

expect<void> request_transaction_data_kept::to_data(byte_writer& sink) const {
    if (serialized_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint64_t>(template_id); ! r) return r;
    if (auto r = sink.write_little_endian<uint64_t>(base_template_id); ! r) return r;
    return write_bytes_u24(sink, kept);
}

expect<request_transaction_data_kept> request_transaction_data_kept::from_data(byte_reader& source) {
    if (source.remaining_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    auto const template_id = source.read_little_endian<uint64_t>();
    if ( ! template_id) return std::unexpected(template_id.error());
    auto const base_template_id = source.read_little_endian<uint64_t>();
    if ( ! base_template_id) return std::unexpected(base_template_id.error());
    auto const kept = read_bytes_u24(source);
    if ( ! kept) return std::unexpected(kept.error());
    return complete(source, request_transaction_data_kept{*template_id, *base_template_id,
        data_chunk(kept->begin(), kept->end())});
}

expect<void> submit_solution_coinbase_tx::to_data(byte_writer& sink) const {
    // An empty piece would close the connection (CHIP 0x4C54, chunking rule 1).
    if (coinbase_tx_chunk.empty()) return std::unexpected(error::operation_failed);
    if (serialized_size() > jd_frame_max_payload) return std::unexpected(error::operation_failed);
    if (auto r = sink.write_little_endian<uint64_t>(template_id); ! r) return r;
    return write_bytes_u24(sink, coinbase_tx_chunk);
}

expect<submit_solution_coinbase_tx> submit_solution_coinbase_tx::from_data(byte_reader& source) {
    auto const template_id = source.read_little_endian<uint64_t>();
    if ( ! template_id) return std::unexpected(template_id.error());
    auto const chunk = read_bytes_u24(source);
    if ( ! chunk) return std::unexpected(chunk.error());
    if (chunk->empty()) return std::unexpected(error::bad_stream);
    return complete(source, submit_solution_coinbase_tx{*template_id,
        data_chunk(chunk->begin(), chunk->end())});
}

expect<void> template_limits::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint64_t>(template_id); ! r) return r;
    if (auto r = sink.write_little_endian<uint64_t>(block_size_limit); ! r) return r;
    if (auto r = sink.write_little_endian<uint64_t>(max_tx_size); ! r) return r;
    if (auto r = sink.write_little_endian<uint64_t>(max_coinbase_size); ! r) return r;
    return sink.write_little_endian<uint32_t>(min_tx_size);
}

expect<template_limits> template_limits::from_data(byte_reader& source) {
    auto const template_id = source.read_little_endian<uint64_t>();
    if ( ! template_id) return std::unexpected(template_id.error());
    auto const block_size_limit = source.read_little_endian<uint64_t>();
    if ( ! block_size_limit) return std::unexpected(block_size_limit.error());
    auto const max_tx_size = source.read_little_endian<uint64_t>();
    if ( ! max_tx_size) return std::unexpected(max_tx_size.error());
    auto const max_coinbase_size = source.read_little_endian<uint64_t>();
    if ( ! max_coinbase_size) return std::unexpected(max_coinbase_size.error());
    auto const min_tx_size = source.read_little_endian<uint32_t>();
    if ( ! min_tx_size) return std::unexpected(min_tx_size.error());
    return complete(source, template_limits{*template_id, *block_size_limit, *max_tx_size,
        *max_coinbase_size, *min_tx_size});
}

expect<void> declare_mining_job_coinbase_suffix::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return write_nonempty_b0_16m(sink, chunk);
}

expect<declare_mining_job_coinbase_suffix> declare_mining_job_coinbase_suffix::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto chunk = read_nonempty_b0_16m(source);
    if ( ! chunk) return std::unexpected(chunk.error());
    return complete(source, declare_mining_job_coinbase_suffix{*request_id, std::move(*chunk)});
}

expect<void> allocate_mining_job_token_coinbase_outputs::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return write_nonempty_b0_16m(sink, chunk);
}

expect<allocate_mining_job_token_coinbase_outputs> allocate_mining_job_token_coinbase_outputs::from_data(
    byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto chunk = read_nonempty_b0_16m(source);
    if ( ! chunk) return std::unexpected(chunk.error());
    return complete(source, allocate_mining_job_token_coinbase_outputs{*request_id, std::move(*chunk)});
}

expect<void> payout_outputs_chunk::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return write_nonempty_b0_16m(sink, chunk);
}

expect<payout_outputs_chunk> payout_outputs_chunk::from_data(byte_reader& source) {
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto chunk = read_nonempty_b0_16m(source);
    if ( ! chunk) return std::unexpected(chunk.error());
    return complete(source, payout_outputs_chunk{*request_id, std::move(*chunk)});
}

expect<void> set_custom_mining_job_error::to_data(byte_writer& sink) const {
    if (auto r = sink.write_little_endian<uint32_t>(channel_id); ! r) return r;
    if (auto r = sink.write_little_endian<uint32_t>(request_id); ! r) return r;
    return write_string_u8(sink, error_code);
}

expect<set_custom_mining_job_error> set_custom_mining_job_error::from_data(byte_reader& source) {
    auto const channel_id = source.read_little_endian<uint32_t>();
    if ( ! channel_id) return std::unexpected(channel_id.error());
    auto const request_id = source.read_little_endian<uint32_t>();
    if ( ! request_id) return std::unexpected(request_id.error());
    auto error_code = read_string_u8(source);
    if ( ! error_code) return std::unexpected(error_code.error());
    return complete(source, set_custom_mining_job_error{*channel_id, *request_id, std::move(*error_code)});
}

} // namespace kth::node::sv2
