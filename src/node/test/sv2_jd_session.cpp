// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <kth/domain/version.hpp>
#include <kth/node/sv2/connection.hpp>
#include <kth/node/sv2/jd_messages.hpp>
#include <kth/node/sv2/jd_session.hpp>

using namespace kth;
using namespace kth::node::sv2;

namespace {

std::string knuth_vendor() {
    return std::string(kth::client_name) + " " + std::string(kth::version);
}

template <typename Message>
constexpr uint16_t extension() {
    return framed_extension_type<Message>();
}

jd_session::result process(jd_session& session, uint16_t extension_type,
    uint8_t type, data_chunk const& payload) {
    return session.process({extension_type, type, static_cast<uint32_t>(payload.size())}, payload);
}

template <typename Message>
jd_session::result process(jd_session& session, Message const& message) {
    return process(session, extension<Message>(), Message::message_type, to_data_chunk(message));
}

template <typename Message>
Message single(data_chunk const& bytes) {
    byte_reader reader(bytes);
    auto const header = message_header::from_data(reader);
    REQUIRE(header.has_value());
    REQUIRE(header->extension_type == extension<Message>());
    REQUIRE(header->msg_type == Message::message_type);
    REQUIRE(header->msg_length == reader.remaining_size());
    auto const message = Message::from_data(reader);
    REQUIRE(message.has_value());
    REQUIRE(reader.is_exhausted());
    return *message;
}

hash_digest target() {
    hash_digest out{};
    out.fill(0xff);
    return out;
}

open_extended_mining_channel_success opened() {
    return {1, 7, target(), jd_session::min_extranonce_size, {1, 2}, 9};
}

jd_session waiting(jd_peer peer = jd_peer::mining, bool full_template = true) {
    jd_session session(peer, "pool.example", 8442, "worker", full_template);
    REQUIRE_FALSE(session.start().empty());
    return session;
}

jd_session opening() {
    auto session = waiting();
    auto const asked = process(session, setup_connection_success{2, 0});
    REQUIRE(session.awaiting_extensions());
    auto const extensions = single<request_extensions>(asked.response);
    REQUIRE(extensions.requested_extensions == std::vector<uint16_t>{large_templates_extension});
    auto const response = process(session, request_extensions_success{1, {large_templates_extension}});
    REQUIRE_FALSE(response.close);
    REQUIRE_FALSE(response.ready);
    REQUIRE_FALSE(response.response.empty());
    return session;
}

jd_session ready() {
    auto session = opening();
    auto const response = process(session, opened());
    REQUIRE_FALSE(response.close);
    REQUIRE(response.ready);
    REQUIRE(session.ready());
    REQUIRE(session.channel().has_value());
    return session;
}

void require_closed(jd_session& session, jd_session::result const& result) {
    REQUIRE(result.close);
    REQUIRE_FALSE(result.ready);
    REQUIRE(result.response.empty());
    REQUIRE_FALSE(result.error.empty());
    REQUIRE_FALSE(session.ready());
    REQUIRE_FALSE(session.channel().has_value());
    auto const again = process(session, setup_connection_success{2, 0});
    REQUIRE(again.close);
    REQUIRE(again.error == result.error);
}

void require_silent(jd_session::result const& result, bool is_ready = true) {
    REQUIRE_FALSE(result.close);
    REQUIRE(result.ready == is_ready);
    REQUIRE(result.response.empty());
    REQUIRE(result.error.empty());
}

// SetupConnection.Success on the declaration peer asks for Requested Payout
// Outputs before any Job Declaration message. `grant` lists that extension.
void finish_extensions(jd_session& session, bool grant, bool full_template = true) {
    auto const asked = process(session, setup_connection_success{2, 0});
    REQUIRE_FALSE(asked.close);
    REQUIRE_FALSE(asked.ready);
    REQUIRE(session.awaiting_extensions());
    REQUIRE_FALSE(session.payout_outputs());
    auto const request = single<request_extensions>(asked.response);
    REQUIRE(request.request_id == 1);
    // Both modes ask for payout outputs and 0x4C54. Coinbase-only uses the
    // second id for coinbase chunks, not for transaction pages.
    REQUIRE(request.requested_extensions == std::vector<uint16_t>{
        requested_payout_outputs_extension, large_templates_extension});
    // A full-template JDS that serves Bitcoin Cash grants 0x4C54; without it
    // the connection closes (see the test of that rule below).
    std::vector<uint16_t> granted;
    if (grant) granted.push_back(requested_payout_outputs_extension);
    if (full_template) granted.push_back(large_templates_extension);
    if (granted.empty()) {
        require_silent(process(session, request_extensions_error{1, {}, {}}));
    } else {
        require_silent(process(session, request_extensions_success{1, granted}));
    }
    REQUIRE(session.ready());
    REQUIRE(session.payout_outputs() == grant);
    REQUIRE(session.large_templates() == full_template);
    REQUIRE_FALSE(session.channel());
}

jd_session awaiting_extensions_in(bool full_template) {
    auto session = waiting(jd_peer::declaration, full_template);
    auto const asked = process(session, setup_connection_success{2, 0});
    REQUIRE_FALSE(asked.close);
    REQUIRE_FALSE(asked.ready);
    REQUIRE(session.awaiting_extensions());
    auto const request = single<request_extensions>(asked.response);
    REQUIRE(request.request_id == 1);
    // Both modes ask for 0x4C54: full-template pages its transaction list,
    // and either mode can receive a coinbase above one B0_64K field.
    REQUIRE(request.requested_extensions == std::vector<uint16_t>{
        requested_payout_outputs_extension, large_templates_extension});
    return session;
}

// No parameter, so refuse_incomplete can take it as a factory.
jd_session awaiting_extensions() {
    return awaiting_extensions_in(true);
}

// Coinbase-only, where 0x4C54 is optional.
jd_session awaiting_coinbase_only_extensions() {
    return awaiting_extensions_in(false);
}

template <typename Message, typename Factory>
void refuse_incomplete(Message const& message, Factory factory) {
    auto const bytes = to_data_chunk(message);
    for (size_t size = 0; size < bytes.size(); ++size) {
        CAPTURE(Message::message_type, size);
        auto session = factory();
        data_chunk const short_bytes(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size));
        require_closed(session, process(session, extension<Message>(), Message::message_type, short_bytes));
    }
    auto session = factory();
    auto trailing = bytes;
    trailing.push_back(0);
    require_closed(session, process(session, extension<Message>(), Message::message_type, trailing));
}

} // namespace

