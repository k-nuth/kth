// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SV2_JD_MESSAGES_HPP
#define KTH_NODE_SV2_JD_MESSAGES_HPP

#include <kth/node/sv2/feature.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <kth/infrastructure/error.hpp>
#include <kth/infrastructure/hash_define.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/node/sv2/framing.hpp>

namespace kth::node::sv2 {

// Frames this declaration state machine accepts. Tokens, errors, and a
// missing-transaction index list (at most 4 + 2 + 2*65535 bytes) fit well
// below 1 MiB. jd_session::max_payload_size and jd_connection::max_payload_size
// are the same cap on frames the connection reads.
inline constexpr size_t jd_message_max_payload = 1024 * 1024;

// Outbound payload cap. A frame's msg_length is a U24 (sv2-spec 3.2), so one
// message carries at most 2^24 - 1 bytes. u24_max is that width.
inline constexpr size_t jd_frame_max_payload = u24_max;

struct allocate_mining_job_token {
    static constexpr uint8_t message_type = 0x50;
    static constexpr bool channel_message = false;

    std::string user_identifier;
    uint32_t request_id = 0;

    [[nodiscard]] size_t serialized_size() const { return 1 + user_identifier.size() + 4; }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<allocate_mining_job_token> from_data(byte_reader& source);
};

struct allocate_mining_job_token_success {
    static constexpr uint8_t message_type = 0x51;
    static constexpr bool channel_message = false;

    uint32_t request_id = 0;
    data_chunk mining_job_token;
    data_chunk coinbase_tx_outputs;

    [[nodiscard]] size_t serialized_size() const { return 4 + 1 + mining_job_token.size() + 2 + coinbase_tx_outputs.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<allocate_mining_job_token_success> from_data(byte_reader& source);
};

struct declare_mining_job {
    static constexpr uint8_t message_type = 0x57;
    static constexpr bool channel_message = false;

    uint32_t request_id = 0;
    data_chunk mining_job_token;
    uint32_t version = 0;
    data_chunk coinbase_tx_prefix;
    data_chunk coinbase_tx_suffix;
    // BCH has no witness: these are transaction ids in the template's CTOR order.
    std::vector<hash_digest> wtxid_list;
    data_chunk excess_data;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<declare_mining_job> from_data(byte_reader& source);
};

struct declare_mining_job_success {
    static constexpr uint8_t message_type = 0x58;
    static constexpr bool channel_message = false;

    uint32_t request_id = 0;
    data_chunk new_mining_job_token;

    [[nodiscard]] size_t serialized_size() const { return 4 + 1 + new_mining_job_token.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<declare_mining_job_success> from_data(byte_reader& source);
};

struct declare_mining_job_error {
    static constexpr uint8_t message_type = 0x59;
    static constexpr bool channel_message = false;

    uint32_t request_id = 0;
    std::string error_code;
    data_chunk error_details;

    [[nodiscard]] size_t serialized_size() const { return 4 + 1 + error_code.size() + 2 + error_details.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<declare_mining_job_error> from_data(byte_reader& source);
};

struct provide_missing_transactions {
    static constexpr uint8_t message_type = 0x55;
    static constexpr bool channel_message = false;

    uint32_t request_id = 0;
    std::vector<uint16_t> unknown_tx_position_list;

    [[nodiscard]] size_t serialized_size() const { return 4 + 2 + 2 * unknown_tx_position_list.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<provide_missing_transactions> from_data(byte_reader& source);
};

struct provide_missing_transactions_success {
    static constexpr uint8_t message_type = 0x56;
    static constexpr bool channel_message = false;

    uint32_t request_id = 0;
    std::vector<data_chunk> transaction_list;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<provide_missing_transactions_success> from_data(byte_reader& source);
};

struct push_solution {
    static constexpr uint8_t message_type = 0x60;
    static constexpr bool channel_message = false;

    data_chunk extranonce;
    hash_digest prev_hash{};
    uint32_t nonce = 0;
    uint32_t ntime = 0;
    uint32_t nbits = 0;
    uint32_t version = 0;

    [[nodiscard]] size_t serialized_size() const { return 1 + extranonce.size() + hash_size + 4 * 4; }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<push_solution> from_data(byte_reader& source);
};

struct set_custom_mining_job {
    static constexpr uint8_t message_type = 0x22;
    static constexpr bool channel_message = true;

