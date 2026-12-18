// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SV2_JD_SESSION_HPP
#define KTH_NODE_SV2_JD_SESSION_HPP

#include <kth/node/sv2/feature.hpp>

#include <cstdint>
#include <optional>
#include <string>

#include <kth/infrastructure/utility/data.hpp>
#include <kth/node/mining/work.hpp>
#include <kth/node/sv2/framing.hpp>
#include <kth/node/sv2/mining_messages.hpp>

namespace kth::node::sv2 {

// verify is a second node, which did not issue the token, that recomputes
// the payout outputs (CHIP-2026-12 0x5052 VerifyPayoutOutputs).
enum class jd_peer { mining, declaration, verify };

// One upstream's setup and channel state. Socket ownership and deadlines stay
// with the connection; this state only consumes complete authenticated frames.
struct jd_session {
    static constexpr uint32_t max_payload_size = 1024 * 1024;
    static constexpr uint16_t min_extranonce_size = mining::jd_min_extranonce_size;

    struct result {
        data_chunk response;
        bool close = false;
        bool ready = false;
        std::string error;
    };

    jd_session(jd_peer peer, std::string host, uint16_t port,
        std::string user_identity, bool full_template);

    // Single use. Empty means the session could not be started.
    [[nodiscard]] data_chunk start();
    [[nodiscard]] result process(message_header const& header, byte_span payload);
    [[nodiscard]] bool ready() const;
    // True only after RequestExtensions.Success lists Requested Payout Outputs.
    [[nodiscard]] bool payout_outputs() const;
    // True after RequestExtensions.Success lists BCH large templates (0x4C54).
    // Coinbase-only asks for it too: that grant covers coinbase chunks, not
    // the transaction-list pages.
    [[nodiscard]] bool large_templates() const;
    // A frame of this extension closes the connection: it is 0x4C54, 0x5052
    // or 0x4D4D and RequestExtensions.Success did not grant it here
    // (CHIP-2026-12 handshake rule 5). Takes message_header::extension().
    [[nodiscard]] bool ungranted(uint16_t extension) const;
    [[nodiscard]] bool awaiting_extensions() const;
    // A full-template JDS connection. It must have BCH large templates
    // (0x4C54) granted: an answer without it, a refusal or silence ends the
    // connection with an error naming it, never a connection without it
    // (CHIP-2026-12 Serving Bitcoin Cash rules 3 and 4).
    [[nodiscard]] bool requires_large_templates() const;
    // Job Declaration only. A coinbase-only SetupConnection was refused for
    // DECLARE_TX_DATA, so this JDS takes full-template declarations only
    // (CHIP-2026-12 Refusal and Fallback).
    [[nodiscard]] bool full_template_required() const;
    // After that refusal, return to idle in full-template mode, so start()
    // sets the next connection up with DECLARE_TX_DATA and asks for the
    // extensions again. The refused connection is never set up a second
    // time. Returns false unless the session closed on that refusal.
    bool restart_full_template();
    // RequestExtensions went unanswered. Return to idle so start() sends
    // SetupConnection again, and leave negotiation off: the next success is
    // ready and does not send RequestExtensions. Returns false unless that
    // wait was still open, so a mining timeout is unchanged, and on a
    // connection that requires_large_templates().
    bool restart_without_extensions();
    // Mining connection only. The pool did not answer RequestExtensions, which
    // core Stratum V2 allows (unknown extensions are discarded). Open the
    // channel on this socket without 0x4C54. Returns the OpenExtendedMiningChannel
    // frame, or nothing unless the mining wait was still open.
    [[nodiscard]] std::optional<data_chunk> open_channel_without_extensions();
    [[nodiscard]] std::optional<open_extended_mining_channel_success> const& channel() const;

    // The downstream channels' summed nominal hash rate (sv2-spec 5.3.2), zero
    // until a miner connects. The channel request carries the value noted last.
    void note_hash_rate(float value);
    // UpdateChannel once the channel is open and the noted rate is not the one
    // the pool last received. It repeats the max_target the channel opened with.
    [[nodiscard]] std::optional<update_channel> hash_rate_update();

private:
    enum class state {
        idle, awaiting_setup, awaiting_extensions, awaiting_channel, ready, closed
    };

    [[nodiscard]] result fail(std::string error);
    [[nodiscard]] result process_setup(message_header const& header, byte_span payload);
    [[nodiscard]] result process_extensions(message_header const& header, byte_span payload);
    [[nodiscard]] result process_channel(message_header const& header, byte_span payload);
    [[nodiscard]] result process_mining(message_header const& header, byte_span payload);
    [[nodiscard]] result process_suffix_chunk(message_header const& header, byte_span payload);
    [[nodiscard]] result open_channel();
    [[nodiscard]] bool matches_channel(uint32_t id) const;

    jd_peer peer_;
    std::string host_;
    uint16_t port_;
    std::string identity_;
    bool full_template_;
    state state_ = state::idle;
    // The first connection always asks. Cleared only for the one reconnect
    // that proceeds without extensions.
    bool negotiate_extensions_ = true;
    bool payout_outputs_ = false;
    bool large_templates_ = false;
    bool full_template_required_ = false;
    // The open NewExtendedMiningJob.CoinbaseSuffix (0x07) sequence. Work
    // selection never mines pool jobs, so only its size is kept, to hold it
    // to the chunk count and coinbase size bounds.
    struct suffix_sequence {
        uint32_t channel_id;
        uint32_t job_id;
        size_t count;
        size_t bytes;
    };
    std::optional<suffix_sequence> suffix_;
    std::string error_;
    std::optional<open_extended_mining_channel_success> channel_;
    float hash_rate_ = 0;
    // Sent in the channel request or the last UpdateChannel.
    float reported_hash_rate_ = 0;
};

} // namespace kth::node::sv2

#endif
