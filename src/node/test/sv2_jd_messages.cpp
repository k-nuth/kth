// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <kth/node/sv2/jd_messages.hpp>
#include <kth/node/sv2/mining_messages.hpp>
#include <kth/node/sv2/primitives.hpp>

using namespace kth;
using namespace kth::node::sv2;

namespace {

hash_digest marked_hash(uint8_t first) {
    hash_digest hash{};
    for (size_t i = 0; i < hash.size(); ++i) hash[i] = static_cast<uint8_t>(first + i);
    return hash;
}

template <typename Message>
Message require_codec(Message const& message) {
    auto const bytes = to_data_chunk(message);
    REQUIRE(bytes.size() == message.serialized_size());
    auto const parsed = from_data_chunk<Message>(bytes);
    REQUIRE(parsed.has_value());
    REQUIRE(to_data_chunk(*parsed) == bytes);
    // Every field must arrive in full, and a future core field is not silently
    // accepted. Transport tests separately exercise these bytes across reads.
    for (size_t size = 0; size < bytes.size(); ++size) {
        INFO("truncated size " << size);
        REQUIRE_FALSE(from_data_chunk<Message>(byte_span(bytes).first(size)).has_value());
        data_chunk output(size);
        byte_writer writer(output);
        REQUIRE_FALSE(message.to_data(writer).has_value());
    }
    auto trailing = bytes;
    trailing.push_back(0);
    REQUIRE_FALSE(from_data_chunk<Message>(trailing).has_value());
    return *parsed;
}

template <typename Message>
void require_refused(Message const& message) {
    data_chunk bytes(message.serialized_size());
    byte_writer writer(bytes);
    REQUIRE_FALSE(message.to_data(writer).has_value());
}

} // namespace

TEST_CASE("sv2 jd allocation keeps identity before request id and outputs opaque", "[sv2 jd]") {
    allocate_mining_job_token const request{"u", 0x04030201u};
    REQUIRE(to_data_chunk(request) == data_chunk{1, 'u', 1, 2, 3, 4});
    auto const parsed = require_codec(request);
    REQUIRE(parsed.user_identifier == "u");
    REQUIRE(parsed.request_id == 0x04030201u);
    REQUIRE(allocate_mining_job_token::message_type == 0x50);
    REQUIRE_FALSE(allocate_mining_job_token::channel_message);

    allocate_mining_job_token_success const response{7, {0, 1, 0}, {1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x51}};
    auto const allocation = require_codec(response);
    REQUIRE(allocation.request_id == 7);
    REQUIRE(allocation.mining_job_token == response.mining_job_token);
    REQUIRE(allocation.coinbase_tx_outputs == response.coinbase_tx_outputs);
    REQUIRE(allocate_mining_job_token_success::message_type == 0x51);

    REQUIRE(require_codec(allocate_mining_job_token{}).user_identifier.empty());
    REQUIRE(require_codec(allocate_mining_job_token_success{}).mining_job_token.empty());
    REQUIRE(from_data_chunk<allocate_mining_job_token>(to_data_chunk(
        allocate_mining_job_token{std::string(b0_255_max, 'u'), 1})).has_value());
    REQUIRE(from_data_chunk<allocate_mining_job_token_success>(to_data_chunk(
        allocate_mining_job_token_success{1, data_chunk(b0_255_max, 1), data_chunk(b0_64k_max, 2)})).has_value());
    require_refused(allocate_mining_job_token{std::string(b0_255_max + 1, 'u'), 1});
    require_refused(allocate_mining_job_token_success{1, data_chunk(b0_255_max + 1), {}});
    require_refused(allocate_mining_job_token_success{1, {}, data_chunk(b0_64k_max + 1)});
}

TEST_CASE("sv2 jd declaration preserves coinbase pieces and ordered BCH transaction ids", "[sv2 jd]") {
    declare_mining_job const declaration{42, {4, 0, 5}, 0x20000000u,
        {2, 0, 0, 0, 1, 0}, {0xff, 1, 0, 0}, {marked_hash(1), marked_hash(64)}, {0, 7}};
    auto const parsed = require_codec(declaration);
    REQUIRE(parsed.request_id == 42);
    REQUIRE(parsed.mining_job_token == declaration.mining_job_token);
    REQUIRE(parsed.version == declaration.version);
    REQUIRE(parsed.coinbase_tx_prefix == declaration.coinbase_tx_prefix);
    REQUIRE(parsed.coinbase_tx_suffix == declaration.coinbase_tx_suffix);
    REQUIRE(parsed.wtxid_list == declaration.wtxid_list);
    REQUIRE(parsed.excess_data == declaration.excess_data);
    REQUIRE(declare_mining_job::message_type == 0x57);
    REQUIRE_FALSE(declare_mining_job::channel_message);

    auto const bytes = to_data_chunk(declaration);
    auto const hash_count_offset = 4 + 1 + declaration.mining_job_token.size() + 4
        + 2 + declaration.coinbase_tx_prefix.size() + 2 + declaration.coinbase_tx_suffix.size();
    REQUIRE(bytes[hash_count_offset] == 2);
    REQUIRE(bytes[hash_count_offset + 1] == 0);
    REQUIRE(byte_span(bytes).subspan(hash_count_offset + 2, hash_size).front() == 1);
    REQUIRE(byte_span(bytes).subspan(hash_count_offset + 2 + hash_size, hash_size).front() == 64);

    auto const success = require_codec(declare_mining_job_success{42, {9, 0, 8}});
    REQUIRE(success.request_id == 42);
    REQUIRE(success.new_mining_job_token == data_chunk{9, 0, 8});
    REQUIRE(declare_mining_job_success::message_type == 0x58);
    auto const error = require_codec(declare_mining_job_error{42, "rejected", {0, 3, 0}});
    REQUIRE(error.request_id == 42);
    REQUIRE(error.error_code == "rejected");
    REQUIRE(error.error_details == data_chunk{0, 3, 0});
    REQUIRE(declare_mining_job_error::message_type == 0x59);
    REQUIRE(require_codec(declare_mining_job{}).wtxid_list.empty());
    REQUIRE(require_codec(declare_mining_job_success{}).new_mining_job_token.empty());
    REQUIRE(require_codec(declare_mining_job_error{}).error_details.empty());
}