    uint32_t channel_id = 0;
    uint32_t request_id = 0;
    data_chunk mining_job_token;
    uint32_t version = 0;
    hash_digest prev_hash{};
    uint32_t ntime_start = 0;
    uint32_t nbits = 0;
    uint32_t coinbase_tx_version = 0;
    data_chunk coinbase_prefix;
    uint32_t coinbase_tx_input_sequence = 0;
    data_chunk coinbase_tx_outputs;
    uint32_t coinbase_tx_locktime = 0;
    std::vector<hash_digest> merkle_path;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<set_custom_mining_job> from_data(byte_reader& source);
};

struct set_custom_mining_job_success {
    static constexpr uint8_t message_type = 0x23;
    static constexpr bool channel_message = true;

    uint32_t channel_id = 0;
    uint32_t request_id = 0;
    uint32_t job_id = 0;

    [[nodiscard]] size_t serialized_size() const { return 4 * 3; }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<set_custom_mining_job_success> from_data(byte_reader& source);
};

struct set_custom_mining_job_error {
    static constexpr uint8_t message_type = 0x24;
    static constexpr bool channel_message = true;

    uint32_t channel_id = 0;
    uint32_t request_id = 0;
    std::string error_code;

    [[nodiscard]] size_t serialized_size() const { return 4 + 4 + 1 + error_code.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<set_custom_mining_job_error> from_data(byte_reader& source);
};

// Extensions Negotiation, extension 0x0001. Sent on the Job Declaration
// connection immediately after SetupConnection.Success.
inline constexpr uint16_t extensions_negotiation_type = 0x0001;

// Requested Payout Outputs uses the experimental identifier 0x5052, which is
// not in the SV2 extension registry. sv2-spec PR #249 proposed it as 0x0004
// and was closed.
inline constexpr uint16_t requested_payout_outputs_extension = 0x5052;

// The Bitcoin Cash extensions a peer may use only once RequestExtensions.Success
// granted them on the connection. A frame of one that was not granted closes
// it (CHIP-2026-12 handshake rule 5). Other extension ids are outside that
// rule. Takes the id without the channel bit, as message_header::extension().
[[nodiscard]] constexpr bool needs_grant(uint16_t extension) {
    return extension == large_templates_extension
        || extension == requested_payout_outputs_extension
        || extension == merge_mining_disclosure_extension;
}

// Bit 0 of RequestPayoutOutputs.Success.flags. Every other bit must be clear.
inline constexpr uint32_t exact_outputs_flag = 1u;

inline constexpr std::string_view error_stale_payout_outputs = "stale-payout-outputs";
// VerifyPayoutOutputs.Error codes (CHIP-2026-12 0x5052 Limits and Error Codes)
// that say to ask again later: the node limits verify requests, or does not
// yet hold the payout anchor of the token.
inline constexpr std::string_view error_verify_rate_limited = "verify-rate-limited";
inline constexpr std::string_view error_unknown_anchor = "unknown-anchor";
// A declared or custom job whose parent is not the pool's chain tip, and one the
// pool could not check at the moment. Neither says the job is wrong.
inline constexpr std::string_view error_stale_chain_tip = "stale-chain-tip";
inline constexpr std::string_view error_template_unavailable = "template-unavailable";

struct request_extensions {
    static constexpr uint8_t message_type = 0x00;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = extensions_negotiation_type;

    uint16_t request_id = 0;
    std::vector<uint16_t> requested_extensions;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<request_extensions> from_data(byte_reader& source);
};

struct request_extensions_success {
    static constexpr uint8_t message_type = 0x01;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = extensions_negotiation_type;

    uint16_t request_id = 0;
    std::vector<uint16_t> supported_extensions;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<request_extensions_success> from_data(byte_reader& source);
};

struct request_extensions_error {
    static constexpr uint8_t message_type = 0x02;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = extensions_negotiation_type;

    uint16_t request_id = 0;
    std::vector<uint16_t> unsupported_extensions;
    std::vector<uint16_t> required_extensions;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<request_extensions_error> from_data(byte_reader& source);
};

// Requested Payout Outputs. Frames use requested_payout_outputs_extension.
struct request_payout_outputs {
    static constexpr uint8_t message_type = 0x00;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = requested_payout_outputs_extension;

    uint32_t request_id = 0;
    data_chunk mining_job_token;
    uint64_t available_payout_value = 0;
    uint32_t height = 0;
    hash_digest prev_hash{};
    uint32_t nbits = 0;
    // The coinbase scriptSig before the coinbase tag the pool writes.
    data_chunk coinbase_script_head;
    // The names the pool writes into that tag. Empty when there is none.
    std::string operator_name;
    std::string node_subversion;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<request_payout_outputs> from_data(byte_reader& source);
};

struct request_payout_outputs_success {
    static constexpr uint8_t message_type = 0x01;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = requested_payout_outputs_extension;