TEST_CASE("sv2 jd setup selects the requested mode and opens one extended upstream channel", "[sv2 jd]") {
    for (bool const full_template : {false, true}) {
        CAPTURE(full_template);
        jd_session session(jd_peer::declaration, "jds.example", 8443, "worker", full_template);
        auto const setup = single<setup_connection>(session.start());
        REQUIRE(setup.protocol == setup_connection::protocol_job_declaration);
        REQUIRE(setup.min_version == 2);
        REQUIRE(setup.max_version == 2);
        REQUIRE(setup.flags == (full_template ? 1u : 0u));
        REQUIRE(setup.endpoint_host == "jds.example");
        REQUIRE(setup.endpoint_port == 8443);
        REQUIRE(setup.vendor == knuth_vendor());
        finish_extensions(session, false, full_template);
    }
    for (uint32_t const flags : {0u, mining_flag_requires_extended_channels}) {
        CAPTURE(flags);
        jd_session session(jd_peer::mining, "pool.example", 8442, "worker", false);
        auto const setup = single<setup_connection>(session.start());
        REQUIRE(setup.protocol == setup_connection::protocol_mining);
        REQUIRE(setup.min_version == 2);
        REQUIRE(setup.max_version == 2);
        REQUIRE(setup.flags == (mining_flag_requires_work_selection | mining_flag_requires_version_rolling));
        REQUIRE(setup.endpoint_host == "pool.example");
        REQUIRE(setup.endpoint_port == 8442);
        auto const result = process(session, setup_connection_success{2, flags});
        REQUIRE_FALSE(result.close);
        REQUIRE_FALSE(result.ready);
        REQUIRE_FALSE(session.ready());
        REQUIRE(session.awaiting_extensions());
        REQUIRE_FALSE(session.payout_outputs());
        auto const extensions = single<request_extensions>(result.response);
        REQUIRE(extensions.requested_extensions == std::vector<uint16_t>{large_templates_extension});
        auto const channel = process(session, request_extensions_success{1, {large_templates_extension}});
        REQUIRE_FALSE(channel.close);
        REQUIRE_FALSE(session.ready());
        auto const request = single<open_extended_mining_channel>(channel.response);
        REQUIRE(request.request_id == 1);
        REQUIRE(request.user_identity == "worker");
        REQUIRE(request.nominal_hash_rate == 0.f);
        REQUIRE(request.max_target == target());
        REQUIRE(request.min_extranonce_size == jd_session::min_extranonce_size);
        require_silent(process(session, opened()));
        REQUIRE(session.channel()->channel_id == 7);
        REQUIRE(session.channel()->group_channel_id == 9);
        REQUIRE(session.channel()->target == target());
        REQUIRE(session.channel()->extranonce_size == jd_session::min_extranonce_size);
        REQUIRE(session.channel()->extranonce_prefix == data_chunk{1, 2});
    }
}

TEST_CASE("sv2 jd setup names the Knuth version and the software package", "[sv2 jd]") {
    // sv2-spec 3.6.1: vendor MUST carry the developer and its version, and
    // hardware_version SHOULD name the package in use.
    REQUIRE_FALSE(kth::version.empty());
    for (auto const peer : {jd_peer::mining, jd_peer::declaration}) {
        CAPTURE(peer == jd_peer::mining);
        jd_session session(peer, "pool.example", 8442, "worker", true);
        auto const setup = single<setup_connection>(session.start());
        REQUIRE(setup.vendor == knuth_vendor());
        REQUIRE(setup.vendor.find(kth::version) != std::string::npos);
        REQUIRE_FALSE(setup.hardware_version.empty());
        REQUIRE(setup.hardware_version.starts_with(kth::client_name));
        REQUIRE(setup.device_id.empty());
    }
}

TEST_CASE("sv2 jd session startup is bounded and single use", "[sv2 jd]") {
    struct settings {
        std::string host;
        uint16_t port;
        std::string identity;
    };
    for (auto const& value : std::vector<settings>{{"", 1, "x"}, {std::string(256, 'x'), 1, "x"},
            {"x", 0, "x"}, {"x", 1, ""}, {"x", 1, std::string(256, 'x')}}) {
        jd_session session(jd_peer::mining, value.host, value.port, value.identity, false);
        REQUIRE(session.start().empty());
        require_closed(session, process(session, setup_connection_success{2, 0}));
    }
    jd_session unstarted(jd_peer::mining, "x", 1, "x", false);
    require_closed(unstarted, process(unstarted, setup_connection_success{2, 0}));
    auto session = waiting();
    REQUIRE(session.start().empty());
    require_closed(session, process(session, setup_connection_success{2, 0}));
    jd_session largest(jd_peer::declaration, std::string(255, 'x'), 65535, std::string(255, 'y'), false);
    REQUIRE_FALSE(largest.start().empty());
}