TEST_CASE("sv2 jd missing transaction codecs retain positions and exact raw bytes", "[sv2 jd]") {
    provide_missing_transactions const request{0x04030201u, {2, 0, 65535}};
    REQUIRE(to_data_chunk(request) == data_chunk{1, 2, 3, 4, 3, 0, 2, 0, 0, 0, 255, 255});
    auto const parsed = require_codec(request);
    REQUIRE(parsed.request_id == request.request_id);
    REQUIRE(parsed.unknown_tx_position_list == request.unknown_tx_position_list);
    REQUIRE(provide_missing_transactions::message_type == 0x55);
    REQUIRE_FALSE(provide_missing_transactions::channel_message);

    provide_missing_transactions_success const response{7, {{0, 1, 0, 0xff}, {0, 0}, {0x51}}};
    REQUIRE(to_data_chunk(response) == data_chunk{7, 0, 0, 0, 3, 0,
        4, 0, 0, 0, 1, 0, 255, 2, 0, 0, 0, 0, 1, 0, 0, 0x51});
    auto const transactions = require_codec(response);
    REQUIRE(transactions.request_id == 7);
    REQUIRE(transactions.transaction_list == response.transaction_list);
    REQUIRE(provide_missing_transactions_success::message_type == 0x56);
    REQUIRE(require_codec(provide_missing_transactions{}).unknown_tx_position_list.empty());
    REQUIRE(require_codec(provide_missing_transactions_success{}).transaction_list.empty());
    REQUIRE(require_codec(provide_missing_transactions_success{7, {{}}}).transaction_list.front().empty());

    REQUIRE(from_data_chunk<provide_missing_transactions>(to_data_chunk(
        provide_missing_transactions{1, std::vector<uint16_t>(b0_64k_max, 65535)})).has_value());
    REQUIRE(from_data_chunk<provide_missing_transactions_success>(to_data_chunk(
        provide_missing_transactions_success{1, std::vector<data_chunk>(b0_64k_max)})).has_value());
    require_refused(provide_missing_transactions{1, std::vector<uint16_t>(b0_64k_max + 1)});
    require_refused(provide_missing_transactions_success{1, std::vector<data_chunk>(b0_64k_max + 1)});
    // The announced transaction length cannot allocate past the frame's bytes.
    REQUIRE_FALSE(from_data_chunk<provide_missing_transactions_success>(
        data_chunk{1, 0, 0, 0, 1, 0, 255, 255, 255}).has_value());
    REQUIRE_FALSE(from_data_chunk<provide_missing_transactions_success>(
        data_chunk{1, 0, 0, 0, 255, 255}).has_value());
}

TEST_CASE("sv2 jd custom job codecs retain consensus and coinbase fields", "[sv2 jd]") {
    set_custom_mining_job const request{3, 7, {4, 0, 9}, 0x20000000u,
        marked_hash(12), 123456, 0x207fffffu, 2, {1, 42}, 0xffffffffu,
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x51}, 0, {marked_hash(80), marked_hash(120)}};
    auto const parsed = require_codec(request);
    REQUIRE(parsed.channel_id == 3);
    REQUIRE(parsed.request_id == 7);
    REQUIRE(parsed.mining_job_token == request.mining_job_token);
    REQUIRE(parsed.version == request.version);
    REQUIRE(parsed.prev_hash == request.prev_hash);
    REQUIRE(parsed.ntime_start == request.ntime_start);
    REQUIRE(parsed.nbits == request.nbits);
    REQUIRE(parsed.coinbase_tx_version == 2);
    REQUIRE(parsed.coinbase_prefix == request.coinbase_prefix);
    REQUIRE(parsed.coinbase_tx_input_sequence == 0xffffffffu);
    REQUIRE(parsed.coinbase_tx_outputs == request.coinbase_tx_outputs);
    REQUIRE(parsed.coinbase_tx_locktime == 0);
    REQUIRE(parsed.merkle_path == request.merkle_path);
    REQUIRE(set_custom_mining_job::message_type == 0x22);
    REQUIRE(set_custom_mining_job::channel_message);
    auto const success = require_codec(set_custom_mining_job_success{3, 7, 11});
    REQUIRE(success.channel_id == 3);
    REQUIRE(success.request_id == 7);
    REQUIRE(success.job_id == 11);
    REQUIRE(set_custom_mining_job_success::message_type == 0x23);
    REQUIRE(set_custom_mining_job_success::channel_message);
    auto const error = require_codec(set_custom_mining_job_error{3, 7, "rejected"});
    REQUIRE(error.channel_id == 3);
    REQUIRE(error.request_id == 7);
    REQUIRE(error.error_code == "rejected");
    REQUIRE(set_custom_mining_job_error::message_type == 0x24);
    REQUIRE(set_custom_mining_job_error::channel_message);
    REQUIRE(require_codec(set_custom_mining_job{}).merkle_path.empty());
    REQUIRE(require_codec(set_custom_mining_job_error{}).error_code.empty());

    auto maximum = request;
    maximum.mining_job_token.resize(b0_255_max);
    maximum.coinbase_prefix.resize(b0_255_max);
    maximum.coinbase_tx_outputs.resize(b0_64k_max);
    maximum.merkle_path.resize(b0_255_max);
    REQUIRE(from_data_chunk<set_custom_mining_job>(to_data_chunk(maximum)).has_value());
    auto invalid = request;
    SECTION("oversized token") { invalid.mining_job_token.resize(b0_255_max + 1); }
    SECTION("oversized script prefix") { invalid.coinbase_prefix.resize(b0_255_max + 1); }
    SECTION("oversized outputs") { invalid.coinbase_tx_outputs.resize(b0_64k_max + 1); }
    SECTION("oversized merkle path") { invalid.merkle_path.resize(b0_255_max + 1); }
    require_refused(invalid);
}

