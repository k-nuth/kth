// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sv2/jd_session.hpp>

#include <algorithm>
#include <format>
#include <utility>

#include <spdlog/spdlog.h>

#include <kth/domain/version.hpp>
#include <kth/node/sv2/connection.hpp>
#include <kth/node/sv2/jd_messages.hpp>
#include <kth/node/sv2/primitives.hpp>

namespace kth::node::sv2 {

namespace {

constexpr uint32_t channel_request_id = 1;
constexpr uint16_t extensions_request_id = 1;
constexpr uint32_t jd_flag_declare_tx_data = 1u << 0;

// The channel asks for no target ceiling. Each UpdateChannel repeats it, so a
// hash rate change never also asks the pool for harder shares (sv2-spec 5.3.7).
hash_digest open_max_target() {
    hash_digest target;
    target.fill(0xff);
    return target;
}

template <typename Message>
data_chunk frame(Message const& message) {
    auto const payload = to_data_chunk(message);
    auto bytes = to_data_chunk(message_header{framed_extension_type<Message>(),
        Message::message_type, static_cast<uint32_t>(payload.size())});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

template <typename Message>
std::optional<Message> parse(byte_span payload) {
    byte_reader source(payload);
    auto message = Message::from_data(source);
    if ( ! message || ! source.is_exhausted()) return std::nullopt;
    return std::move(*message);
}

bool nonzero(hash_digest const& target) {
    return std::any_of(target.begin(), target.end(), [](uint8_t byte) { return byte != 0; });
}

std::string printable_error_code(std::string const& code) {
    // Upstream text reaches the log. The reader takes printable ASCII only
    // (STR0_255), so it is one line already; keep it short.
    return code.substr(0, 64);
}

} // namespace

jd_session::jd_session(jd_peer peer, std::string host, uint16_t port,
    std::string user_identity, bool full_template)
    : peer_(peer)
    , host_(std::move(host))
    , port_(port)
    , identity_(std::move(user_identity))
    , full_template_(full_template)
{}

data_chunk jd_session::start() {
    if (state_ != state::idle) {
        (void)fail("upstream session already started");
        return {};
    }
    if (host_.empty() || host_.size() > b0_255_max || port_ == 0
        || identity_.empty() || identity_.size() > b0_255_max) {
        (void)fail("invalid upstream session settings");
        return {};
    }
    setup_connection setup;
    setup.protocol = peer_ == jd_peer::mining
        ? setup_connection::protocol_mining : setup_connection::protocol_job_declaration;
    setup.min_version = 2;
    setup.max_version = 2;
    // The downstream engine permits version rolling, so a fixed-version pool
    // cannot account for the same work without changing its search space.
    // The verify node declares nothing, so its connection is Coinbase-Only.
    setup.flags = peer_ == jd_peer::mining
        ? mining_flag_requires_work_selection | mining_flag_requires_version_rolling
        : peer_ == jd_peer::declaration && full_template_ ? jd_flag_declare_tx_data : 0;
    setup.endpoint_host = host_;
    setup.endpoint_port = port_;
    // sv2-spec 3.6.1: vendor names the developer and its version, and
    // hardware_version the package in use. A node has no telemetry device id.
    setup.vendor = std::format("{} {}", kth::client_name, kth::version);
    setup.hardware_version = std::format("{} {} full node", kth::client_name, kth::currency_name);
    state_ = state::awaiting_setup;
    return frame(setup);
}

bool jd_session::ready() const {
    return state_ == state::ready;
}

bool jd_session::payout_outputs() const {
    return payout_outputs_;
}

bool jd_session::large_templates() const {
    return large_templates_;
}

bool jd_session::ungranted(uint16_t extension) const {
    if ( ! needs_grant(extension)) return false;
    if (extension == large_templates_extension) return ! large_templates_;
    if (extension == requested_payout_outputs_extension) return ! payout_outputs_;
    return true;
}

bool jd_session::awaiting_extensions() const {
    return state_ == state::awaiting_extensions;
}

bool jd_session::requires_large_templates() const {
    return peer_ == jd_peer::declaration && full_template_;
}

bool jd_session::full_template_required() const {
    return full_template_required_;
}

bool jd_session::restart_full_template() {
    if (state_ != state::closed || ! full_template_required_) return false;
    full_template_ = true;
    full_template_required_ = false;
    payout_outputs_ = false;
    large_templates_ = false;
    negotiate_extensions_ = true;
    error_.clear();
    state_ = state::idle;
    return true;
}

bool jd_session::restart_without_extensions() {
    if (state_ != state::awaiting_extensions || requires_large_templates()) return false;
    // Idle lets start() send SetupConnection again. Negotiation stays off, so
    // this session cannot sit in awaiting_extensions a second time.
    payout_outputs_ = false;
    large_templates_ = false;
    negotiate_extensions_ = false;
    state_ = state::idle;
    return true;
}

std::optional<data_chunk> jd_session::open_channel_without_extensions() {
    if (peer_ != jd_peer::mining || state_ != state::awaiting_extensions) return std::nullopt;
    // A late answer is ignored in process_channel. Large coinbases stay off on
    // this connection: SetCustomMiningJob carries at most one B0_64K field.
    large_templates_ = false;
    negotiate_extensions_ = false;
    return open_channel().response;
}

std::optional<open_extended_mining_channel_success> const& jd_session::channel() const {
    return channel_;
}

void jd_session::note_hash_rate(float value) {
    hash_rate_ = value;
}

std::optional<update_channel> jd_session::hash_rate_update() {
    if ( ! ready() || ! channel_ || hash_rate_ == reported_hash_rate_) return std::nullopt;
    reported_hash_rate_ = hash_rate_;
    return update_channel{channel_->channel_id, hash_rate_, open_max_target()};
}

jd_session::result jd_session::fail(std::string error) {
    state_ = state::closed;
    channel_.reset();
    suffix_.reset();
    error_ = std::move(error);
    return {{}, true, false, error_};
}

jd_session::result jd_session::process_setup(message_header const& header, byte_span payload) {
    if (header.channel_msg()) return fail("invalid upstream setup frame");
    if (header.msg_type == setup_connection_error::message_type) {
        auto const error = parse<setup_connection_error>(payload);
        if ( ! error) return fail("malformed upstream setup error");
        auto reason = "upstream refused setup (" + printable_error_code(error->error_code) + ")";
        // SetupConnection.Error names the flags behind the refusal. A JDS that
        // wants DECLARE_TX_DATA accepts only full-template declarations. The
        // owner may set a new connection up that way; never this one.
        if (peer_ == jd_peer::declaration && ! full_template_
            && error->error_code == "unsupported-feature-flags"
            && (error->flags & jd_flag_declare_tx_data) != 0) {
            reason += "; this JDS requires full-template declarations";
            auto out = fail(std::move(reason));
            full_template_required_ = true;
            return out;
        }
        return fail(std::move(reason));
    }
    if (header.msg_type != setup_connection_success::message_type) {
        return fail("unexpected upstream setup message");
    }
    auto const success = parse<setup_connection_success>(payload);
    if ( ! success || success->used_version != 2) return fail("invalid upstream setup version");
    uint32_t const allowed = peer_ == jd_peer::mining ? mining_flag_requires_extended_channels : 0;
    if ((success->flags & ~allowed) != 0) return fail("unsupported upstream setup flags");
    if (peer_ == jd_peer::declaration && ! negotiate_extensions_) {
        // The previous connection already sent RequestExtensions and was closed
        // when that response did not arrive. This one must not send it again.
        payout_outputs_ = false;
        large_templates_ = false;
        state_ = state::ready;
        return {{}, false, true, {}};
    }
    if ( ! negotiate_extensions_) {
        if (peer_ == jd_peer::mining) return open_channel();
    }
    // The response has to arrive before any further message. On Job
    // Declaration, silence is not a refusal: the caller closes this socket
    // and opens one that does not negotiate. The Mining connection asks only
    // for 0x4C54, so a coinbase above 65,535 bytes can be sent as 0x06.
    request_extensions request;
    request.request_id = extensions_request_id;
    if (peer_ != jd_peer::mining) {
        request.requested_extensions.push_back(requested_payout_outputs_extension);
        // Coinbase-only sends no transaction list. It still asks for 0x4C54 so
        // a coinbase above 65,535 bytes can arrive as 0x0A and 0x5052 0x07,
        // from the JDS and from the verify node.
        request.requested_extensions.push_back(large_templates_extension);
    } else {
        request.requested_extensions.push_back(large_templates_extension);
    }
    state_ = state::awaiting_extensions;
    payout_outputs_ = false;
    large_templates_ = false;
    return {frame(request), false, false, {}};
}

jd_session::result jd_session::open_channel() {
    open_extended_mining_channel request;
    request.request_id = channel_request_id;
    request.user_identity = identity_;
    // Miners that connected before the pool answered setup are already counted.
    request.nominal_hash_rate = hash_rate_;
    request.max_target = open_max_target();
    request.min_extranonce_size = min_extranonce_size;
    reported_hash_rate_ = hash_rate_;
    state_ = state::awaiting_channel;
    return {frame(request), false, false, {}};
}

jd_session::result jd_session::process_extensions(message_header const& header, byte_span payload) {
    if (header.extension() != extensions_negotiation_type) {
        // A base message before negotiation finishes is out of order. Any other
        // extension is not this request's answer and must not end the wait.
        if (header.extension() == 0 || header.channel_msg()) {
            return fail("unexpected message during extension negotiation");
        }
        return {{}, false, false, {}};
    }
    if (header.channel_msg()) return fail("invalid extension negotiation frame");
    if (header.msg_type == request_extensions_success::message_type) {
        auto const success = parse<request_extensions_success>(payload);
        if ( ! success || success->request_id != extensions_request_id) {
            return fail("invalid extension negotiation success");
        }
        auto const supported = [&](uint16_t extension) {
            return std::find(success->supported_extensions.begin(),
                success->supported_extensions.end(), extension)
                != success->supported_extensions.end();
        };
        payout_outputs_ = peer_ != jd_peer::mining
            && supported(requested_payout_outputs_extension);
        large_templates_ = supported(large_templates_extension);
        // VerifyPayoutOutputs is the only reason for this connection.
        if (peer_ == jd_peer::verify && ! payout_outputs_) {
            return fail("verify node did not grant Requested Payout Outputs");
        }
        if (requires_large_templates() && ! large_templates_) {
            return fail("JDS did not grant BCH large templates (0x4C54), which full-template declarations require");
        }
        if (peer_ == jd_peer::mining) return open_channel();
        state_ = state::ready;
        return {{}, false, true, {}};
    }
    if (header.msg_type == request_extensions_error::message_type) {
        auto const error = parse<request_extensions_error>(payload);
        if ( ! error || error->request_id != extensions_request_id) {
            return fail("invalid extension negotiation error");
        }
        // An extension this node does not implement, and the pool requires it.
        if ( ! error->required_extensions.empty()) return fail("upstream requires an unsupported extension");
        if (peer_ == jd_peer::verify) return fail("verify node did not grant Requested Payout Outputs");
        if (requires_large_templates()) {
            return fail("JDS refused BCH large templates (0x4C54), which full-template declarations require");
        }
        payout_outputs_ = false;
        large_templates_ = false;
        if (peer_ == jd_peer::mining) return open_channel();
        state_ = state::ready;
        return {{}, false, true, {}};
    }
    return fail("unexpected extension negotiation message");
}

jd_session::result jd_session::process_channel(message_header const& header, byte_span payload) {
    // An answer to the RequestExtensions this connection stopped waiting for.
    if (header.extension() == extensions_negotiation_type && ! negotiate_extensions_
        && peer_ == jd_peer::mining) {
        return {{}, false, false, {}};
    }
    if (header.channel_msg()) return fail("invalid upstream channel frame");
    if (header.msg_type == open_mining_channel_error::message_type) {
        auto const error = parse<open_mining_channel_error>(payload);
        if ( ! error || error->request_id != channel_request_id) {
            return fail("invalid upstream channel error");
        }
        return fail("upstream refused extended channel (" + printable_error_code(error->error_code) + ")");
    }
    if (header.msg_type != open_extended_mining_channel_success::message_type) {
        return fail("unexpected upstream channel message");
    }
    auto success = parse<open_extended_mining_channel_success>(payload);
    if ( ! success || success->request_id != channel_request_id || ! nonzero(success->target)
        || success->channel_id == success->group_channel_id
        || success->extranonce_size < min_extranonce_size
        || size_t{success->extranonce_size} + success->extranonce_prefix.size() > 32) {
        return fail("invalid upstream extended channel");
    }
    channel_ = std::move(*success);
    state_ = state::ready;
    return {{}, false, true, {}};
}

bool jd_session::matches_channel(uint32_t id) const {
    return id == channel_->channel_id || id == channel_->group_channel_id;
}

jd_session::result jd_session::process_suffix_chunk(message_header const& header, byte_span payload) {
    // On Mining, 0x07 is the one server message of BCH large templates.
    if ( ! header.channel_msg() || header.msg_type != new_extended_mining_job_coinbase_suffix::message_type) {
        return fail("unexpected upstream large template message");
    }
    // The reader refuses an empty chunk (CHIP-2026-12 chunking rule 1).
    auto const message = parse<new_extended_mining_job_coinbase_suffix>(payload);
    if ( ! message || ! matches_channel(message->channel_id)) {
        return fail("invalid upstream coinbase suffix chunk");
    }
    // Chunks of another job drop the unfinished sequence (rule 9).
    if ( ! suffix_ || suffix_->channel_id != message->channel_id || suffix_->job_id != message->job_id) {
        suffix_ = suffix_sequence{message->channel_id, message->job_id, 0, 0};
    }
    // Rules 5 and 6, checked before the chunk counts.
    if (suffix_->count >= coinbase_chunk_cap) return fail("too many upstream coinbase suffix chunks");
    if (message->chunk.size() > max_coinbase_tx_size - suffix_->bytes) {
        return fail("upstream coinbase suffix exceeds the consensus coinbase size");
    }
    ++suffix_->count;
    suffix_->bytes += message->chunk.size();
    return {{}, false, true, {}};
}

jd_session::result jd_session::process_mining(message_header const& header, byte_span payload) {
    // SetGroupChannel (type 0x25) has the channel bit clear. The check below
    // would close a regrouping of this extended channel (sv2-spec 5.3.22).
    if ( ! header.channel_msg() && header.msg_type == set_group_channel::message_type) {
        auto const message = parse<set_group_channel>(payload);
        if ( ! message) return fail("invalid upstream group channel");
        if (std::find(message->channel_ids.begin(), message->channel_ids.end(),
                channel_->channel_id) != message->channel_ids.end()) {
            channel_->group_channel_id = message->group_channel_id;
        }
        return {{}, false, true, {}};
    }
    if ( ! header.channel_msg()) return fail("invalid upstream mining frame");
    switch (header.msg_type) {
        case set_target::message_type: {
            auto const message = parse<set_target>(payload);
            if ( ! message || ! matches_channel(message->channel_id) || ! nonzero(message->target)) {
                return fail("invalid upstream target");
            }
            channel_->target = message->target;
            break;
        }
        case set_extranonce_prefix::message_type: {
            auto message = parse<set_extranonce_prefix>(payload);
            if ( ! message || ! matches_channel(message->channel_id)) {
                return fail("invalid upstream extranonce prefix");
            }
            // The protocol requires prefixes addressed to a group to be ignored.
            if (message->channel_id != channel_->channel_id) break;
            if (size_t{channel_->extranonce_size} + message->extranonce_prefix.size() > 32) {
                return fail("upstream extranonce no longer fits");
            }
            channel_->extranonce_prefix = std::move(message->extranonce_prefix);
            break;
        }
        case new_extended_mining_job::message_type: {
            auto const message = parse<new_extended_mining_job>(payload);
            if ( ! message || ! matches_channel(message->channel_id)) {
                return fail("invalid upstream job");
            }
            // The whole coinbase, with the chunks of this job before it, stays
            // within the consensus size (CHIP-2026-12 chunking rule 6).
            size_t chunked = 0;
            if (suffix_ && suffix_->channel_id == message->channel_id && suffix_->job_id == message->job_id) {
                chunked = suffix_->bytes;
            }
            suffix_.reset();
            size_t const fixed = message->coinbase_tx_prefix.size() + message->coinbase_tx_suffix.size()
                + channel_->extranonce_prefix.size() + size_t{channel_->extranonce_size};
            if (fixed > max_coinbase_tx_size || chunked > max_coinbase_tx_size - fixed) {
                return fail("upstream job coinbase exceeds the consensus coinbase size");
            }
            // Work selection always uses the node's own template. Pool jobs
            // carry no selection or activation state into our custom work.
            break;
        }
        case mining_set_new_prev_hash::message_type: {
            auto const message = parse<mining_set_new_prev_hash>(payload);
            if ( ! message || ! matches_channel(message->channel_id)) {
                return fail("invalid upstream previous hash");
            }
            // Partial 0x07 chunks of an unfinished job are dropped (rule 9).
            suffix_.reset();
            break;
        }
        case close_channel::message_type: {
            auto const message = parse<close_channel>(payload);
            if ( ! message || ! matches_channel(message->channel_id)) {
                return fail("invalid upstream channel close");
            }
            return fail("upstream closed extended channel");
        }
        case update_channel_error::message_type: {
            auto const message = parse<update_channel_error>(payload);
            // Only this channel id is ever updated. An error naming its group
            // or another id answers nothing this client sent.
            if ( ! message || message->channel_id != channel_->channel_id) {
                return fail("invalid upstream channel update error");
            }
            // The pool keeps the channel as it was, so jobs and shares go on
            // (sv2-spec 5.3.8). The refused sum is not sent again.
            spdlog::warn("[sv2 jd] Pool refused the channel hash rate update ({}); mining continues",
                printable_error_code(message->error_code));
            break;
        }
        default:
            return fail("unexpected upstream mining message");
    }
    return {{}, false, true, {}};
}

jd_session::result jd_session::process(message_header const& header, byte_span payload) {
    if (state_ == state::closed) return {{}, true, false, error_};
    if (state_ == state::idle) return fail("upstream session has not started");
    uint32_t const cap = large_templates_ ? u24_max : max_payload_size;
    if (header.msg_length != payload.size() || payload.size() > cap) {
        return fail("invalid upstream frame length");
    }
    // Before the grant as after it (CHIP-2026-12 handshake rule 5).
    if (ungranted(header.extension())) return fail("upstream sent a frame of an extension it did not grant");
    if (state_ == state::awaiting_extensions) return process_extensions(header, payload);
    if (header.extension() == large_templates_extension && peer_ == jd_peer::mining && ready()) {
        return process_suffix_chunk(header, payload);
    }
    if (header.extension() != 0) return {{}, false, ready(), {}};
    if (state_ == state::awaiting_setup) return process_setup(header, payload);
    if (state_ == state::awaiting_channel) return process_channel(header, payload);
    if (peer_ == jd_peer::mining) return process_mining(header, payload);
    return fail("unexpected upstream declaration message");
}

} // namespace kth::node::sv2