TEST_CASE("sv2 jd setup refuses wrong versions flags directions and malformed replies", "[sv2 jd]") {
    for (auto const peer : {jd_peer::mining, jd_peer::declaration}) {
        for (uint16_t const version : {uint16_t{0}, uint16_t{1}, uint16_t{3}}) {
            auto session = waiting(peer);
            require_closed(session, process(session, setup_connection_success{version, 0}));
        }
        for (uint32_t const flags : {mining_flag_requires_fixed_version, uint32_t{4}, uint32_t{0xffffffff}}) {
            auto session = waiting(peer);
            require_closed(session, process(session, setup_connection_success{2, flags}));
        }
        auto rejected = waiting(peer);
        require_closed(rejected, process(rejected, setup_connection_error{2, "unsupported-feature-flags"}));
        auto wrong_direction = waiting(peer);
        require_closed(wrong_direction, process(wrong_direction, setup_connection{}));
        auto channel_flag = waiting(peer);
        require_closed(channel_flag, process(channel_flag, message_header::channel_msg_flag,
            setup_connection_success::message_type, to_data_chunk(setup_connection_success{2, 0})));
        refuse_incomplete(setup_connection_success{2, 0}, [peer] { return waiting(peer); });
        refuse_incomplete(setup_connection_error{0, "refused"}, [peer] { return waiting(peer); });
    }
    auto jd = waiting(jd_peer::declaration);
    require_closed(jd, process(jd, setup_connection_success{2, mining_flag_requires_extended_channels}));
}

TEST_CASE("sv2 jd extended channel replies must match and leave bounded extranonce space", "[sv2 jd]") {
    for (unsigned variant = 0; variant < 6; ++variant) {
        CAPTURE(variant);
        auto success = opened();
        if (variant == 0) success.request_id = 2;
        if (variant == 1) success.target.fill(0);
        if (variant == 2) success.extranonce_size = jd_session::min_extranonce_size - 1;
        if (variant == 3) success.extranonce_size = 33;
        if (variant == 4) success.extranonce_prefix.resize(33 - success.extranonce_size);
        if (variant == 5) success.group_channel_id = success.channel_id;
        auto session = opening();
        require_closed(session, process(session, success));
    }
    for (uint32_t const id : {1u, 2u}) {
        auto session = opening();
        require_closed(session, process(session, open_mining_channel_error{id, "refused"}));
    }
    auto wrong_type = opening();
    require_closed(wrong_type, process(wrong_type, setup_connection_success{2, 0}));
    auto wrong_flag = opening();
    require_closed(wrong_flag, process(wrong_flag, message_header::channel_msg_flag,
        open_extended_mining_channel_success::message_type, to_data_chunk(opened())));
    refuse_incomplete(opened(), opening);
    refuse_incomplete(open_mining_channel_error{1, "refused"}, opening);
    auto maximum = opened();
    maximum.extranonce_size = 32;
    maximum.extranonce_prefix.clear();
    auto session = opening();
    require_silent(process(session, maximum));
}

TEST_CASE("sv2 jd upstream request fits eight bytes and accepts larger grants", "[sv2 jd]") {
    auto session = waiting();
    auto const asked = process(session, setup_connection_success{2, 0});
    auto const channel = process(session, request_extensions_success{1, {large_templates_extension}});
    (void)asked;
    auto const request = single<open_extended_mining_channel>(channel.response);
    REQUIRE(request.min_extranonce_size == 8);
    for (uint16_t size = 8; size <= 32; ++size) {
        CAPTURE(size);
        auto opened_session = opening();
        auto success = opened();
        success.extranonce_size = size;
        success.extranonce_prefix = {0xa1, 0xb2, 0xc3, 0xd4};
        success.extranonce_prefix.resize(std::min<size_t>(4, 32 - size));
        require_silent(process(opened_session, success));
        REQUIRE(opened_session.channel()->extranonce_size == size);
        REQUIRE(opened_session.channel()->extranonce_prefix == success.extranonce_prefix);
    }
    auto too_small = opening();
    auto success = opened();
    success.extranonce_size = request.min_extranonce_size - 1;
    auto const refused = process(too_small, success);
    require_closed(too_small, refused);
    REQUIRE(refused.error == "invalid upstream extended channel");
}

TEST_CASE("sv2 jd sets the next JDS connection up in full-template after a coinbase-only refusal", "[sv2 jd]") {
    // CHIP-2026-12 Refusal and Fallback: SetupConnection.Error with
    // unsupported-feature-flags and DECLARE_TX_DATA (bit 0) means this JDS
    // accepts only full-template declarations.
    auto coinbase_only = waiting(jd_peer::declaration, false);
    REQUIRE_FALSE(coinbase_only.full_template_required());
    REQUIRE_FALSE(coinbase_only.restart_full_template());
    auto const refused = process(coinbase_only, setup_connection_error{1, "unsupported-feature-flags"});
    require_closed(coinbase_only, refused);
    REQUIRE(refused.error == "upstream refused setup (unsupported-feature-flags); "
        "this JDS requires full-template declarations");
    REQUIRE(coinbase_only.full_template_required());

    // A new connection, never this one: start() again sets DECLARE_TX_DATA
    // and asks for both extensions again.
    REQUIRE(coinbase_only.restart_full_template());
    REQUIRE_FALSE(coinbase_only.full_template_required());
    REQUIRE_FALSE(coinbase_only.restart_full_template());
    auto const setup = single<setup_connection>(coinbase_only.start());
    REQUIRE(setup.protocol == setup_connection::protocol_job_declaration);
    REQUIRE(setup.flags == 1u);
    finish_extensions(coinbase_only, true);

    // Only that refusal, on the JDS, of a node that did not offer the flag.
    struct refusal {
        jd_peer peer;
        bool full;
        setup_connection_error error;
    };
    for (auto const& [peer, full, error] : {
            refusal{jd_peer::declaration, true, {1, "unsupported-feature-flags"}},
            refusal{jd_peer::mining, false, {1, "unsupported-feature-flags"}},
            refusal{jd_peer::declaration, false, {0, "unsupported-feature-flags"}},
            refusal{jd_peer::declaration, false, {2, "unsupported-feature-flags"}},
            refusal{jd_peer::declaration, false, {1, "protocol-version-mismatch"}}}) {
        CAPTURE(full, error.flags, error.error_code);
        auto session = waiting(peer, full);
        auto const plain = process(session, error);
        require_closed(session, plain);
        REQUIRE(plain.error == "upstream refused setup (" + error.error_code + ")");
        REQUIRE_FALSE(session.full_template_required());
        REQUIRE_FALSE(session.restart_full_template());
    }
    // Other flags beside DECLARE_TX_DATA still name it.
    auto flags = waiting(jd_peer::declaration, false);
    (void)process(flags, setup_connection_error{3, "unsupported-feature-flags"});
    REQUIRE(flags.full_template_required());
}