TEST_CASE("sv2 jd solution keeps the full extranonce and solved header fields", "[sv2 jd]") {
    push_solution const message{{0, 1, 2, 0}, marked_hash(33), 0x04030201u,
        0x08070605u, 0x0c0b0a09u, 0x100f0e0du};
    auto const parsed = require_codec(message);
    REQUIRE(parsed.extranonce == message.extranonce);
    REQUIRE(parsed.prev_hash == message.prev_hash);
    REQUIRE(parsed.nonce == message.nonce);
    REQUIRE(parsed.ntime == message.ntime);
    REQUIRE(parsed.nbits == message.nbits);
    REQUIRE(parsed.version == message.version);
    auto const bytes = to_data_chunk(message);
    REQUIRE(data_chunk(bytes.end() - 16, bytes.end()) == data_chunk{1, 2, 3, 4,
        5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16});
    REQUIRE(push_solution::message_type == 0x60);
    REQUIRE_FALSE(push_solution::channel_message);
    REQUIRE(require_codec(push_solution{}).extranonce.empty());
    auto maximum = message;
    maximum.extranonce.resize(32);
    REQUIRE(from_data_chunk<push_solution>(to_data_chunk(maximum)).has_value());
    auto invalid = to_data_chunk(maximum);
    invalid[0] = 33;
    invalid.insert(invalid.begin() + 1, 0);
    REQUIRE_FALSE(from_data_chunk<push_solution>(invalid).has_value());
    maximum.extranonce.resize(33);
    require_refused(maximum);
}

TEST_CASE("sv2 jd declaration and transaction response respect the upstream frame bound", "[sv2 jd]") {
    declare_mining_job declaration;
    declaration.mining_job_token.resize(b0_255_max);
    declaration.coinbase_tx_prefix.resize(b0_64k_max);
    declaration.coinbase_tx_suffix.resize(b0_64k_max);
    declaration.excess_data.resize(b0_64k_max);
    // Even with every field at its maximum, DeclareMiningJob stays under the
    // U24 frame cap; what bounds it is the SEQ0_64K transaction id list.
    declaration.wtxid_list.resize(65535);
    REQUIRE(declaration.serialized_size() <= jd_frame_max_payload);
    REQUIRE(from_data_chunk<declare_mining_job>(to_data_chunk(declaration)).has_value());
    declaration.wtxid_list.push_back({});
    require_refused(declaration);
    REQUIRE_FALSE(from_data_chunk<declare_mining_job>(data_chunk(jd_frame_max_payload + 1)).has_value());

    // ProvideMissingTransactions.Success can reach the U24 frame cap: request id,
    // a SEQ0_64K count and one B0_16M length prefix are 9 bytes of overhead.
    provide_missing_transactions_success transactions{1, {data_chunk(jd_frame_max_payload - 9, 0xab)}};
    REQUIRE(transactions.serialized_size() == jd_frame_max_payload);
    auto const parsed = from_data_chunk<provide_missing_transactions_success>(to_data_chunk(transactions));
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->transaction_list == transactions.transaction_list);
    transactions.transaction_list.front().push_back(0);
    require_refused(transactions);
    REQUIRE_FALSE(from_data_chunk<provide_missing_transactions_success>(data_chunk(jd_frame_max_payload + 1)).has_value());

    declare_mining_job small;
    SECTION("token") { small.mining_job_token.resize(b0_255_max + 1); }
    SECTION("prefix") { small.coinbase_tx_prefix.resize(b0_64k_max + 1); }
    SECTION("suffix") { small.coinbase_tx_suffix.resize(b0_64k_max + 1); }
    SECTION("excess data") { small.excess_data.resize(b0_64k_max + 1); }
    require_refused(small);
    require_refused(declare_mining_job_success{1, data_chunk(b0_255_max + 1)});
    require_refused(declare_mining_job_error{1, std::string(b0_255_max + 1, 'x'), {}});
    require_refused(declare_mining_job_error{1, {}, data_chunk(b0_64k_max + 1)});
    require_refused(set_custom_mining_job_error{1, 2, std::string(b0_255_max + 1, 'x')});
}

