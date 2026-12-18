// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SV2_JD_DECLARATION_HPP
#define KTH_NODE_SV2_JD_DECLARATION_HPP

#include <kth/node/sv2/feature.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

#include <kth/node/mining/work.hpp>
#include <kth/node/sv2/jd_messages.hpp>
#include <kth/node/sv2/jd_session.hpp>

namespace kth::node::sv2 {

// One outstanding local selection. The owner supplies deadlines and queues
// complete frames; neither a pool reply nor missing transaction data can wait
// on a downstream miner or the block connection path.
struct jd_declaration {
    struct result {
        data_chunk mining;
        data_chunk declaration;
        // For the verify node, when payout verification is on.
        data_chunk verify;
        bool progress = false;
        bool accepted = false;
        // The pool has no payout outputs for this template now: its own node
        // is on another tip than this one. Nothing is in flight and nothing
        // failed. The owner starts the declaration again after a wait.
        bool deferred = false;
        // The pool's payouts moved while nothing was in flight: the outputs of
        // the installed job, or the answer this object waits for, rest on
        // what the pool has left. The owner declares the template again.
        bool outdated = false;
        std::string error;
    };

    jd_declaration(std::string identity, bool full_template);

    [[nodiscard]] result start(blockchain::mining_template value,
        open_extended_mining_channel_success const& channel);
    [[nodiscard]] result process(jd_peer peer, message_header const& header, byte_span payload);
    // Ignored once a declaration is in flight. The attempt keeps the choice it started with.
    void use_payout_outputs(bool enabled);
    // BCH large templates (0x4C54), negotiated on the JDS connection. Ignored
    // once a declaration is in flight, like use_payout_outputs.
    void use_large_templates(bool enabled);
    // 0x4C54 on the upstream Mining connection. Required before 0x06 chunks.
    void use_mining_large_templates(bool enabled);
    // The JDS refused coinbase-only, and the next JDS connection is set up for
    // full-template declarations. Ignored once a declaration is in flight.
    void use_full_template();
    // Have a second node recompute each set of payout outputs before the job
    // is declared. Ignored once a declaration is in flight, as above.
    void use_verification(bool enabled);
    // 0x4C54 on the verify node connection. Required before 0x5052 0x07
    // chunks from that node.
    void use_verify_large_templates(bool enabled);
    [[nodiscard]] bool pending() const;
    [[nodiscard]] std::optional<mining::declared_work> const& work() const;
    // The template last given to start(), kept across a refusal so fallback
    // can pay the solo address from the same selection.
    [[nodiscard]] bool has_template() const;
    [[nodiscard]] blockchain::mining_template const& template_value() const;
    // Full-template only, and only after DeclareMiningJob.Success. Spec 6.4.9
    // does not define PushSolution for coinbase-only.
    [[nodiscard]] bool can_push_solution() const;
    // Coinbase-only never sends PushSolution. Callers use this so they do not
    // hold a block they are not going to push.
    [[nodiscard]] bool full_template() const;
    // Drop an in-flight declaration whose tip is no longer current. Its
    // request id stays recognized, so a late reply is ignored after the next
    // declaration has started.
    void supersede();
    void note_target(hash_digest const& target);

private:
    enum class state { idle, allocating, requesting, verifying, declaring, installing, accepted, failed };

    [[nodiscard]] result fail(std::string reason);
    [[nodiscard]] result install(data_chunk token);
    [[nodiscard]] result send_allocation();
    [[nodiscard]] result retry_allocation();
    [[nodiscard]] result defer();
    // Whether a job refusal with this code only asks to declare again later.
    [[nodiscard]] bool later(std::string_view code) const;
    [[nodiscard]] result request_payout(data_chunk token, size_t reservation);
    [[nodiscard]] result declare_work(data_chunk token);
    [[nodiscard]] result note_stale(byte_span payload);
    [[nodiscard]] result process_payout(jd_peer peer, message_header const& header, byte_span payload);
    [[nodiscard]] result supply(std::vector<uint32_t> const& positions);
    [[nodiscard]] result accept_payout(request_payout_outputs_success const& success);
    [[nodiscard]] result refuse_payout(request_payout_outputs_error const& error);
    [[nodiscard]] result verify_payout(request_payout_outputs_success const& success);
    [[nodiscard]] result process_verify(message_header const& header, byte_span payload);
    [[nodiscard]] bool retired(uint32_t id) const;
    [[nodiscard]] result append_chunk(data_chunk& stored, size_t& count, data_chunk chunk);
    void clear_chunks();

    // One id per replaced declaration. A handful of tip changes can outrun a
    // reply; an id older than this is treated as one this client never sent.
    static constexpr size_t max_retired_request_ids = 8;

    std::string identity_;
    bool full_template_;
    bool has_template_ = false;
    bool payout_outputs_ = false;
    bool large_templates_ = false;
    bool mining_large_templates_ = false;
    bool verification_ = false;
    bool verify_large_templates_ = false;
    data_chunk allocation_chunks_;
    data_chunk payout_chunks_;
    data_chunk verify_chunks_;
    size_t allocation_chunk_count_ = 0;
    size_t payout_chunk_count_ = 0;
    size_t verify_chunk_count_ = 0;
    bool restart_ = false;
    state state_ = state::idle;
    uint32_t request_id_ = 0;
    std::deque<uint32_t> retired_request_ids_;
    uint32_t notice_epoch_ = 0;
    uint32_t token_epoch_ = 0;
    uint32_t restarts_ = 0;
    size_t reservation_ = 0;
    blockchain::mining_template template_{};
    open_extended_mining_channel_success channel_;
    std::optional<mining::declared_work> work_;
    data_chunk token_;
    // The coinbase_script_head of the payout request in flight.
    data_chunk script_head_;
    // While verifying: the answer of the pool, and the work built on it,
    // which downstream miners do not get until the verify node agrees.
    std::optional<request_payout_outputs_success> payout_;
    std::optional<mining::declared_work> unverified_work_;
    std::vector<data_chunk> transactions_;
};

} // namespace kth::node::sv2

#endif // KTH_NODE_SV2_JD_DECLARATION_HPP