TEST_CASE("sv2 jd refusal diagnostics retain bounded printable upstream error codes", "[sv2 jd]") {
    auto const cases = std::vector<std::pair<std::string, std::string>>{
        {"min-extranonce-size-too-large", "min-extranonce-size-too-large"},
        {"unsupported-feature-flags", "unsupported-feature-flags"},
        {" ~", " ~"}, {"", ""},
        {std::string(64, 'x'), std::string(64, 'x')},
        {std::string(65, 'x'), std::string(64, 'x')},
        {std::string(255, 'x'), std::string(64, 'x')}};
    for (auto const& [code, printable] : cases) {
        CAPTURE(code.size());
        for (auto const peer : {jd_peer::mining, jd_peer::declaration}) {
            auto setup = waiting(peer);
            auto const refused = process(setup, setup_connection_error{0, code});
            require_closed(setup, refused);
            REQUIRE(refused.error == "upstream refused setup (" + printable + ")");
        }
        auto channel = opening();
        auto const refused = process(channel, open_mining_channel_error{1, code});
        require_closed(channel, refused);
        REQUIRE(refused.error == "upstream refused extended channel (" + printable + ")");
    }
    // A code that is not printable ASCII is not a STR0_255: the frame is
    // malformed. The code is the last field, so its last byte is patched.
    for (uint8_t const byte : {uint8_t{0x00}, uint8_t{0x1f}, uint8_t{0x7f}, uint8_t{0x80}}) {
        CAPTURE(int(byte));
        for (auto const peer : {jd_peer::mining, jd_peer::declaration}) {
            auto setup = waiting(peer);
            auto bytes = to_data_chunk(setup_connection_error{0, "x"});
            bytes.back() = byte;
            auto const refused = process(setup, extension<setup_connection_error>(),
                setup_connection_error::message_type, bytes);
            require_closed(setup, refused);
            REQUIRE(refused.error == "malformed upstream setup error");
        }
        auto channel = opening();
        auto bytes = to_data_chunk(open_mining_channel_error{1, "x"});
        bytes.back() = byte;
        auto const refused = process(channel, extension<open_mining_channel_error>(),
            open_mining_channel_error::message_type, bytes);
        require_closed(channel, refused);
        REQUIRE(refused.error == "invalid upstream channel error");
    }
}

TEST_CASE("sv2 jd upstream jobs do not replace selected work and channel updates remain bounded", "[sv2 jd]") {
    auto session = ready();
    auto updated = target();
    updated.back() = 0x7f;
    for (uint32_t const id : {7u, 9u}) {
        require_silent(process(session, set_target{id, updated}));
        REQUIRE(session.channel()->target == updated);
        require_silent(process(session, new_extended_mining_job{id, 11, std::nullopt, 0x20000000,
            true, {}, {1}, {2}}));
        require_silent(process(session, mining_set_new_prev_hash{id, 11, target(), 1, 0x207fffff}));
        REQUIRE(session.channel()->extranonce_prefix == data_chunk{1, 2});
    }
    require_silent(process(session, set_extranonce_prefix{9, data_chunk(32, 3)}));
    REQUIRE(session.channel()->extranonce_prefix == data_chunk{1, 2});
    auto const prefix_size = 32 - jd_session::min_extranonce_size;
    require_silent(process(session, set_extranonce_prefix{7, data_chunk(prefix_size, 3)}));
    REQUIRE(session.channel()->extranonce_prefix == data_chunk(prefix_size, 3));
    require_closed(session, process(session, set_extranonce_prefix{7, data_chunk(prefix_size + 1, 3)}));
}

TEST_CASE("sv2 jd ready upstream refuses malformed misplaced and unsolicited base messages", "[sv2 jd]") {
    auto const job = new_extended_mining_job{7, 11, std::nullopt, 0x20000000, true, {}, {1}, {2}};
    auto const previous = mining_set_new_prev_hash{7, 11, target(), 1, 0x207fffff};
    refuse_incomplete(set_target{7, target()}, ready);
    refuse_incomplete(set_extranonce_prefix{7, {1}}, ready);
    refuse_incomplete(job, ready);
    refuse_incomplete(previous, ready);
    refuse_incomplete(close_channel{7, "closed"}, ready);
    auto const bad_channel = uint32_t{8};
    auto const messages = std::vector<std::pair<uint8_t, data_chunk>>{
        {set_target::message_type, to_data_chunk(set_target{bad_channel, target()})},
        {set_extranonce_prefix::message_type, to_data_chunk(set_extranonce_prefix{bad_channel, {1}})},
        {new_extended_mining_job::message_type, to_data_chunk(new_extended_mining_job{bad_channel,
            11, std::nullopt, 0x20000000, true, {}, {1}, {2}})},
        {mining_set_new_prev_hash::message_type, to_data_chunk(mining_set_new_prev_hash{bad_channel,
            11, target(), 1, 0x207fffff})},
        {close_channel::message_type, to_data_chunk(close_channel{bad_channel, "closed"})}};
    for (auto const& [type, payload] : messages) {
        auto session = ready();
        require_closed(session, process(session, message_header::channel_msg_flag, type, payload));
    }
    auto zero_target = ready();
    require_closed(zero_target, process(zero_target, set_target{7, {}}));
    auto missing_flag = ready();
    require_closed(missing_flag, process(missing_flag, 0, set_target::message_type, to_data_chunk(set_target{7, target()})));
    auto unsolicited = ready();
    require_closed(unsolicited, process(unsolicited, submit_shares_success{7, 0, 1, 1}));
    auto duplicate_open = ready();
    require_closed(duplicate_open, process(duplicate_open, opened()));
    auto jd = waiting(jd_peer::declaration);
    finish_extensions(jd, false);
    require_closed(jd, process(jd, 0, 0x51, {}));
}