TEST_CASE("sv2 jd extension negotiation and payout output messages keep their field order", "[sv2 jd]") {
    REQUIRE(extensions_negotiation_type == 0x0001);
    REQUIRE(requested_payout_outputs_extension == 0x5052);
    REQUIRE(exact_outputs_flag == 1u);
    REQUIRE(error_stale_payout_outputs == "stale-payout-outputs");
    REQUIRE(request_extensions::extension_id == extensions_negotiation_type);
    REQUIRE(request_extensions::message_type == 0x00);
    REQUIRE(request_extensions_success::message_type == 0x01);
    REQUIRE(request_extensions_error::message_type == 0x02);
    REQUIRE_FALSE(request_extensions::channel_message);
    REQUIRE(request_payout_outputs::extension_id == requested_payout_outputs_extension);
    REQUIRE(request_payout_outputs::message_type == 0x00);
    REQUIRE(request_payout_outputs_success::message_type == 0x01);
    REQUIRE(request_payout_outputs_error::message_type == 0x02);
    REQUIRE(payout_outputs_stale::message_type == 0x03);
    REQUIRE_FALSE(request_payout_outputs::channel_message);
    REQUIRE_FALSE(payout_outputs_stale::channel_message);

    // U16 request id, then SEQ0_64K[U16]: count, then one extension id.
    request_extensions const ask{1, {requested_payout_outputs_extension}};
    REQUIRE(to_data_chunk(ask) == data_chunk{0x01, 0x00, 0x01, 0x00, 0x52, 0x50});
    auto const asked = require_codec(ask);
    REQUIRE(asked.request_id == 1);
    REQUIRE(asked.requested_extensions == ask.requested_extensions);
    REQUIRE(require_codec(request_extensions{}).requested_extensions.empty());
    REQUIRE(require_codec(request_extensions_success{7, {0x0004, requested_payout_outputs_extension}})
        .supported_extensions.size() == 2);
    auto const negotiation_error = require_codec(request_extensions_error{4, {0x0004}, {0x00ab}});
    REQUIRE(negotiation_error.unsupported_extensions == std::vector<uint16_t>{0x0004});
    REQUIRE(negotiation_error.required_extensions == std::vector<uint16_t>{0x00ab});
    REQUIRE(require_codec(request_extensions_error{}).required_extensions.empty());

    request_extensions full;
    full.requested_extensions.resize(b0_64k_max, requested_payout_outputs_extension);
    REQUIRE(full.serialized_size() == 2 + 2 + 2 * b0_64k_max);
    REQUIRE(from_data_chunk<request_extensions>(to_data_chunk(full)).has_value());
    request_extensions over;
    over.requested_extensions.resize(b0_64k_max + 1);
    REQUIRE(over.serialized_size() == 2 + 2 + 2 * (b0_64k_max + 1));
    require_refused(over);

    // request id, token, value, height, prev hash, nbits, coinbase script
    // head, operator name, node subversion.
    request_payout_outputs request;
    request.request_id = 0x04030201u;
    request.mining_job_token = {0xaa, 0xbb};
    request.available_payout_value = 0x0807060504030201ull;
    request.height = 101;
    request.prev_hash = marked_hash(1);
    request.nbits = 0x207fffffu;
    request.coinbase_script_head = {0x01, 0x65, 0x04, 0x01, 0x00, 0x00, 0x00};
    request.operator_name = "Op";
    request.node_subversion = "/Knuth:1.5.2/";
    data_chunk const payout_bytes{
        0x01, 0x02, 0x03, 0x04,
        0x02, 0xaa, 0xbb,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x65, 0x00, 0x00, 0x00,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10,
        0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
        0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20,
        0xff, 0xff, 0x7f, 0x20,
        0x07, 0x01, 0x65, 0x04, 0x01, 0x00, 0x00, 0x00,
        0x02, 'O', 'p',
        0x0d, '/', 'K', 'n', 'u', 't', 'h', ':', '1', '.', '5', '.', '2', '/'};
    REQUIRE(to_data_chunk(request) == payout_bytes);
    auto const payout = require_codec(request);
    REQUIRE(payout.request_id == request.request_id);
    REQUIRE(payout.mining_job_token == request.mining_job_token);
    REQUIRE(payout.available_payout_value == request.available_payout_value);
    REQUIRE(payout.height == 101);
    REQUIRE(payout.prev_hash == request.prev_hash);
    REQUIRE(payout.nbits == request.nbits);
    REQUIRE(payout.coinbase_script_head == request.coinbase_script_head);
    REQUIRE(payout.operator_name == "Op");
    REQUIRE(payout.node_subversion == "/Knuth:1.5.2/");
    // Empty names are a zero length each, not left out.
    auto unnamed = request;
    unnamed.operator_name.clear();
    unnamed.node_subversion.clear();
    auto const unnamed_bytes = to_data_chunk(unnamed);
    REQUIRE(unnamed_bytes.size() == payout_bytes.size() - 2 - 13);
    REQUIRE(data_chunk(unnamed_bytes.end() - 2, unnamed_bytes.end()) == data_chunk{0x00, 0x00});
    auto const empty_names = require_codec(unnamed);
    REQUIRE(empty_names.operator_name.empty());
    REQUIRE(empty_names.node_subversion.empty());

    // Five U32 fields, a U16 length and the output bytes, then a U8 length
    // and the coinbase prefix.
    request_payout_outputs_success success;
    success.request_id = 7;
    success.flags = exact_outputs_flag;
    success.coinbase_tx_version = 2;
    success.coinbase_tx_input_sequence = 0xfffffffeu;
    success.coinbase_tx_locktime = 100;
    success.coinbase_tx_outputs = {0x51};
    success.coinbase_prefix = {0x01, 0x65, 0x04, 0x01, 0x00, 0x00, 0x00, 0x02, 'P', '2'};
    REQUIRE(to_data_chunk(success) == data_chunk{
        0x07, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00,
        0xfe, 0xff, 0xff, 0xff,
        0x64, 0x00, 0x00, 0x00,
        0x01, 0x00,
        0x51,
        0x0a, 0x01, 0x65, 0x04, 0x01, 0x00, 0x00, 0x00, 0x02, 'P', '2'});
    auto const paid = require_codec(success);
    REQUIRE(paid.flags == exact_outputs_flag);
    REQUIRE(paid.coinbase_tx_version == 2);
    REQUIRE(paid.coinbase_tx_input_sequence == 0xfffffffeu);
    REQUIRE(paid.coinbase_tx_locktime == 100);
    REQUIRE(paid.coinbase_tx_outputs == success.coinbase_tx_outputs);
    REQUIRE(paid.coinbase_prefix == success.coinbase_prefix);
    // A success without the prefix, as one built before this field, is cut short.
    auto const without_prefix = to_data_chunk(success);
    REQUIRE_FALSE(from_data_chunk<request_payout_outputs_success>(
        byte_span(without_prefix).first(without_prefix.size() - 1 - success.coinbase_prefix.size())).has_value());

    auto const stale_error = require_codec(request_payout_outputs_error{7,
        std::string(error_stale_payout_outputs)});
    REQUIRE(stale_error.request_id == 7);
    REQUIRE(stale_error.error_code == error_stale_payout_outputs);
    REQUIRE(to_data_chunk(stale_error) == data_chunk{0x07, 0x00, 0x00, 0x00, 20,
        's', 't', 'a', 'l', 'e', '-', 'p', 'a', 'y', 'o', 'u', 't', '-',
        'o', 'u', 't', 'p', 'u', 't', 's'});
    REQUIRE(require_codec(payout_outputs_stale{}).serialized_size() == 0);
    REQUIRE(to_data_chunk(payout_outputs_stale{}).empty());

    auto maximum_request = request;
    maximum_request.mining_job_token.resize(b0_255_max);
    maximum_request.coinbase_script_head.resize(b0_255_max);
    maximum_request.operator_name.resize(b0_255_max, 'o');
    maximum_request.node_subversion.resize(b0_255_max, 'n');
    REQUIRE(from_data_chunk<request_payout_outputs>(to_data_chunk(maximum_request)).has_value());
    auto maximum_success = success;
    maximum_success.coinbase_tx_outputs.resize(b0_64k_max);
    maximum_success.coinbase_prefix.resize(b0_255_max);
    REQUIRE(from_data_chunk<request_payout_outputs_success>(to_data_chunk(maximum_success)).has_value());
    REQUIRE(from_data_chunk<request_payout_outputs_error>(to_data_chunk(
        request_payout_outputs_error{1, std::string(b0_255_max, 'e')})).has_value());

    auto invalid_request = request;
    SECTION("oversized token") { invalid_request.mining_job_token.resize(b0_255_max + 1); }
    SECTION("oversized script head") { invalid_request.coinbase_script_head.resize(b0_255_max + 1); }
    SECTION("oversized operator name") { invalid_request.operator_name.resize(b0_255_max + 1, 'o'); }
    SECTION("oversized node subversion") { invalid_request.node_subversion.resize(b0_255_max + 1, 'n'); }
    require_refused(invalid_request);
    require_refused(request_payout_outputs_success{1, 0, 0, 0, 0, data_chunk(b0_64k_max + 1), {}});
    require_refused(request_payout_outputs_success{1, 0, 0, 0, 0, {}, data_chunk(b0_255_max + 1)});
    require_refused(request_payout_outputs_error{1, std::string(b0_255_max + 1, 'e')});
}