    uint32_t request_id = 0;
    uint32_t flags = 0;
    uint32_t coinbase_tx_version = 0;
    uint32_t coinbase_tx_input_sequence = 0;
    uint32_t coinbase_tx_locktime = 0;
    data_chunk coinbase_tx_outputs;
    // The coinbase scriptSig before the extranonce: the request's
    // coinbase_script_head, then the coinbase tag the pool wrote.
    data_chunk coinbase_prefix;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<request_payout_outputs_success> from_data(byte_reader& source);
};

struct request_payout_outputs_error {
    static constexpr uint8_t message_type = 0x02;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = requested_payout_outputs_extension;

    uint32_t request_id = 0;
    std::string error_code;

    [[nodiscard]] size_t serialized_size() const { return 4 + 1 + error_code.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<request_payout_outputs_error> from_data(byte_reader& source);
};

// VerifyPayoutOutputs: the layout of RequestPayoutOutputs with
// user_identifier, the AllocateMiningJobToken identity, after the token. Sent
// to a second node that did not issue the token.
struct verify_payout_outputs {
    static constexpr uint8_t message_type = 0x04;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = requested_payout_outputs_extension;

    uint32_t request_id = 0;
    data_chunk mining_job_token;
    std::string user_identifier;
    uint64_t available_payout_value = 0;
    uint32_t height = 0;
    hash_digest prev_hash{};
    uint32_t nbits = 0;
    data_chunk coinbase_script_head;
    std::string operator_name;
    std::string node_subversion;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<verify_payout_outputs> from_data(byte_reader& source);
};

// VerifyPayoutOutputs.Success: the layout of RequestPayoutOutputs.Success,
// recomputed by the second node for a byte-for-byte comparison.
struct verify_payout_outputs_success {
    static constexpr uint8_t message_type = 0x05;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = requested_payout_outputs_extension;

    uint32_t request_id = 0;
    uint32_t flags = 0;
    uint32_t coinbase_tx_version = 0;
    uint32_t coinbase_tx_input_sequence = 0;
    uint32_t coinbase_tx_locktime = 0;
    data_chunk coinbase_tx_outputs;
    data_chunk coinbase_prefix;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<verify_payout_outputs_success> from_data(byte_reader& source);
    // Every field but request_id equals the answer of the pool, byte for byte.
    [[nodiscard]] bool same_outputs(request_payout_outputs_success const& pool) const;
};

// VerifyPayoutOutputs.Error: the layout of RequestPayoutOutputs.Error.
struct verify_payout_outputs_error {
    static constexpr uint8_t message_type = 0x06;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = requested_payout_outputs_extension;

    uint32_t request_id = 0;
    std::string error_code;

    [[nodiscard]] size_t serialized_size() const { return 4 + 1 + error_code.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<verify_payout_outputs_error> from_data(byte_reader& source);
};

struct payout_outputs_stale {
    static constexpr uint8_t message_type = 0x03;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = requested_payout_outputs_extension;

    [[nodiscard]] size_t serialized_size() const { return 0; }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<payout_outputs_stale> from_data(byte_reader& source);
};

// BCH large templates. Standard Job Declaration bounds the declared list at
// SEQ0_64K and names missing transactions by U16 position, sizes that fit
// Bitcoin blocks. Bitcoin Cash's adaptive block size limit (ABLA) admits more
// transactions than that, so this extension pages the list, names positions
// with U32, and lets a reply that would exceed one frame carry a prefix.
// The identifier lives in framing.hpp.

// DeclareMiningJob.Transactions. One page of the declared transaction ids,
// sent before the DeclareMiningJob with the same request_id. The declared
// list is every page in order followed by DeclareMiningJob's own list.
struct declare_mining_job_transactions {
    static constexpr uint8_t message_type = 0x01;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = large_templates_extension;

    uint32_t request_id = 0;
    // BCH has no witness: transaction ids in the template's CTOR order.
    std::vector<hash_digest> txid_list;

    [[nodiscard]] size_t serialized_size() const { return 4 + 2 + hash_size * txid_list.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<declare_mining_job_transactions> from_data(byte_reader& source);
};

// ProvideMissingTransactions.Positions. The core request with U32 positions
// into the whole declared list, 0-based, without the coinbase. It is answered
// with the core ProvideMissingTransactions.Success.
struct provide_missing_transactions_positions {
    static constexpr uint8_t message_type = 0x02;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = large_templates_extension;

    uint32_t request_id = 0;
    std::vector<uint32_t> unknown_tx_position_list;