TEST_CASE("sv2 jd channel closes request solo fallback for the channel or its group", "[sv2 jd]") {
    for (uint32_t const id : {7u, 9u}) {
        auto session = ready();
        auto const result = process(session, close_channel{id, "maintenance"});
        require_closed(session, result);
        REQUIRE(result.error == "upstream closed extended channel");
    }
}

TEST_CASE("sv2 jd a refused channel update keeps the channel and other update errors close it", "[sv2 jd]") {
    // sv2-spec 5.3.8: the pool keeps the channel as it was, so it stays open
    // and still follows the pool's later messages.
    auto session = ready();
    require_silent(process(session, update_channel_error{7, "max-target-out-of-range"}));
    REQUIRE(session.channel()->channel_id == 7);
    auto updated = target();
    updated.back() = 0x7f;
    require_silent(process(session, set_target{7, updated}));
    REQUIRE(session.channel()->target == updated);

    // Only channel 7 is ever updated: its group 9 and other ids are not replies.
    for (uint32_t const id : {8u, 9u}) {
        CAPTURE(id);
        auto other = ready();
        auto const result = process(other, update_channel_error{id, "invalid-channel-id"});
        require_closed(other, result);
        REQUIRE(result.error == "invalid upstream channel update error");
    }
    refuse_incomplete(update_channel_error{7, "max-target-out-of-range"}, ready);
    auto missing_flag = ready();
    require_closed(missing_flag, process(missing_flag, 0, update_channel_error::message_type,
        to_data_chunk(update_channel_error{7, "max-target-out-of-range"})));
}

TEST_CASE("sv2 jd extensions are discarded only within the frame length bound", "[sv2 jd]") {
    auto setup = waiting();
    require_silent(process(setup, 0x4000, 0xff, {1, 2, 3}), false);
    auto channel = opening();
    require_silent(process(channel, 0xc000, 0x14, {1}), false);
    auto active = ready();
    require_silent(process(active, 0xc000, 0x21, {1}));
    auto jd = waiting(jd_peer::declaration, false);
    auto const asked = process(jd, setup_connection_success{2, 0});
    REQUIRE_FALSE(asked.close);
    REQUIRE_FALSE(asked.ready);
    REQUIRE(single<request_extensions>(asked.response).request_id == 1);
    require_silent(process(jd, 0x4000, 0x51, {}), false);
    REQUIRE(jd.awaiting_extensions());
    require_silent(process(jd, request_extensions_error{1, {}, {}}));
    require_silent(process(jd, 0x4000, 0x51, {}));
    auto wrong_length = waiting();
    require_closed(wrong_length, wrong_length.process({0x4000, 0xff, 2}, data_chunk{1}));
    auto oversized = waiting();
    data_chunk const large(jd_session::max_payload_size + 1, 0);
    require_closed(oversized, process(oversized, 0x4000, 0xff, large));
    auto undefined = ready();
    require_closed(undefined, process(undefined, message_header::channel_msg_flag, 0xff, {}));
}

TEST_CASE("sv2 jd closes on a frame of a BCH extension the upstream did not grant", "[sv2 jd]") {
    // CHIP-2026-12 handshake rule 5, with or without the channel bit, before
    // the grant and after it. Ids outside the rule stay discarded.
    for (uint16_t const id : {large_templates_extension, requested_payout_outputs_extension,
            merge_mining_disclosure_extension}) {
        for (uint16_t const bit : {uint16_t{0}, message_header::channel_msg_flag}) {
            CAPTURE(id, bit);
            auto const wire = static_cast<uint16_t>(id | bit);
            auto setup = waiting();
            REQUIRE(setup.ungranted(id));
            require_closed(setup, process(setup, wire, 0x00, {1}));
            auto asking = waiting(jd_peer::declaration);
            (void)process(asking, setup_connection_success{2, 0});
            REQUIRE(asking.awaiting_extensions());
            require_closed(asking, process(asking, wire, 0x00, {1}));
            auto refused = waiting(jd_peer::declaration, false);
            finish_extensions(refused, false, false);
            require_closed(refused, process(refused, wire, 0x00, {1}));
        }
    }
    // Granted on the JDS: 0x5052 and 0x4C54 are the declaration's to read.
    auto granted = waiting(jd_peer::declaration);
    (void)process(granted, setup_connection_success{2, 0});
    require_silent(process(granted, request_extensions_success{1,
        {requested_payout_outputs_extension, large_templates_extension}}));
    REQUIRE_FALSE(granted.ungranted(requested_payout_outputs_extension));
    REQUIRE_FALSE(granted.ungranted(large_templates_extension));
    REQUIRE(granted.ungranted(merge_mining_disclosure_extension));
    // Never granted on Mining: 0x5052 and 0x4D4D.
    auto mining = ready();
    REQUIRE_FALSE(mining.ungranted(large_templates_extension));
    REQUIRE(mining.ungranted(requested_payout_outputs_extension));
    REQUIRE(mining.ungranted(merge_mining_disclosure_extension));
    require_closed(mining, process(mining, 0xcd4d, 0x01, {1}));
    for (uint16_t const id : {uint16_t{0x0002}, uint16_t{0x4000}, uint16_t{0x4c53}, uint16_t{0x4c55}}) {
        CAPTURE(id);
        REQUIRE_FALSE(waiting().ungranted(id));
    }
}