TEST_CASE("sv2 jd BCH large template messages keep their field order", "[sv2 jd]") {
    REQUIRE(large_templates_extension == 0x4C54);
    REQUIRE(declare_mining_job_transactions::extension_id == large_templates_extension);
    REQUIRE(declare_mining_job_transactions::message_type == 0x01);
    REQUIRE(provide_missing_transactions_positions::extension_id == large_templates_extension);
    REQUIRE(provide_missing_transactions_positions::message_type == 0x02);
    REQUIRE_FALSE(declare_mining_job_transactions::channel_message);
    REQUIRE_FALSE(provide_missing_transactions_positions::channel_message);

    // U32 request id, then SEQ0_64K[U256] transaction ids.
    declare_mining_job_transactions const page{0x04030201u, {marked_hash(1), marked_hash(0x40)}};
    auto const page_bytes = to_data_chunk(page);
    REQUIRE(page_bytes.size() == 4 + 2 + 2 * hash_size);
    REQUIRE(data_chunk(page_bytes.begin(), page_bytes.begin() + 6)
        == data_chunk{0x01, 0x02, 0x03, 0x04, 0x02, 0x00});
    REQUIRE(require_codec(page).txid_list == page.txid_list);
    REQUIRE(require_codec(declare_mining_job_transactions{}).txid_list.empty());
    declare_mining_job_transactions over_page;
    over_page.txid_list.resize(b0_64k_max + 1);
    require_refused(over_page);

    // U32 request id, then SEQ0_64K[U32]: positions past U16 stay exact.
    provide_missing_transactions_positions const ask{7, {0x00010000u, 3}};
    REQUIRE(to_data_chunk(ask) == data_chunk{0x07, 0x00, 0x00, 0x00, 0x02, 0x00,
        0x00, 0x00, 0x01, 0x00, 0x03, 0x00, 0x00, 0x00});
    REQUIRE(require_codec(ask).unknown_tx_position_list == ask.unknown_tx_position_list);
    provide_missing_transactions_positions over_ask;
    over_ask.unknown_tx_position_list.resize(b0_64k_max + 1);
    require_refused(over_ask);
}