    [[nodiscard]] size_t serialized_size() const { return 4 + 2 + 4 * unknown_tx_position_list.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<provide_missing_transactions_positions> from_data(byte_reader& source);
};

// On Template Distribution the same extension lifts the limits of
// RequestTransactionData.Success, a SEQ0_64K list in one frame. The Template
// Provider pushes each template's transactions to a client that negotiated it,
// after the template's NewTemplate and SetNewPrevHash, and ends each push with
// the core RequestTransactionData.Success.

// RequestTransactionData.Transactions. One page of a template's transactions
// in order, at most 65,535 in one frame. The list is every page in order
// followed by the core Success's own list.
struct request_transaction_data_transactions {
    static constexpr uint8_t message_type = 0x03;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = large_templates_extension;

    uint64_t template_id = 0;
    std::vector<data_chunk> transaction_list;

    [[nodiscard]] size_t serialized_size() const;
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<request_transaction_data_transactions> from_data(byte_reader& source);
};

// RequestTransactionData.Kept. Starts a push that sends only what the base, the
// template pushed before it, lacks. Bit i, least significant first, is set when
// the base's i-th transaction (block order, without the coinbase) is also in
// this template. It is ceil(base count / 8) bytes and unused high bits are
// clear. The pages and Success that follow carry the added transactions; the
// template's list is the kept and added transactions in CTOR order.
struct request_transaction_data_kept {
    static constexpr uint8_t message_type = 0x04;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = large_templates_extension;

    uint64_t template_id = 0;
    uint64_t base_template_id = 0;
    data_chunk kept;

    [[nodiscard]] size_t serialized_size() const { return 8 + 8 + 3 + kept.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<request_transaction_data_kept> from_data(byte_reader& source);
};

// SubmitSolution.CoinbaseTx. One non-empty piece of a winning coinbase longer
// than SubmitSolution's B0_64K field, sent before the SubmitSolution with the
// same template_id. The coinbase is every piece in order followed by
// SubmitSolution's own coinbase_tx.
struct submit_solution_coinbase_tx {
    static constexpr uint8_t message_type = 0x08;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = large_templates_extension;

    uint64_t template_id = 0;
    data_chunk coinbase_tx_chunk;

    [[nodiscard]] size_t serialized_size() const { return 8 + 3 + coinbase_tx_chunk.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<submit_solution_coinbase_tx> from_data(byte_reader& source);
};

// TemplateLimits. The consensus bounds of one template, sent after its
// NewTemplate and SetNewPrevHash and before any of its transaction data, so
// the client checks the template against the bounds of its own height.
struct template_limits {
    static constexpr uint8_t message_type = 0x09;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = large_templates_extension;

    uint64_t template_id = 0;
    uint64_t block_size_limit = 0;
    uint64_t max_tx_size = 0;
    uint64_t max_coinbase_size = 0;
    uint32_t min_tx_size = 0;

    [[nodiscard]] static constexpr size_t serialized_size() { return 8 + 8 + 8 + 8 + 4; }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<template_limits> from_data(byte_reader& source);
};

// DeclareMiningJob.CoinbaseSuffix. Full-template only. One piece of the
// coinbase suffix, sent before DeclareMiningJob with the same request_id.
// The core field then holds only the tail, at most 65,535 bytes.
struct declare_mining_job_coinbase_suffix {
    static constexpr uint8_t message_type = 0x05;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = large_templates_extension;

    uint32_t request_id = 0;
    data_chunk chunk;

    [[nodiscard]] size_t serialized_size() const { return 4 + 3 + chunk.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<declare_mining_job_coinbase_suffix> from_data(byte_reader& source);
};

// AllocateMiningJobToken.CoinbaseOutputs. Either Job Declaration mode.
// Precedes AllocateMiningJobToken.Success with the same request_id.
struct allocate_mining_job_token_coinbase_outputs {
    static constexpr uint8_t message_type = 0x0a;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = large_templates_extension;

    uint32_t request_id = 0;
    data_chunk chunk;

    [[nodiscard]] size_t serialized_size() const { return 4 + 3 + chunk.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<allocate_mining_job_token_coinbase_outputs> from_data(byte_reader& source);
};

// PayoutOutputs.Chunk. Requires 0x5052 and 0x4C54. Precedes
// RequestPayoutOutputs.Success (0x01) with the same request_id.
struct payout_outputs_chunk {
    static constexpr uint8_t message_type = 0x07;
    static constexpr bool channel_message = false;
    static constexpr uint16_t extension_id = requested_payout_outputs_extension;

    uint32_t request_id = 0;
    data_chunk chunk;

    [[nodiscard]] size_t serialized_size() const { return 4 + 3 + chunk.size(); }
    [[nodiscard]] expect<void> to_data(byte_writer& sink) const;
    [[nodiscard]] static expect<payout_outputs_chunk> from_data(byte_reader& source);
};

} // namespace kth::node::sv2

#endif // KTH_NODE_SV2_JD_MESSAGES_HPP