TEST_CASE("sv2 jd takes pool coinbase suffix chunks within the CHIP bounds", "[sv2 jd]") {
    auto const chunk = [](uint32_t job, size_t size, uint32_t channel = 7) {
        return new_extended_mining_job_coinbase_suffix{channel, job, data_chunk(size, 0x51)};
    };
    auto const job = [](uint32_t id, size_t suffix) {
        return new_extended_mining_job{7, id, std::nullopt, 0x20000000, true, {}, {1}, data_chunk(suffix, 2)};
    };
    // The whole coinbase: prefix, the extranonce prefix and space, and suffix.
    size_t const fixed = 1 + opened().extranonce_prefix.size() + size_t{opened().extranonce_size};
    SECTION("seventeen chunks and the job are taken, an eighteenth chunk closes") {
        auto session = ready();
        for (size_t index = 0; index < coinbase_chunk_cap; ++index) {
            CAPTURE(index);
            require_silent(process(session, chunk(11, 1)));
        }
        auto over = ready();
        for (size_t index = 0; index < coinbase_chunk_cap; ++index) require_silent(process(over, chunk(11, 1)));
        require_closed(over, process(over, chunk(11, 1)));
        require_silent(process(session, job(11, 1)));
        // The job ended the sequence; the next one counts from zero.
        for (size_t index = 0; index < coinbase_chunk_cap; ++index) require_silent(process(session, chunk(12, 1)));
    }
    SECTION("SetNewPrevHash or another job drops an unfinished sequence") {
        auto session = ready();
        for (size_t index = 0; index < coinbase_chunk_cap; ++index) require_silent(process(session, chunk(11, 1)));
        require_silent(process(session, mining_set_new_prev_hash{7, 11, target(), 1, 0x207fffff}));
        for (size_t index = 0; index < coinbase_chunk_cap; ++index) require_silent(process(session, chunk(11, 1)));
        for (size_t index = 0; index < coinbase_chunk_cap; ++index) require_silent(process(session, chunk(12, 1)));
        // A job of another id drops it too: its chunks do not count here.
        require_silent(process(session, job(13, 1)));
        require_silent(process(session, job(12, 1)));
    }
    SECTION("chunks and the job hold the coinbase to 1,000,000 bytes") {
        for (size_t const extra : {size_t{0}, size_t{1}}) {
            CAPTURE(extra);
            auto chunks = ready();
            require_silent(process(chunks, chunk(11, max_coinbase_tx_size - 1)));
            auto const last = process(chunks, chunk(11, 1 + extra));
            if (extra == 0) require_silent(last);
            else require_closed(chunks, last);

            auto whole = ready();
            require_silent(process(whole, chunk(11, max_coinbase_tx_size - fixed - 1)));
            auto const ended = process(whole, job(11, 1 + extra));
            if (extra == 0) require_silent(ended);
            else require_closed(whole, ended);
        }
        auto single_chunk = ready();
        require_closed(single_chunk, process(single_chunk, chunk(11, max_coinbase_tx_size + 1)));
    }
    SECTION("malformed, misaddressed or misplaced chunks close") {
        // The writer refuses an empty chunk, so the frame is built by hand:
        // channel 7, job 11 and a zero U24 length.
        auto empty = ready();
        require_closed(empty, process(empty, extension<new_extended_mining_job_coinbase_suffix>(),
            new_extended_mining_job_coinbase_suffix::message_type,
            data_chunk{7, 0, 0, 0, 11, 0, 0, 0, 0, 0, 0}));
        auto other = ready();
        require_closed(other, process(other, chunk(11, 1, 8)));
        // The group channel is this channel's too.
        auto group = ready();
        require_silent(process(group, chunk(11, 1, 9)));
        auto bare = ready();
        require_closed(bare, process(bare, large_templates_extension,
            new_extended_mining_job_coinbase_suffix::message_type, to_data_chunk(chunk(11, 1))));
        auto client_message = ready();
        require_closed(client_message, process(client_message, static_cast<uint16_t>(
            large_templates_extension | message_header::channel_msg_flag), 0x06, to_data_chunk(chunk(11, 1))));
    }
    SECTION("without the grant a chunk closes") {
        auto session = waiting();
        (void)process(session, setup_connection_success{2, 0});
        (void)process(session, request_extensions_error{1, {}, {}});
        require_silent(process(session, opened()));
        REQUIRE(session.ungranted(large_templates_extension));
        require_closed(session, process(session, chunk(11, 1)));
    }
}

TEST_CASE("sv2 jd declaration negotiates requested payout outputs and a refusal keeps the session open", "[sv2 jd]") {
    // Coinbase-only, so the answers here need not grant 0x4C54.
    auto granted = awaiting_coinbase_only_extensions();
    require_silent(process(granted, request_extensions_success{1,
        {0x00aa, requested_payout_outputs_extension}}));
    REQUIRE(granted.ready());
    REQUIRE(granted.payout_outputs());
    REQUIRE_FALSE(granted.channel());

    auto omitted = awaiting_coinbase_only_extensions();
    require_silent(process(omitted, request_extensions_success{1, {0x00aa}}));
    REQUIRE(omitted.ready());
    REQUIRE_FALSE(omitted.payout_outputs());

    auto refused = awaiting_coinbase_only_extensions();
    require_silent(process(refused, request_extensions_error{1,
        {requested_payout_outputs_extension}, {}}));
    REQUIRE(refused.ready());
    REQUIRE_FALSE(refused.payout_outputs());

    auto required = awaiting_coinbase_only_extensions();
    auto const closed = process(required, request_extensions_error{1, {}, {0x0002}});
    require_closed(required, closed);
    REQUIRE(closed.error == "upstream requires an unsupported extension");

    auto wrong_id = awaiting_coinbase_only_extensions();
    require_closed(wrong_id, process(wrong_id, request_extensions_success{2,
        {requested_payout_outputs_extension}}));
    auto wrong_error = awaiting_coinbase_only_extensions();
    require_closed(wrong_error, process(wrong_error, request_extensions_error{9, {}, {}}));

    auto channel_bit = awaiting_coinbase_only_extensions();
    auto const payload = to_data_chunk(request_extensions_success{1,
        {requested_payout_outputs_extension}});
    require_closed(channel_bit, process(channel_bit,
        static_cast<uint16_t>(extensions_negotiation_type | message_header::channel_msg_flag),
        request_extensions_success::message_type, payload));

    auto unexpected = awaiting_coinbase_only_extensions();
    require_closed(unexpected, process(unexpected, extensions_negotiation_type, 0x7f, {}));

    auto early = awaiting_coinbase_only_extensions();
    require_closed(early, process(early, allocate_mining_job_token_success{1, {1}, {}}));

    auto unknown = awaiting_coinbase_only_extensions();
    require_silent(process(unknown, 0x4000, 0x01, {1, 2, 3}), false);
    REQUIRE(unknown.awaiting_extensions());
    REQUIRE_FALSE(unknown.payout_outputs());
    require_silent(process(unknown, request_extensions_success{1,
        {requested_payout_outputs_extension}}));
    REQUIRE(unknown.payout_outputs());

    auto restarted = awaiting_coinbase_only_extensions();
    REQUIRE(restarted.restart_without_extensions());
    REQUIRE_FALSE(restarted.ready());
    REQUIRE_FALSE(restarted.awaiting_extensions());
    REQUIRE_FALSE(restarted.payout_outputs());
    REQUIRE_FALSE(restarted.restart_without_extensions());
    auto const setup = single<setup_connection>(restarted.start());
    REQUIRE(setup.protocol == setup_connection::protocol_job_declaration);
    REQUIRE(setup.flags == 0u);
    auto const restarted_setup = process(restarted, setup_connection_success{2, 0});
    REQUIRE_FALSE(restarted_setup.close);
    REQUIRE(restarted_setup.ready);
    REQUIRE(restarted_setup.response.empty());
    REQUIRE(restarted_setup.error.empty());
    REQUIRE(restarted.ready());
    REQUIRE_FALSE(restarted.payout_outputs());
    REQUIRE_FALSE(restarted.awaiting_extensions());
    REQUIRE_FALSE(restarted.restart_without_extensions());

    refuse_incomplete(request_extensions_success{1, {requested_payout_outputs_extension}},
        awaiting_coinbase_only_extensions);
    refuse_incomplete(request_extensions_error{1, {requested_payout_outputs_extension}, {0x0002}},
        awaiting_coinbase_only_extensions);
}