TEST_CASE("sv2 tdp BCH large template messages keep their field order and one frame", "[sv2 jd]") {
    REQUIRE(request_transaction_data_transactions::extension_id == large_templates_extension);
    REQUIRE(request_transaction_data_transactions::message_type == 0x03);
    REQUIRE(request_transaction_data_kept::extension_id == large_templates_extension);
    REQUIRE(request_transaction_data_kept::message_type == 0x04);
    REQUIRE_FALSE(request_transaction_data_transactions::channel_message);
    REQUIRE_FALSE(request_transaction_data_kept::channel_message);

    // U64 template id, then SEQ0_64K[B0_16M] transactions.
    request_transaction_data_transactions const page{0x0807060504030201u,
        {data_chunk{0xaa}, data_chunk{0xbb, 0xcc}}};
    REQUIRE(to_data_chunk(page) == data_chunk{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x02, 0x00, 0x01, 0x00, 0x00, 0xaa, 0x02, 0x00, 0x00, 0xbb, 0xcc});
    REQUIRE(require_codec(page).transaction_list == page.transaction_list);
    REQUIRE(require_codec(request_transaction_data_transactions{}).transaction_list.empty());
    request_transaction_data_transactions over_page;
    over_page.transaction_list.resize(b0_64k_max + 1);
    require_refused(over_page);
    // A page fills at most one frame: the id, the count and one B0_16M length
    // prefix are 13 bytes of overhead.
    request_transaction_data_transactions full_page{1, {data_chunk(jd_frame_max_payload - 13, 0xab)}};
    REQUIRE(full_page.serialized_size() == jd_frame_max_payload);
    auto const parsed_page = from_data_chunk<request_transaction_data_transactions>(to_data_chunk(full_page));
    REQUIRE(parsed_page.has_value());
    REQUIRE(parsed_page->transaction_list == full_page.transaction_list);
    full_page.transaction_list.front().push_back(0);
    require_refused(full_page);
    REQUIRE_FALSE(from_data_chunk<request_transaction_data_transactions>(
        data_chunk(jd_frame_max_payload + 1)).has_value());

    // U64 template id, U64 base template id, then the B0_16M bitmap as given.
    request_transaction_data_kept const kept{7, 6, data_chunk{0x05, 0x01}};
    REQUIRE(to_data_chunk(kept) == data_chunk{0x07, 0, 0, 0, 0, 0, 0, 0, 0x06, 0, 0, 0, 0, 0, 0, 0,
        0x02, 0x00, 0x00, 0x05, 0x01});
    REQUIRE(require_codec(kept).kept == kept.kept);
    // A base without transactions has an empty bitmap.
    REQUIRE(require_codec(request_transaction_data_kept{7, 6, {}}).kept.empty());
    request_transaction_data_kept full_kept{1, 2, data_chunk(jd_frame_max_payload - 19, 0xff)};
    REQUIRE(full_kept.serialized_size() == jd_frame_max_payload);
    auto const parsed_kept = from_data_chunk<request_transaction_data_kept>(to_data_chunk(full_kept));
    REQUIRE(parsed_kept.has_value());
    REQUIRE(parsed_kept->kept == full_kept.kept);
    full_kept.kept.push_back(0);
    require_refused(full_kept);
    REQUIRE_FALSE(from_data_chunk<request_transaction_data_kept>(
        data_chunk(jd_frame_max_payload + 1)).has_value());
}

TEST_CASE("sv2 tdp BCH solution pieces and template limits keep their field order", "[sv2 jd]") {
    REQUIRE(submit_solution_coinbase_tx::extension_id == large_templates_extension);
    REQUIRE(submit_solution_coinbase_tx::message_type == 0x08);
    REQUIRE_FALSE(submit_solution_coinbase_tx::channel_message);
    REQUIRE(template_limits::extension_id == large_templates_extension);
    REQUIRE(template_limits::message_type == 0x09);
    REQUIRE_FALSE(template_limits::channel_message);

    // U64 template id, then the B0_16M piece.
    submit_solution_coinbase_tx const piece{0x0807060504030201u, data_chunk{0xaa, 0xbb}};
    REQUIRE(to_data_chunk(piece) == data_chunk{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x02, 0x00, 0x00, 0xaa, 0xbb});
    REQUIRE(require_codec(piece).coinbase_tx_chunk == piece.coinbase_tx_chunk);
    // A piece is never empty: one byte is the least written or read.
    REQUIRE(require_codec(submit_solution_coinbase_tx{1, data_chunk{0x01}}).coinbase_tx_chunk.size() == 1);
    require_refused(submit_solution_coinbase_tx{1, {}});
    REQUIRE_FALSE(from_data_chunk<submit_solution_coinbase_tx>(
        data_chunk{0x01, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x00, 0x00}).has_value());
    // A piece fills at most one frame: the id and the length are 11 bytes.
    submit_solution_coinbase_tx full{1, data_chunk(jd_frame_max_payload - 11, 0xab)};
    REQUIRE(full.serialized_size() == jd_frame_max_payload);
    auto const parsed_full = from_data_chunk<submit_solution_coinbase_tx>(to_data_chunk(full));
    REQUIRE(parsed_full.has_value());
    REQUIRE(parsed_full->coinbase_tx_chunk.size() == jd_frame_max_payload - 11);
    full.coinbase_tx_chunk.push_back(0);
    require_refused(full);

    // The U64 template id and three U64 bounds, then the U32 minimum: 36 bytes.
    template_limits const limits{0x0807060504030201u, 32000000, 1000000, 1000000, 65};
    REQUIRE(template_limits::serialized_size() == 36);
    REQUIRE(to_data_chunk(limits) == data_chunk{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x00, 0x48, 0xe8, 0x01, 0, 0, 0, 0,
        0x40, 0x42, 0x0f, 0x00, 0, 0, 0, 0,
        0x40, 0x42, 0x0f, 0x00, 0, 0, 0, 0,
        0x41, 0x00, 0x00, 0x00});
    auto const parsed = require_codec(limits);
    REQUIRE(parsed.template_id == limits.template_id);
    REQUIRE(parsed.block_size_limit == 32000000);
    REQUIRE(parsed.max_tx_size == 1000000);
    REQUIRE(parsed.max_coinbase_size == 1000000);
    REQUIRE(parsed.min_tx_size == 65);
}

TEST_CASE("sv2 jd coinbase chunks are non-empty B0_16M pieces", "[sv2 jd]") {
    declare_mining_job_coinbase_suffix suffix;
    suffix.request_id = 0x11;
    suffix.chunk = {0xaa, 0xbb};
    REQUIRE(suffix.message_type == 0x05);
    REQUIRE(require_codec(suffix).chunk == suffix.chunk);
    suffix.chunk.clear();
    require_refused(suffix);

    allocate_mining_job_token_coinbase_outputs outputs;
    outputs.request_id = 0x22;
    outputs.chunk = {1, 2, 3};
    REQUIRE(outputs.message_type == 0x0a);
    REQUIRE(require_codec(outputs).chunk == outputs.chunk);
    outputs.chunk.clear();
    require_refused(outputs);

    payout_outputs_chunk payout;
    payout.request_id = 0x33;
    payout.chunk.assign(65536, 0x7e);
    REQUIRE(payout.message_type == 0x07);
    REQUIRE(payout.extension_id == requested_payout_outputs_extension);
    REQUIRE(require_codec(payout).chunk.size() == 65536);
    payout.chunk.clear();
    require_refused(payout);

    set_custom_mining_job_coinbase_outputs custom;
    custom.channel_id = 7;
    custom.request_id = 9;
    custom.chunk = {0x01};
    REQUIRE(custom.message_type == 0x06);
    REQUIRE(custom.extension_id == large_templates_extension);
    REQUIRE(require_codec(custom).chunk == custom.chunk);
    custom.chunk.clear();
    require_refused(custom);
}