TEST_CASE("sv2 jd SetGroupChannel regroups this extended channel and ignores the rest", "[sv2 jd]") {
    auto session = ready();
    require_silent(process(session, set_group_channel{42, {1, 7}}));
    REQUIRE(session.ready());
    REQUIRE(session.channel()->channel_id == 7);
    REQUIRE(session.channel()->group_channel_id == 42);
    REQUIRE(session.channel()->extranonce_prefix == data_chunk{1, 2});

    require_silent(process(session, set_group_channel{99, {1, 2, 8}}));
    REQUIRE(session.channel()->group_channel_id == 42);
    require_silent(process(session, set_group_channel{100, {}}));
    REQUIRE(session.channel()->group_channel_id == 42);

    refuse_incomplete(set_group_channel{42, {7}}, ready);
    auto flagged = ready();
    require_closed(flagged, process(flagged, message_header::channel_msg_flag,
        set_group_channel::message_type, to_data_chunk(set_group_channel{42, {7}})));
}

TEST_CASE("sv2 jd full-template requires BCH large templates and coinbase-only takes it when granted", "[sv2 jd]") {
    // CHIP-2026-12 Serving Bitcoin Cash rules 3 and 4: a full-template client
    // asks for 0x4C54 and stops when it is not granted. Coinbase-only takes
    // it when granted and goes on without it.
    auto granted = awaiting_extensions();
    require_silent(process(granted, request_extensions_success{1, {large_templates_extension}}));
    REQUIRE(granted.ready());
    REQUIRE(granted.large_templates());
    REQUIRE_FALSE(granted.payout_outputs());

    auto both = awaiting_extensions();
    require_silent(process(both, request_extensions_success{1,
        {requested_payout_outputs_extension, large_templates_extension}}));
    REQUIRE(both.payout_outputs());
    REQUIRE(both.large_templates());

    for (bool const full_template : {true, false}) {
        CAPTURE(full_template);
        auto omitted = awaiting_extensions_in(full_template);
        REQUIRE(omitted.requires_large_templates() == full_template);
        auto const without = process(omitted, request_extensions_success{1, {requested_payout_outputs_extension}});
        auto refused = awaiting_extensions_in(full_template);
        auto const declined = process(refused, request_extensions_error{1, {large_templates_extension}, {}});
        if (full_template) {
            require_closed(omitted, without);
            REQUIRE(without.error == "JDS did not grant BCH large templates (0x4C54), which full-template declarations require");
            require_closed(refused, declined);
            REQUIRE(declined.error == "JDS refused BCH large templates (0x4C54), which full-template declarations require");
        } else {
            require_silent(without);
            REQUIRE(omitted.ready());
            REQUIRE(omitted.payout_outputs());
            REQUIRE_FALSE(omitted.large_templates());
            require_silent(declined);
            REQUIRE(refused.ready());
            REQUIRE_FALSE(refused.large_templates());
        }
        // A pool that requires an extension this node lacks closes either way.
        auto required = awaiting_extensions_in(full_template);
        auto const demanded = process(required, request_extensions_error{1, {}, {0x0002}});
        require_closed(required, demanded);
        REQUIRE(demanded.error == "upstream requires an unsupported extension");
    }

    // Silence: coinbase-only replaces the connection with one that never
    // negotiates. Full-template has no such connection to go to.
    auto silent = awaiting_extensions();
    REQUIRE_FALSE(silent.restart_without_extensions());
    REQUIRE(silent.awaiting_extensions());
    auto restarted = awaiting_extensions_in(false);
    REQUIRE(restarted.restart_without_extensions());
    REQUIRE_FALSE(restarted.large_templates());
    (void)restarted.start();
    require_silent(process(restarted, setup_connection_success{2, 0}));
    REQUIRE(restarted.ready());
    REQUIRE_FALSE(restarted.large_templates());

    // Coinbase-only asks for 0x4C54 and a grant turns it on. The transaction
    // pages stay unused: that mode never sends DeclareMiningJob.
    auto coinbase_only = awaiting_extensions_in(false);
    require_silent(process(coinbase_only, request_extensions_success{1, {large_templates_extension}}));
    REQUIRE(coinbase_only.ready());
    REQUIRE(coinbase_only.large_templates());

    // Only the JDS: the pool and the verify node do not declare transactions.
    REQUIRE_FALSE(jd_session(jd_peer::mining, "pool.example", 8442, "worker", true).requires_large_templates());
    REQUIRE_FALSE(jd_session(jd_peer::verify, "verify.example", 8444, "worker", true).requires_large_templates());
}