TEST_CASE("sv2 jd payout verification messages keep the payout layouts", "[sv2 jd]") {
    REQUIRE(verify_payout_outputs::message_type == 0x04);
    REQUIRE(verify_payout_outputs_success::message_type == 0x05);
    REQUIRE(verify_payout_outputs_error::message_type == 0x06);
    REQUIRE(verify_payout_outputs::extension_id == requested_payout_outputs_extension);
    REQUIRE(verify_payout_outputs_success::extension_id == requested_payout_outputs_extension);
    REQUIRE(verify_payout_outputs_error::extension_id == requested_payout_outputs_extension);
    REQUIRE_FALSE(verify_payout_outputs::channel_message);
    REQUIRE_FALSE(verify_payout_outputs_success::channel_message);
    REQUIRE_FALSE(verify_payout_outputs_error::channel_message);
    REQUIRE(error_verify_rate_limited == "verify-rate-limited");
    REQUIRE(error_unknown_anchor == "unknown-anchor");

    // The layout of RequestPayoutOutputs with user_identifier right after the token.
    request_payout_outputs request;
    request.request_id = 0x04030201u;
    request.mining_job_token = {0xaa, 0xbb};
    request.available_payout_value = 0x0807060504030201ull;
    request.height = 101;
    request.prev_hash = marked_hash(1);
    request.nbits = 0x207fffffu;
    request.coinbase_script_head = {0x01, 0x65};
    request.operator_name = "Op";
    request.node_subversion = "/Knuth:1.5.2/";
    verify_payout_outputs verify;
    verify.request_id = request.request_id;
    verify.mining_job_token = request.mining_job_token;
    verify.user_identifier = "acct.w1";
    verify.available_payout_value = request.available_payout_value;
    verify.height = request.height;
    verify.prev_hash = request.prev_hash;
    verify.nbits = request.nbits;
    verify.coinbase_script_head = request.coinbase_script_head;
    verify.operator_name = request.operator_name;
    verify.node_subversion = request.node_subversion;
    auto const request_bytes = to_data_chunk(request);
    auto const verify_bytes = to_data_chunk(verify);
    // The request id and the token, then the identifier, then the rest as is.
    auto const head = std::ptrdiff_t(4 + 1 + 2);
    data_chunk const identifier{0x07, 'a', 'c', 'c', 't', '.', 'w', '1'};
    auto const after = head + std::ptrdiff_t(identifier.size());
    REQUIRE(verify_bytes.size() == request_bytes.size() + identifier.size());
    REQUIRE(std::equal(request_bytes.begin(), request_bytes.begin() + head, verify_bytes.begin()));
    REQUIRE(std::equal(identifier.begin(), identifier.end(), verify_bytes.begin() + head));
    REQUIRE(std::equal(request_bytes.begin() + head, request_bytes.end(), verify_bytes.begin() + after));
    auto const parsed = require_codec(verify);
    REQUIRE(parsed.user_identifier == "acct.w1");
    REQUIRE(parsed.mining_job_token == verify.mining_job_token);
    REQUIRE(parsed.available_payout_value == verify.available_payout_value);
    REQUIRE(parsed.height == 101);
    REQUIRE(parsed.prev_hash == verify.prev_hash);
    REQUIRE(parsed.nbits == verify.nbits);
    REQUIRE(parsed.coinbase_script_head == verify.coinbase_script_head);
    REQUIRE(parsed.operator_name == "Op");
    REQUIRE(parsed.node_subversion == "/Knuth:1.5.2/");
    // A RequestPayoutOutputs is not a VerifyPayoutOutputs: the identifier is missing.
    REQUIRE_FALSE(from_data_chunk<verify_payout_outputs>(request_bytes).has_value());

    // The identifier is a STR0_255: 255 bytes fit, 256 do not.
    auto maximum = verify;
    maximum.user_identifier.assign(b0_255_max, 'u');
    REQUIRE(require_codec(maximum).user_identifier.size() == b0_255_max);
    auto oversized = verify;
    oversized.user_identifier.assign(b0_255_max + 1, 'u');
    require_refused(oversized);
    auto control = verify;
    control.user_identifier = "acct\x1f";
    require_refused(control);

    // 0x05 and 0x06 are the bytes of 0x01 and 0x02.
    request_payout_outputs_success pool;
    pool.request_id = 7;
    pool.flags = exact_outputs_flag;
    pool.coinbase_tx_version = 2;
    pool.coinbase_tx_input_sequence = 0xfffffffeu;
    pool.coinbase_tx_locktime = 100;
    pool.coinbase_tx_outputs = {0x01, 0x51};
    pool.coinbase_prefix = {0x01, 0x65, 0x02, 'P', '2'};
    verify_payout_outputs_success const agreed{7, exact_outputs_flag, 2, 0xfffffffeu, 100,
        {0x01, 0x51}, {0x01, 0x65, 0x02, 'P', '2'}};
    REQUIRE(to_data_chunk(agreed) == to_data_chunk(pool));
    REQUIRE(require_codec(agreed).same_outputs(pool));
    auto const refused = require_codec(verify_payout_outputs_error{7, std::string(error_unknown_anchor)});
    REQUIRE(to_data_chunk(refused) == to_data_chunk(request_payout_outputs_error{7,
        std::string(error_unknown_anchor)}));
    REQUIRE(refused.error_code == error_unknown_anchor);
    require_refused(verify_payout_outputs_success{1, 0, 0, 0, 0, data_chunk(b0_64k_max + 1), {}});
    require_refused(verify_payout_outputs_error{1, std::string(b0_255_max + 1, 'e')});

    // The request id is not compared; every other field is, to the last byte.
    auto other_id = agreed;
    other_id.request_id = 8;
    REQUIRE(other_id.same_outputs(pool));
    std::vector<verify_payout_outputs_success> differing(6, agreed);
    differing[0].flags = 0;
    differing[1].coinbase_tx_version = 1;
    differing[2].coinbase_tx_input_sequence = 0xffffffffu;
    differing[3].coinbase_tx_locktime = 101;
    differing[4].coinbase_tx_outputs.back() = 0x52;
    differing[5].coinbase_prefix.push_back('!');
    for (size_t i = 0; i < differing.size(); ++i) {
        CAPTURE(i);
        REQUIRE_FALSE(differing[i].same_outputs(pool));
    }
}