TEST_CASE("sv2 jd mining connection opens its channel without 0x4C54 when the pool is silent", "[sv2 jd]") {
    jd_session session(jd_peer::mining, "pool.example", 8442, "worker", false);
    (void)session.start();
    auto const asked = process(session, setup_connection_success{2, 0});
    REQUIRE(session.awaiting_extensions());
    (void)single<request_extensions>(asked.response);

    auto const request = session.open_channel_without_extensions();
    REQUIRE(request);
    REQUIRE(single<open_extended_mining_channel>(*request).request_id == 1);
    REQUIRE_FALSE(session.awaiting_extensions());
    REQUIRE_FALSE(session.large_templates());
    // The wait is over, so a second call has nothing to open.
    REQUIRE_FALSE(session.open_channel_without_extensions());

    // A late grant does not turn 0x4C54 on and does not close the connection.
    require_silent(process(session, request_extensions_success{1, {large_templates_extension}}), false);
    REQUIRE_FALSE(session.large_templates());
    require_silent(process(session, opened()));
    REQUIRE(session.ready());
    REQUIRE_FALSE(session.large_templates());

    // The declaration connection replaces its socket instead.
    auto declaration = awaiting_extensions();
    REQUIRE_FALSE(declaration.open_channel_without_extensions());
    REQUIRE(declaration.awaiting_extensions());
}

TEST_CASE("sv2 jd verify node connection is coinbase-only and needs Requested Payout Outputs", "[sv2 jd]") {
    // A full-template client still declares nothing to the verify node.
    for (bool const full_template : {false, true}) {
        CAPTURE(full_template);
        jd_session session(jd_peer::verify, "verify.example", 8444, "worker", full_template);
        auto const setup = single<setup_connection>(session.start());
        REQUIRE(setup.protocol == setup_connection::protocol_job_declaration);
        REQUIRE(setup.flags == 0u);
        REQUIRE(setup.endpoint_host == "verify.example");
        REQUIRE(setup.endpoint_port == 8444);
        REQUIRE(setup.vendor == knuth_vendor());
        finish_extensions(session, true);
        REQUIRE(session.payout_outputs());
        // A Job Declaration frame on the verify connection is not one it serves.
        require_closed(session, process(session, allocate_mining_job_token_success{1, {1}, {}}));
    }

    // Without the grant there is nothing to verify with: the connection closes.
    auto omitted = waiting(jd_peer::verify);
    (void)process(omitted, setup_connection_success{2, 0});
    auto const not_listed = process(omitted, request_extensions_success{1, {0x00aa}});
    require_closed(omitted, not_listed);
    REQUIRE(not_listed.error == "verify node did not grant Requested Payout Outputs");
    auto refused = waiting(jd_peer::verify);
    (void)process(refused, setup_connection_success{2, 0});
    auto const declined = process(refused, request_extensions_error{1,
        {requested_payout_outputs_extension}, {}});
    require_closed(refused, declined);
    REQUIRE(declined.error == "verify node did not grant Requested Payout Outputs");
    auto required = waiting(jd_peer::verify);
    (void)process(required, setup_connection_success{2, 0});
    auto const demanded = process(required, request_extensions_error{1, {}, {0x0002}});
    require_closed(required, demanded);
    REQUIRE(demanded.error == "upstream requires an unsupported extension");

    // No coinbase-only refusal hint: the verify node is not the JDS.
    auto setup_refused = waiting(jd_peer::verify, false);
    auto const answer = process(setup_refused, setup_connection_error{1, "unsupported-feature-flags"});
    require_closed(setup_refused, answer);
    REQUIRE(answer.error == "upstream refused setup (unsupported-feature-flags)");
    // Setup flags are refused as on the JDS.
    auto flagged = waiting(jd_peer::verify);
    require_closed(flagged, process(flagged, setup_connection_success{2, 1}));
}

TEST_CASE("sv2 jd verify node connection takes BCH large templates for chunked answers", "[sv2 jd]") {
    auto both = waiting(jd_peer::verify);
    auto const asked = process(both, setup_connection_success{2, 0});
    REQUIRE(single<request_extensions>(asked.response).requested_extensions == std::vector<uint16_t>{
        requested_payout_outputs_extension, large_templates_extension});
    require_silent(process(both, request_extensions_success{1,
        {requested_payout_outputs_extension, large_templates_extension}}));
    REQUIRE(both.ready());
    REQUIRE(both.payout_outputs());
    REQUIRE(both.large_templates());

    auto payout_only = waiting(jd_peer::verify);
    (void)process(payout_only, setup_connection_success{2, 0});
    require_silent(process(payout_only, request_extensions_success{1, {requested_payout_outputs_extension}}));
    REQUIRE(payout_only.ready());
    REQUIRE(payout_only.payout_outputs());
    REQUIRE_FALSE(payout_only.large_templates());
    // An ungranted 0x4C54 frame closes, as on the JDS.
    auto const ungranted = process(payout_only, large_templates_extension,
        allocate_mining_job_token_coinbase_outputs::message_type,
        to_data_chunk(allocate_mining_job_token_coinbase_outputs{1, {0x01}}));
    require_closed(payout_only, ungranted);
    REQUIRE(ungranted.error == "upstream sent a frame of an extension it did not grant");

    // 0x4C54 alone is no reason for this connection.
    auto large_only = waiting(jd_peer::verify);
    (void)process(large_only, setup_connection_success{2, 0});
    auto const refused = process(large_only, request_extensions_success{1, {large_templates_extension}});
    require_closed(large_only, refused);
    REQUIRE(refused.error == "verify node did not grant Requested Payout Outputs");
}
